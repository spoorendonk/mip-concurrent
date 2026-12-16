#include "cli.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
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

// `value` as a number into `field`; its range is `validate`'s.
template <typename T>
std::expected<void, std::string> set_number(T& field, std::string_view arg,
                                            std::string_view value) {
    const auto number = parse_number<T>(value);
    if (!number) {
        return std::unexpected(std::format("{} needs a number, got '{}'", arg, value));
    }
    field = *number;
    return {};
}

// The largest effort or patience HiGHS's own options take.
constexpr double kMaxBudget = 1e6;

// A heuristic's effort (`positive`: a zero effort is no budget, which
// mip-heuristics reads as the heuristic switched off) or patience (0
// included: no restart), at most `kMaxBudget`.  A positive effort can still
// come to no work on a small model; the worker refuses that once it knows
// the model (`run_heuristic_worker`).
std::expected<void, std::string> check_budget(double budget, std::string_view arg, bool positive) {
    if (!std::isfinite(budget) || budget < 0.0 || (positive && budget == 0.0) ||
        budget > kMaxBudget) {
        return std::unexpected(std::format("{} must be a number {} 0 and at most {:g}, got {}", arg,
                                           positive ? "above" : "of at least", kMaxBudget, budget));
    }
    return {};
}

// The ranges of `heuristics`' tunables, each named by its flag.
std::expected<void, std::string> check_tunables(const HeuristicSettings& heuristics) {
    if (std::isnan(heuristics.lns_time_limit_s) || heuristics.lns_time_limit_s <= 0.0) {
        return std::unexpected(std::format("--lns-time-limit must be a positive number, got {}",
                                           heuristics.lns_time_limit_s));
    }
    if (std::isnan(heuristics.lns_min_improve) || heuristics.lns_min_improve < 0.0 ||
        heuristics.lns_min_improve >= 1.0) {
        return std::unexpected(
            std::format("--lns-min-improve must be a number of at least 0 and below 1, got {}",
                        heuristics.lns_min_improve));
    }
    for (const auto& [budget, arg, positive] :
         {std::tuple{heuristics.fj_effort, "--fj-effort", true},
          std::tuple{heuristics.fj_patience, "--fj-patience", false},
          std::tuple{heuristics.local_mip_effort, "--local-mip-effort", true},
          std::tuple{heuristics.local_mip_patience, "--local-mip-patience", false}}) {
        if (auto checked = check_budget(budget, arg, positive); !checked) {
            return checked;
        }
    }
    if (!std::isfinite(heuristics.root_lp_race_min_nonzeros) ||
        heuristics.root_lp_race_min_nonzeros < 0.0) {
        return std::unexpected(
            std::format("--root-lp-race-min-nonzeros must be a number of at least 0, got {}",
                        heuristics.root_lp_race_min_nonzeros));
    }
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
        return set_number(heuristics.lns_time_limit_s, arg, value);
    }
    if (arg == "--lns-min-improve") {
        return set_number(heuristics.lns_min_improve, arg, value);
    }
    if (arg == "--fj-effort") {
        return set_number(heuristics.fj_effort, arg, value);
    }
    if (arg == "--fj-patience") {
        return set_number(heuristics.fj_patience, arg, value);
    }
    if (arg == "--local-mip-effort") {
        return set_number(heuristics.local_mip_effort, arg, value);
    }
    if (arg == "--local-mip-patience") {
        return set_number(heuristics.local_mip_patience, arg, value);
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
        return set_number(heuristics.root_lp_race_min_nonzeros, arg, value);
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
        return set_number(cli.time_limit_s, arg, value);
    }
    if (arg == "--threads") {
        return set_count(cli.threads, arg, value, 1);
    }
    if (arg == "--seat-threads") {
        return set_count(cli.seat_threads, arg, value, 1);
    }
    if (arg == "--memory-limit") {
        return set_number(cli.memory_limit_mb.emplace(), arg, value);
    }
    if (arg == "--seed") {
        // Its range in the syntax error too: an integer beyond `int` fails
        // to parse rather than reaching `validate`.
        if (!set_number(cli.seed, arg, value)) {
            return std::unexpected(
                std::format("--seed must be an integer from 0 to 2147483647, got '{}'", value));
        }
        return {};
    }
    if (arg == "--mip-rel-gap") {
        return set_number(cli.gaps.relative, arg, value);
    }
    if (arg == "--mip-abs-gap") {
        return set_number(cli.gaps.absolute, arg, value);
    }
    if (arg == "--config") {
        cli.config_path = value;
    } else if (arg == "--log-dir") {
        cli.log_dir = value;
    } else if (arg == "--solution-file") {
        cli.solution_file = value;
    } else if (arg == "--solution-dir") {
        cli.solution_dir = value;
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

// The switches that ask for bound sharing, refused without it: the
// confinement and the dual worker's exports exist only for it.
std::expected<void, std::string> check_bound_switches(const Options& options) {
    if (options.bound_sharing != BoundSharing::kOff) {
        return {};
    }
    if (options.bound_import_any) {
        return std::unexpected(
            "--bound-import-any changes which shared bounds are applied, which "
            "--no-bound-sharing and --no-exchange turn off");
    }
    if (options.dual_confinement == DualConfinement::kAll) {
        return std::unexpected(
            "--confine-dual-reductions changes what bound sharing confines, which "
            "--no-bound-sharing and --no-exchange turn off");
    }
    if (!options.dual_worker_exports) {
        return std::unexpected(
            "--dual-worker-import-only changes who shares bounds, which --no-bound-sharing and "
            "--no-exchange turn off");
    }
    return {};
}

}  // namespace

