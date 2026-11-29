#include "highs_solve.h"

#include "highs_portfolio.h"
#include "highs_worker.h"
#include "lp_data/HighsLp.h"
#include "portfolio.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <format>
#include <optional>
#include <print>
#include <system_error>
#include <utility>

namespace mip_concurrent {

namespace {

// The portfolio the race uses: the built-in one, with `--config` on top.
std::expected<Portfolio, std::string> load_portfolio(const CliArgs& cli) {
    auto portfolio = parse_portfolio(kDefaultPortfolio);
    if (!portfolio) {
        return std::unexpected("built-in portfolio, " + portfolio.error());
    }
    if (!cli.config_path.empty()) {
        auto config = read_portfolio_file(cli.config_path);
        if (!config) {
            return std::unexpected(std::move(config.error()));
        }
        *portfolio = with_config(std::move(*portfolio), *config);
    }
    if (auto checked = check_portfolio(*portfolio); !checked) {
        return std::unexpected(std::move(checked.error()));
    }
    return portfolio;
}

// The threads of `cli` whose estimated memory fits its limit, or the memory
// available now (SCIP's cap, see `thread_memory_mb`); says on stderr what it
// dropped.  It counts the entries before the ablations drop any, so with
// `--no-heuristics` under memory pressure it may keep fewer than would fit:
// the safe side, and rare enough not to fit twice.  The side root LP race is
// turned off when its threads do not fit beside those kept.
std::size_t fit_to_memory(CliArgs& cli, const HighsLp& model) {
    const std::optional<double> budget =
        cli.memory_limit_mb ? cli.memory_limit_mb : available_memory_mb();
    if (!budget) {
        return cli.threads;
    }
    const double per_thread = thread_memory_mb(model.num_row_, model.num_col_,
                                               static_cast<double>(model.a_matrix_.numNz()));
    const std::size_t threads = threads_within_memory(cli.threads, per_thread, *budget);
    if (threads < cli.threads) {
        std::println(stderr,
                     "mip-concurrent: {} of {} threads fit {:.0f} MB at an estimated {:.0f} MB "
                     "each; the last {} entries are dropped",
                     threads, cli.threads, *budget, per_thread, cli.threads - threads);
    }
    if (cli.heuristics.root_lp_race != RootLpRace::kOff &&
        !root_lp_race_fits(threads, per_thread, *budget)) {
        std::println(stderr,
                     "mip-concurrent: the side root LP race's {} threads do not fit {:.0f} MB "
                     "beside {} at an estimated {:.0f} MB each; it is off",
                     kRootLpRaceThreads, *budget, threads, per_thread);
        cli.heuristics.root_lp_race = RootLpRace::kOff;
    }
    return threads;
}

// The race's worker configs: the portfolio's first `threads` entries, less
// what `cli`'s ablations drop or turn, with its per-worker settings and log
// files.  Refused when no HiGHS seat is left.
std::expected<std::vector<WorkerConfig>, std::string> worker_configs(const CliArgs& cli,
                                                                     const Portfolio& portfolio,
                                                                     std::size_t threads) {
    std::vector<WorkerConfig> configs = assign_seats(portfolio, threads, cli.seed);
    // Before the ablations, so a seat's threads do not depend on them: an LNS
    // entry the ablation without solution exchange turns runs on one thread.
    share_seat_threads(configs, cli.seat_threads);
    if (cli.no_heuristics) {
        drop_heuristic_workers(configs);
    }
    if (cli.early_fj && !early_fj_worker(configs)) {
        std::println(stderr, "mip-concurrent: --early-fj changes nothing: {}",
                     cli.no_heuristics
                         ? std::string("--no-heuristics dropped the LocalMIP entries")
                         : std::format("no LocalMIP entry among the {} threads", configs.size()));
    }
    if (!cli.solution_exchange) {
        lns_to_default_seats(configs);
    }
    if (!has_mip_worker(configs)) {
        return std::unexpected(
            std::format("the portfolio's first {} entries hold no HiGHS seat", threads));
    }
    if (!cli.seat_local_search) {
        drop_seat_local_search(configs);
    }
    if (cli.dfs_seats) {
        use_dfs_seats(configs);
    }
    if (!cli.log_dir.empty()) {
        // HiGHS and LNS workers only: a LocalMIP or FJ worker writes no log.
        for (std::size_t i = 0; i < configs.size(); ++i) {
            if (configs[i].kind == WorkerKind::kMip || configs[i].kind == WorkerKind::kLns) {
                configs[i].log_file =
                    (std::filesystem::path(cli.log_dir) / std::format("worker_{}.log", i)).string();
            }
        }
    }
    for (WorkerConfig& config : configs) {
        config.import_tries = cli.import_tries;
        if (!cli.permute_rows) {
            config.row_permutation = 0;
        }
        config.exports_bounds = cli.dual_worker_exports || !config.dual_worker;
        config.reads_pool = cli.solution_exchange;
        config.repair_imports = cli.repair_imports;
        config.local_mip_violation_patience = cli.local_mip_violation_patience;
        if (cli.bound_import_any) {
            config.bound_strengthening = 0.0;
        }
    }
    return configs;
}

}  // namespace

std::expected<CliRace, std::string> solve_cli(CliArgs cli, std::stop_source stop) {
    const std::size_t cores = physical_cores();
    resolve_threads(cli, cores);

    const auto portfolio = load_portfolio(cli);
    if (!portfolio) {
        return std::unexpected(portfolio.error());
    }
    if (!cli.log_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(cli.log_dir, ec);
        if (ec) {
            return std::unexpected(
                std::format("cannot create log directory '{}': {}", cli.log_dir, ec.message()));
        }
    }
    const auto model = read_model(cli.model_path);
    if (!model) {
        return std::unexpected(model.error());
    }
    // `auto` settled on the model, so the memory guard and the core warning
    // count the side race only where it would start.
    if (!runs_root_lp_race(*model, cli.heuristics)) {
        cli.heuristics.root_lp_race = RootLpRace::kOff;
    }

    auto configs = worker_configs(cli, *portfolio, fit_to_memory(cli, *model));
    if (!configs) {
        return std::unexpected(std::move(configs.error()));
    }
    // The threads that run: after the ablations and the memory guard, the
    // side root LP race's while the seats are at their roots included.
    const std::size_t sides =
        cli.heuristics.root_lp_race == RootLpRace::kOff ? 0 : kRootLpRaceThreads;
    const std::size_t running = std::ranges::fold_left(
        *configs, sides,
        [](std::size_t sum, const WorkerConfig& config) { return sum + config.threads; });
    if (running > cores) {
        std::println(
            stderr, "mip-concurrent: warning: {} threads on {} physical cores{}", running, cores,
            sides > 0 ? std::format(", {} of them the side root LP race's", sides) : std::string());
    }
    // A stop during the model's read (Ctrl-C from Python) starts no race.
    if (stop.stop_requested()) {
        return std::unexpected("stopped before the race");
    }
    RaceResult race =
        race_highs(*model, *configs, cli.time_limit_s, std::move(stop), /*exchange=*/true, cli.gaps,
                   cli.bound_sharing, cli.heuristics, cli.dual_confinement);
    return CliRace{.race = std::move(race), .configs = std::move(*configs)};
}

}  // namespace mip_concurrent
