#include "cli.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#ifdef __linux__
#include <sched.h>
#elifdef __APPLE__
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

namespace mip_concurrent {

namespace {

// The whole of `text` as a T, or nothing.
template <typename T>
std::optional<T> parse_number(std::string_view text) {
    T value{};
    const char* first = std::to_address(text.begin());
    const char* last = std::to_address(text.end());
    const auto [ptr, ec] = std::from_chars(first, last, value);
    if (ec != std::errc{} || ptr != last) {
        return std::nullopt;
    }
    return value;
}

// `value` as a count of at least `min` into `field`.
std::expected<void, std::string> set_count(std::size_t& field, std::string_view arg,
                                           std::string_view value, std::size_t min) {
    const auto count = parse_number<std::size_t>(value);
    if (!count || *count < min) {
        return std::unexpected(
            std::format("{} must be an integer of at least {}, got '{}'", arg, min, value));
    }
    field = *count;
    return {};
}

// `value` as a positive number of seconds, infinity included, into `field`.
std::expected<void, std::string> set_seconds(double& field, std::string_view arg,
                                             std::string_view value) {
    const auto seconds = parse_number<double>(value);
    if (!seconds || std::isnan(*seconds) || *seconds <= 0.0) {
        return std::unexpected(std::format("{} must be a positive number, got '{}'", arg, value));
    }
    field = *seconds;
    return {};
}

// The largest effort or patience HiGHS's own options take.
constexpr double kMaxBudget = 1e6;

// `value` as a heuristic's effort (`positive`: a zero effort is no budget,
// which mip-heuristics reads as the heuristic switched off) or patience (0
// included: no restart) into `field`, at most `kMaxBudget`.  A positive
// effort can still come to no work on a small model; the worker refuses
// that once it knows the model (`run_heuristic_worker`).
std::expected<void, std::string> set_budget(double& field, std::string_view arg,
                                            std::string_view value, bool positive) {
    const auto budget = parse_number<double>(value);
    if (!budget || !std::isfinite(*budget) || *budget < 0.0 || (positive && *budget == 0.0) ||
        *budget > kMaxBudget) {
        return std::unexpected(std::format("{} must be a number {} 0 and at most {:g}, got '{}'",
                                           arg, positive ? "above" : "of at least", kMaxBudget,
                                           value));
    }
    field = *budget;
    return {};
}

// `value`, one of `default`, `best` and `hybrid`, as a restart point into
// `field`.
std::expected<void, std::string> set_restart(HeuristicRestart& field, std::string_view arg,
                                             std::string_view value) {
    if (value == "default") {
        field = HeuristicRestart::kDefault;
    } else if (value == "best") {
        field = HeuristicRestart::kBest;
    } else if (value == "hybrid") {
        field = HeuristicRestart::kHybrid;
    } else {
        return std::unexpected(
            std::format("{} must be one of default, best and hybrid, got '{}'", arg, value));
    }
    return {};
}

// Sets the tunable of `heuristics` that option `arg` names from its `value`,
// or nothing when `arg` names none.
std::optional<std::expected<void, std::string>> set_tunable(HeuristicSettings& heuristics,
                                                            std::string_view arg,
                                                            std::string_view value) {
    if (arg == "--lns-time-limit") {
        return set_seconds(heuristics.lns_time_limit_s, arg, value);
    }
    if (arg == "--lns-min-improve") {
        const auto ratio = parse_number<double>(value);
        if (!ratio || std::isnan(*ratio) || *ratio < 0.0 || *ratio >= 1.0) {
            return std::unexpected(
                std::format("{} must be a number of at least 0 and below 1, got '{}'", arg, value));
        }
        heuristics.lns_min_improve = *ratio;
        return std::expected<void, std::string>{};
    }
    if (arg == "--fj-effort") {
        return set_budget(heuristics.fj_effort, arg, value, true);
    }
    if (arg == "--fj-patience") {
        return set_budget(heuristics.fj_patience, arg, value, false);
    }
    if (arg == "--local-mip-effort") {
        return set_budget(heuristics.local_mip_effort, arg, value, true);
    }
    if (arg == "--local-mip-patience") {
        return set_budget(heuristics.local_mip_patience, arg, value, false);
    }
    if (arg == "--local-mip-restart") {
        return set_restart(heuristics.local_mip_restart, arg, value);
    }
    if (arg == "--root-lp-race") {
        if (value == "off") {
            heuristics.root_lp_race = RootLpRace::kOff;
        } else if (value == "on") {
            heuristics.root_lp_race = RootLpRace::kOn;
        } else if (value == "auto") {
            heuristics.root_lp_race = RootLpRace::kAuto;
        } else {
            return std::unexpected(
                std::format("{} must be one of off, on and auto, got '{}'", arg, value));
        }
        return std::expected<void, std::string>{};
    }
    if (arg == "--root-lp-race-min-nonzeros") {
        const auto nonzeros = parse_number<double>(value);
        if (!nonzeros || !std::isfinite(*nonzeros) || *nonzeros < 0.0) {
            return std::unexpected(
                std::format("{} must be a number of at least 0, got '{}'", arg, value));
        }
        heuristics.root_lp_race_min_nonzeros = *nonzeros;
        return std::expected<void, std::string>{};
    }
    return std::nullopt;
}

// Sets the field of `cli` that option `arg` names from its `value`.
std::expected<void, std::string> set_option(CliArgs& cli, std::string_view arg,
                                            std::string_view value) {
    if (auto tunable = set_tunable(cli.heuristics, arg, value)) {
        return *tunable;
    }
    if (arg == "--time-limit") {
        return set_seconds(cli.time_limit_s, arg, value);
    }
    if (arg == "--threads") {
        return set_count(cli.threads, arg, value, 1);
    }
    if (arg == "--seat-threads") {
        return set_count(cli.seat_threads, arg, value, 1);
    }
    if (arg == "--memory-limit") {
        const auto mb = parse_number<double>(value);
        if (!mb || !std::isfinite(*mb) || *mb <= 0.0) {
            return std::unexpected(
                std::format("--memory-limit must be a positive number of MB, got '{}'", value));
        }
        cli.memory_limit_mb = mb;
        return {};
    }
    if (arg == "--seed") {
        const auto seed = parse_number<int>(value);
        if (!seed || *seed < 0) {
            return std::unexpected(
                std::format("--seed must be an integer from 0 to 2147483647, got '{}'", value));
        }
        cli.seed = *seed;
    } else if (arg == "--mip-rel-gap" || arg == "--mip-abs-gap") {
        const auto gap = parse_number<double>(value);
        if (!gap || !std::isfinite(*gap) || *gap < 0.0) {
            return std::unexpected(
                std::format("{} must be a non-negative number, got '{}'", arg, value));
        }
        (arg == "--mip-rel-gap" ? cli.gaps.relative : cli.gaps.absolute) = *gap;
    } else if (arg == "--config") {
        cli.config_path = value;
    } else if (arg == "--log-dir") {
        cli.log_dir = value;
    } else if (arg == "--import-tries") {
        return set_count(cli.import_tries, arg, value, 0);
    } else {
        return std::unexpected(std::format("unknown option '{}'", arg));
    }
    return {};
}

// Sets what switch `arg`, an option without a value, names, and says whether
// it was one.  `--integer-bounds-only` only sets `integers_only`, checked
// against bound sharing once all are read, as are
// `--confine-dual-reductions`, `--dual-worker-import-only` and
// `--bound-import-any`.
bool set_switch(CliArgs& cli, std::string_view arg, bool& integers_only) {
    if (arg == "--no-heuristics") {
        cli.no_heuristics = true;
    } else if (arg == "--early-fj") {
        cli.early_fj = true;
    } else if (arg == "--no-exchange") {
        cli.solution_exchange = false;
        cli.bound_sharing = BoundSharing::kOff;
    } else if (arg == "--no-solution-exchange") {
        cli.solution_exchange = false;
    } else if (arg == "--no-bound-sharing" || arg == "--no-bound-exchange") {
        cli.bound_sharing = BoundSharing::kOff;
    } else if (arg == "--integer-bounds-only") {
        integers_only = true;
    } else if (arg == "--bound-import-any") {
        cli.bound_import_any = true;
    } else if (arg == "--confine-dual-reductions") {
        cli.dual_confinement = DualConfinement::kAll;
    } else if (arg == "--dual-worker-import-only") {
        cli.dual_worker_exports = false;
    } else if (arg == "--repair-imports") {
        cli.repair_imports = true;
    } else if (arg == "--no-permute-rows") {
        cli.permute_rows = false;
    } else if (arg == "--no-seat-local-search") {
        cli.seat_local_search = false;
    } else if (arg == "--no-local-mip-violation-patience") {
        cli.local_mip_violation_patience = false;
    } else if (arg == "--dfs-seats") {
        cli.dfs_seats = true;
    } else if (arg == "--no-heuristic-presolve") {
        cli.heuristics.local_search_presolve = false;
    } else if (arg == "--lns-live-cutoff") {
        cli.heuristics.lns_live_cutoff = true;
    } else if (arg == "--lns-extended-operators") {
        cli.heuristics.lns_extended_operators = true;
    } else if (arg == "--no-lns-pool-bounds") {
        cli.heuristics.lns_pool_bounds = false;
    } else if (arg == "--crossover-restarts") {
        cli.heuristics.crossover_restarts = true;
    } else if (arg == "--local-mip-restart-weights") {
        cli.heuristics.local_mip_restart_weights = true;
    } else if (arg == "--no-lns-least-violated-start") {
        cli.heuristics.lns_least_violated_start = false;
    } else {
        return false;
    }
    return true;
}

// Reconciles the switches once every argument is read: `integers_only`
// implies what it sets, and combinations the race cannot run are refused.
std::expected<void, std::string> reconcile(CliArgs& cli, bool integers_only) {
    // Refused: asked for bounds the race does not share.
    if (integers_only) {
        if (cli.bound_sharing == BoundSharing::kOff) {
            return std::unexpected(
                "--integer-bounds-only shares bounds, which --no-bound-sharing and --no-exchange "
                "turn off");
        }
        cli.bound_sharing = BoundSharing::kIntegers;
    }
    if (cli.bound_import_any && cli.bound_sharing == BoundSharing::kOff) {
        return std::unexpected(
            "--bound-import-any changes which shared bounds are applied, which "
            "--no-bound-sharing and --no-exchange turn off");
    }
    // Refused: the confinement exists only for bound sharing.
    // The default is kStrong, so only the switch asks for kAll.
    if (cli.dual_confinement == DualConfinement::kAll && cli.bound_sharing == BoundSharing::kOff) {
        return std::unexpected(
            "--confine-dual-reductions changes what bound sharing confines, which "
            "--no-bound-sharing and --no-exchange turn off");
    }
    if (!cli.dual_worker_exports && cli.bound_sharing == BoundSharing::kOff) {
        return std::unexpected(
            "--dual-worker-import-only changes who shares bounds, which --no-bound-sharing and "
            "--no-exchange turn off");
    }
    return {};
}

}  // namespace

std::expected<CliArgs, std::string> parse_args(std::span<const std::string_view> args) {
    CliArgs cli;
    bool integers_only = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "-h" || arg == "--help") {
            cli.help = true;
            return cli;
        }
        if (!arg.starts_with("-")) {
            if (!cli.model_path.empty()) {
                return std::unexpected(std::format("more than one model: '{}'", arg));
            }
            cli.model_path = arg;
            continue;
        }
        if (set_switch(cli, arg, integers_only)) {
            continue;
        }
        if (arg == "--workers" || arg == "--lns" || arg == "--local-mip" || arg == "--fj") {
            return std::unexpected(
                std::format("{} is gone: --threads t takes the portfolio's first t entries, and "
                            "a --config with 'worker =' seats sets another split",
                            arg));
        }
        // A value is never a flag: a missing one would otherwise take the
        // next flag as the value (a negative number has a single dash).
        if (i + 1 == args.size() || args[i + 1].starts_with("--")) {
            return std::unexpected(std::format("{} is no switch and needs a value", arg));
        }
        if (auto set = set_option(cli, arg, args[++i]); !set) {
            return std::unexpected(std::move(set.error()));
        }
    }
    if (cli.model_path.empty()) {
        return std::unexpected("no model given");
    }
    if (auto reconciled = reconcile(cli, integers_only); !reconciled) {
        return std::unexpected(std::move(reconciled.error()));
    }
    return cli;
}

