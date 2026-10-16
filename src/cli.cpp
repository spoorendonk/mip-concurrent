#include "cli.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <expected>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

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
    if (arg == "--workers") {
        return set_count(cli.workers, arg, value, 1);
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
    } else if (arg == "--lns") {
        std::size_t lns = 0;
        if (auto set = set_count(lns, arg, value, 0); !set) {
            return set;
        }
        cli.lns = lns;
    } else if (arg == "--local-mip") {
        return set_count(cli.local_mip, arg, value, 0);
    } else if (arg == "--fj") {
        return set_count(cli.fj, arg, value, 0);
    } else if (arg == "--import-tries") {
        return set_count(cli.import_tries, arg, value, 0);
    } else {
        return std::unexpected(std::format("unknown option '{}'", arg));
    }
    return {};
}

// Sets what switch `arg`, an option without a value, names, and says whether
// it was one.  `--no-heuristics` only sets `no_heuristics`: it wins over any
// count, wherever it stands on the command line; `--integer-bounds-only`
// only sets `integers_only`, checked against bound sharing once all are
// read, as are `--confine-dual-reductions`, `--dual-worker-import-only` and
// `--bound-import-any`.
bool set_switch(CliArgs& cli, std::string_view arg, bool& no_heuristics, bool& integers_only) {
    if (arg == "--no-heuristics") {
        no_heuristics = true;
    } else if (arg == "--no-exchange") {
        cli.exchange = false;
    } else if (arg == "--no-bound-sharing") {
        cli.bound_sharing = BoundSharing::kOff;
    } else if (arg == "--integer-bounds-only") {
        integers_only = true;
    } else if (arg == "--bound-import-any") {
        cli.bound_import_any = true;
    } else if (arg == "--confine-dual-reductions") {
        cli.dual_confinement = DualConfinement::kAll;
    } else if (arg == "--dual-worker-import-only") {
        cli.dual_worker_exports = false;
    } else if (arg == "--no-permute-rows") {
        cli.permute_rows = false;
    } else if (arg == "--lns-live-cutoff") {
        cli.heuristics.lns_live_cutoff = true;
    } else if (arg == "--no-lns-pool-bounds") {
        cli.heuristics.lns_pool_bounds = false;
    } else {
        return false;
    }
    return true;
}

// Reconciles the switches once every argument is read: `no_heuristics` and
// the exchange imply what they turn off, and combinations the race cannot
// run are refused.
std::expected<void, std::string> reconcile(CliArgs& cli, bool no_heuristics, bool integers_only) {
    if (no_heuristics) {
        cli.local_mip = 0;
        cli.fj = 0;
    }
    // Bounds travel through the exchange, so without it there is nothing to
    // share them through; implied rather than refused, since no other
    // variable of the ablation changes with it.
    if (!cli.exchange) {
        cli.bound_sharing = BoundSharing::kOff;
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
    // Refused, not implied: dropping the heuristic workers silently would
    // change a second variable of the ablation behind the caller's back.
    if (!cli.exchange && (cli.local_mip > 0 || cli.fj > 0)) {
        return std::unexpected(
            "--no-exchange races the HiGHS workers alone, and LocalMIP and FJ workers only "
            "work through the exchange: add --no-heuristics (or --local-mip 0 --fj 0)");
    }
    // Without the exchange the default is 0, so only an explicit count can
    // ask for LNS workers there.
    if (!cli.exchange && cli.lns.value_or(0) > 0) {
        return std::unexpected(
            "--no-exchange races the HiGHS workers alone, and LNS workers only work through the "
            "exchange: drop --lns (or give --lns 0)");
    }
    return {};
}

}  // namespace

std::expected<CliArgs, std::string> parse_args(std::span<const std::string_view> args) {
    CliArgs cli;
    // Wins over any count, wherever it stands on the command line.
    bool no_heuristics = false;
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
        if (set_switch(cli, arg, no_heuristics, integers_only)) {
            continue;
        }
        if (i + 1 == args.size()) {
            return std::unexpected(std::format("{} needs a value", arg));
        }
        if (auto set = set_option(cli, arg, args[++i]); !set) {
            return std::unexpected(std::move(set.error()));
        }
    }
    if (cli.model_path.empty()) {
        return std::unexpected("no model given");
    }
    if (auto reconciled = reconcile(cli, no_heuristics, integers_only); !reconciled) {
        return std::unexpected(std::move(reconciled.error()));
    }
    return cli;
}

std::expected<void, std::string> resolve_counts(CliArgs& cli, unsigned hardware_threads) {
    if (cli.workers == 0) {
        cli.workers = std::max<std::size_t>(1, (std::size_t{hardware_threads} + 1) / 2);
    }
    if (!cli.lns) {
        cli.lns = cli.workers >= 2 && cli.exchange ? 1 : 0;
    }
    if (*cli.lns >= cli.workers) {
        return std::unexpected(std::format(
            "--lns {} leaves no HiGHS worker of {}: LNS workers take the place of HiGHS seats, "
            "and at least one must remain",
            *cli.lns, cli.workers));
    }
    return {};
}

}  // namespace mip_concurrent