std::expected<void, std::string> validate(const Options& options) {
    if (std::isnan(options.time_limit_s) || options.time_limit_s <= 0.0) {
        return std::unexpected(
            std::format("--time-limit must be a positive number, got {}", options.time_limit_s));
    }
    if (options.seat_threads == 0) {
        return std::unexpected("--seat-threads must be an integer of at least 1, got 0");
    }
    if (options.memory_limit_mb &&
        (!std::isfinite(*options.memory_limit_mb) || *options.memory_limit_mb <= 0.0)) {
        return std::unexpected(std::format("--memory-limit must be a positive number of MB, got {}",
                                           *options.memory_limit_mb));
    }
    if (options.seed < 0) {
        return std::unexpected(
            std::format("--seed must be an integer from 0 to 2147483647, got {}", options.seed));
    }
    for (const auto& [gap, arg] : {std::pair{options.gaps.relative, "--mip-rel-gap"},
                                   std::pair{options.gaps.absolute, "--mip-abs-gap"}}) {
        if (!std::isfinite(gap) || gap < 0.0) {
            return std::unexpected(
                std::format("{} must be a non-negative number, got {}", arg, gap));
        }
    }
    if (auto checked = check_tunables(options.heuristics); !checked) {
        return checked;
    }
    return check_bound_switches(options);
}

std::expected<CliArgs, std::string> parse_args(std::span<const std::string_view> args) {
    CliArgs cli;
    bool integers_only = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        // The stand-alone flags: answered at once, without a model.
        if (arg == "-h" || arg == "--help" || arg == "--version") {
            cli.version = arg == "--version";
            cli.help = !cli.version;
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
    // Refused: asked for bounds the race does not share.
    if (integers_only) {
        if (cli.bound_sharing == BoundSharing::kOff) {
            return std::unexpected(
                "--integer-bounds-only shares bounds, which --no-bound-sharing and --no-exchange "
                "turn off");
        }
        cli.bound_sharing = BoundSharing::kIntegers;
    }
    if (auto valid = validate(cli); !valid) {
        return std::unexpected(std::move(valid.error()));
    }
    return cli;
}

void resolve_threads(Options& options, std::size_t physical_cores) {
    if (options.threads == 0) {
        options.threads = std::max<std::size_t>(1, physical_cores);
    }
}

std::size_t sysfs_cores(const std::filesystem::path& cpus,
                        const std::function<bool(std::size_t)>& allowed) {
    // A sibling list names one core on any layout, where core_id restarts on
    // each die or cluster of a package.
    std::set<std::string> cores;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(cpus, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.size() < 4 || !name.starts_with("cpu") ||
            !std::ranges::all_of(name.substr(3), [](char c) { return c >= '0' && c <= '9'; })) {
            continue;
        }
        if (!allowed(std::stoul(name.substr(3)))) {
            continue;
        }
        // An offline CPU has no topology.
        std::string siblings;
        std::ifstream(entry.path() / "topology/thread_siblings_list") >> siblings;
        if (!siblings.empty()) {
            cores.insert(std::move(siblings));
        }
    }
    return cores.size();
}

#ifdef __linux__

std::size_t physical_cores() {
    // Those this process may run on, by its affinity mask.
    cpu_set_t mask;
    CPU_ZERO(&mask);
    const bool has_mask = sched_getaffinity(0, sizeof(mask), &mask) == 0;
    const std::size_t cores = sysfs_cores("/sys/devices/system/cpu", [&](std::size_t cpu) {
        return !has_mask || (cpu < CPU_SETSIZE && CPU_ISSET(cpu, &mask));
    });
    return cores > 0 ? cores : std::max(1U, std::thread::hardware_concurrency());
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