void resolve_threads(CliArgs& cli, std::size_t physical_cores) {
    if (cli.threads == 0) {
        cli.threads = std::max<std::size_t>(1, physical_cores);
    }
}

#ifdef __linux__

std::size_t physical_cores() {
    // The physical cores this process may run on: the distinct sibling lists
    // of the CPUs in its affinity mask.  A sibling list names one core on any
    // layout, where core_id restarts on each die of a package.
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    const bool has_mask = sched_getaffinity(0, sizeof(allowed), &allowed) == 0;
    std::set<std::string> cores;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/sys/devices/system/cpu", ec)) {
        const std::string name = entry.path().filename().string();
        if (name.size() < 4 || !name.starts_with("cpu") ||
            !std::ranges::all_of(name.substr(3), [](char c) { return c >= '0' && c <= '9'; })) {
            continue;
        }
        const int cpu = std::stoi(name.substr(3));
        if (has_mask && (cpu >= CPU_SETSIZE || !CPU_ISSET(cpu, &allowed))) {
            continue;
        }
        // An offline CPU has no topology.
        std::string siblings;
        std::ifstream(entry.path() / "topology/thread_siblings_list") >> siblings;
        if (!siblings.empty()) {
            cores.insert(std::move(siblings));
        }
    }
    if (!cores.empty()) {
        return cores.size();
    }
    return std::max(1U, std::thread::hardware_concurrency());
}

std::optional<double> available_memory_mb() {
    // Line by line: some lines (HugePages_*) carry no unit.
    std::ifstream meminfo("/proc/meminfo");
    std::string line;
    while (std::getline(meminfo, line)) {
        if (line.starts_with("MemAvailable:")) {
            double kb = 0.0;
            if (std::istringstream(line.substr(13)) >> kb) {
                return kb / 1024.0;
            }
            return std::nullopt;
        }
    }
    return std::nullopt;
}

#elifdef __APPLE__

std::size_t physical_cores() {
    // macOS has no affinity masks to honour; hw.physicalcpu counts every
    // physical core, efficiency cores included: the Mac runs no timed
    // benchmark, so a default that uses them all is the useful one.
    int cores = 0;
    std::size_t size = sizeof(cores);
    if (sysctlbyname("hw.physicalcpu", &cores, &size, nullptr, 0) == 0 && cores > 0) {
        return static_cast<std::size_t>(cores);
    }
    return std::max(1U, std::thread::hardware_concurrency());
}

std::optional<double> available_memory_mb() {
    // Free plus inactive pages: what the kernel hands out without swapping,
    // the closest match to Linux's MemAvailable.  It leaves out purgeable
    // and file-backed active pages, which may overlap those counts: an
    // undercount, the safe side for a memory cap.
    vm_statistics64_data_t stats{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    vm_size_t page_size = 0;
    const mach_port_t host = mach_host_self();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): the Mach API's integer_t view.
    auto* info = reinterpret_cast<host_info64_t>(&stats);
    const bool ok = host_statistics64(host, HOST_VM_INFO64, info, &count) == KERN_SUCCESS &&
                    host_page_size(host, &page_size) == KERN_SUCCESS;
    mach_port_deallocate(mach_task_self(), host);
    if (!ok) {
        return std::nullopt;
    }
    const auto pages =
        static_cast<double>(stats.free_count) + static_cast<double>(stats.inactive_count);
    return pages * static_cast<double>(page_size) / (1024.0 * 1024.0);
}

#else
#error "physical_cores() and available_memory_mb() support Linux and macOS only"
#endif

}  // namespace mip_concurrent
