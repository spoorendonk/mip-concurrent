// mip-concurrent: races single-threaded HiGHS workers on one model and prints
// each worker's outcome.

#include "cli.h"
#include "highs_portfolio.h"
#include "highs_worker.h"
#include "incumbent_trace.h"
#include "lns.h"
#include "lp_data/HighsLp.h"
#include "portfolio.h"
#include "race.h"
#include "race_board.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <optional>
#include <print>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

using mip_concurrent::CliArgs;
using mip_concurrent::WorkerConfig;

// The portfolio the race uses: the built-in one, with `--config` on top.
std::expected<mip_concurrent::Portfolio, std::string> load_portfolio(const CliArgs& cli) {
    auto portfolio = mip_concurrent::parse_portfolio(mip_concurrent::kDefaultPortfolio);
    if (!portfolio) {
        return std::unexpected("built-in portfolio, " + portfolio.error());
    }
    if (!cli.config_path.empty()) {
        auto config = mip_concurrent::read_portfolio_file(cli.config_path);
        if (!config) {
            return std::unexpected(std::move(config.error()));
        }
        *portfolio = mip_concurrent::with_config(std::move(*portfolio), *config);
    }
    if (auto checked = mip_concurrent::check_portfolio(*portfolio); !checked) {
        return std::unexpected(std::move(checked.error()));
    }
    return portfolio;
}

// A worker's seat, named from `configs`; "-" for a worker beyond them.
std::string_view seat_name(std::span<const WorkerConfig> configs, std::size_t i) {
    return i < configs.size() ? std::string_view(configs[i].name) : std::string_view("-");
}

// The human-readable table: one line per worker with its outcome and
// exchange counts, and each failed worker's error on stderr.
void print_workers(std::span<const mip_concurrent::WorkerResult> workers,
                   std::span<const WorkerConfig> configs) {
    std::println("{:>6}  {:<18}  {:<24}  {:>16}  {:>16}  {:>9}  {:>9}  {:>8}  {:>8}", "worker",
                 "seat", "status", "primal bound", "dual bound", "time (s)", "published",
                 "imported", "rejected");
    for (std::size_t i = 0; i < workers.size(); ++i) {
        const mip_concurrent::WorkerResult& r = workers[i];
        std::println("{:>6}  {:<18}  {:<24}  {:>16.10g}  {:>16.10g}  {:>9.2f}  {:>9}  {:>8}  {:>8}",
                     i, seat_name(configs, i), mip_concurrent::to_string(r.status), r.primal_bound,
                     r.dual_bound, r.run_time_s, r.exchange.published, r.exchange.imported,
                     r.exchange.import_rejected);
        if (r.status == mip_concurrent::WorkerStatus::kError) {
            std::println(stderr, "worker {}: {}", i, r.detail);
        }
    }
}

// Each worker's statistics, a line per worker and kind: each HiGHS worker's
// exchange overhead, import repairs and the engine's adoption of what it
// imported, then when each began its search, then every worker's
// whole exchange time, then with bound sharing each HiGHS worker's bounds and
// the bound pool's statistics, then each LNS worker's neighbourhoods, then
// every worker's CPU and wall time (the formats are in `kUsage`).
void print_worker_stats(const mip_concurrent::RaceResult& race) {
    // Each HiGHS worker's exchange overhead: seconds applying the pool's
    // cutoffs and importing, beside its run time, its imports' repair LPs,
    // and the engine's adoption of the improved limits (see `ExchangeCounts`).
    for (std::size_t i = 0; i < race.workers.size(); ++i) {
        const mip_concurrent::WorkerResult& r = race.workers[i];
        if (r.kind == mip_concurrent::WorkerKind::kMip) {
            std::println("overhead    {} {:.17g} {:.17g} {:.17g}", i, r.exchange.cutoff_s,
                         r.exchange.import_s, r.run_time_s);
            std::println("repair      {} {} {} {:.17g}", i, r.exchange.import_repairs,
                         r.exchange.import_repaired, r.exchange.import_repair_s);
            std::println("adopt       {} {:.17g}", i, r.exchange.adopt_s);
        }
    }
    // Each HiGHS worker's start of search, counted from the race's start
    // (see `WorkerResult::search_started`), or "-" for one that never began
    // its search before it returned.
    for (std::size_t i = 0; i < race.workers.size(); ++i) {
        const mip_concurrent::WorkerResult& r = race.workers[i];
        if (r.kind != mip_concurrent::WorkerKind::kMip) {
            continue;
        }
        if (r.search_started) {
            std::println("search      {} {:.17g}", i,
                         std::chrono::duration<double>(*r.search_started - race.start).count());
        } else {
            std::println("search      {} -", i);
        }
    }
    // Every worker's whole exchange time, its publishes and pool reads
    // apart, beside its thread's wall time (see `ExchangeCounts::total_s`).
    for (std::size_t i = 0; i < race.workers.size(); ++i) {
        const mip_concurrent::WorkerResult& r = race.workers[i];
        std::println("exchtime    {} {:.17g} {:.17g} {:.17g} {:.17g}", i, r.exchange.publish_s,
                     r.exchange.pool_read_s, r.exchange.total_s(), r.thread_time_s);
    }
    // With bound sharing, each HiGHS worker's bound traffic and its root
    // node's share of it, then the bound pool's lock statistics.
    if (race.bound_pool) {
        for (std::size_t i = 0; i < race.workers.size(); ++i) {
            const mip_concurrent::WorkerResult& r = race.workers[i];
            if (r.kind == mip_concurrent::WorkerKind::kMip) {
                std::println("bounds      {} {} {} {} {:.17g} {:.17g}", i,
                             r.exchange.bounds_exported, r.exchange.bounds_imported,
                             r.exchange.bound_import_infeasible, r.exchange.bound_export_s,
                             r.exchange.bound_import_s);
                std::println("rootbounds  {} {} {}", i, r.exchange.root_bounds_exported,
                             r.exchange.root_bounds_imported);
            }
        }
        const mip_concurrent::BoundPool::Stats& b = *race.bound_pool;
        std::println("boundpool   {} {} {} {} {} {:.17g}", b.publishes, b.tightenings, b.pulls,
                     b.shard_locks, b.lock_waits, b.blocked_seconds);
    }
    // Each LNS worker's neighbourhoods by operator, indexed by `LnsOperator`.
    for (std::size_t i = 0; i < race.workers.size(); ++i) {
        const mip_concurrent::WorkerResult& r = race.workers[i];
        if (r.kind != mip_concurrent::WorkerKind::kLns) {
            continue;
        }
        for (std::size_t op = 0; op < r.lns.size(); ++op) {
            const mip_concurrent::LnsCounts& c = r.lns[op];
            std::println("lns         {} {} {} {} {} {}", i,
                         mip_concurrent::to_string(static_cast<mip_concurrent::LnsOperator>(op)),
                         c.tried, c.improved, c.no_better, c.limit);
        }
    }
    // Every worker's thread CPU and wall time, so a report sees how many
    // threads were busy and whether any waited for a CPU.
    for (std::size_t i = 0; i < race.workers.size(); ++i) {
        const mip_concurrent::WorkerResult& r = race.workers[i];
        std::println("cpu         {} {:.17g} {:.17g}", i, r.cpu_time_s, r.thread_time_s);
    }
    // The process's CPU over the race, which also counts the threads the
    // `cpu` lines do not: a multi-threaded seat's engine threads (#118).
    std::println("racecpu     {:.17g}", race.cpu_time_s);
}

// Under the side race (#97), each HiGHS seat's take-up: whether its first
// root LP took the basis (`-` when no root LP polled for it), that LP's
// simplex iterations, and when the seat was past its root (s from the start).
void print_root_basis(const mip_concurrent::RaceResult& race) {
    for (std::size_t i = 0; i < race.workers.size(); ++i) {
        const mip_concurrent::WorkerResult& r = race.workers[i];
        if (!r.root_passed) {
            continue;
        }
        std::string_view take_up = "-";
        if (r.root_basis_taken) {
            take_up = *r.root_basis_taken ? "taken" : "own";
        }
        std::println("root basis  {} {} {} {:.3f}", i, take_up, r.root_lp_iterations.value_or(0),
                     std::chrono::duration<double>(*r.root_passed - race.start).count());
    }
}

// The `bound sharing` line's word for `sharing`.
std::string_view bound_sharing_name(mip_concurrent::BoundSharing sharing) {
    switch (sharing) {
        case mip_concurrent::BoundSharing::kOff:
            return "off";
        case mip_concurrent::BoundSharing::kIntegers:
            return "on, integers only";
        case mip_concurrent::BoundSharing::kAll:
            return "on";
    }
    return "?";
}

// The worker table (`print_workers`), then the race's result and whether its
// workers shared solutions and bounds, then each worker's statistics
// (`print_worker_stats`), then the race's incumbent trace (the formats are in
// `kUsage`).
void print_result(const mip_concurrent::RaceResult& race, std::span<const WorkerConfig> configs,
                  bool exchange, mip_concurrent::BoundSharing bound_sharing,
                  mip_concurrent::DualConfinement confinement) {
    print_workers(race.workers, configs);
    std::println("");
    std::println("status      {} ({})", mip_concurrent::to_string(race.status),
                 mip_concurrent::to_string(race.reason));
    // Bounds and the trace at full precision: the benchmark compares
    // objectives across arms within 1e-6 absolute, which a rounded print
    // would turn into wins and losses at large objectives.
    std::println("objective   {:.17g}", race.objective);
    std::println("dual bound  {:.17g}", race.dual_bound);
    // A gap below 1e-9 is rounding, printed as none.
    std::println("gap         {:.4g}%", race.gap < 1e-9 ? 0.0 : 100.0 * race.gap);
    std::println("time        {:.3f}", race.run_time_s);
    std::println("setup       {:.17g}", race.setup_time_s);
    if (race.root_lp_s) {
        std::println("root LP     {:.3f}", *race.root_lp_s);
    } else {
        std::println("root LP     none");
    }
    // The side race of the root LP (#97): off, or its winner and when.
    if (!race.root_lp_race) {
        std::println("root LP race off");
    } else if (race.root_lp_race_s) {
        std::println("root LP race {} {:.3f}", race.root_lp_race_winner, *race.root_lp_race_s);
    } else {
        std::println("root LP race none");
    }
    // Off, the workers only published to the pool: their import counts
    // above are zero by construction.
    std::println("exchange    {}", exchange ? "on" : "off");
    // `reconcile` refuses kAll without bound sharing.
    std::println("bound sharing {}{}", bound_sharing_name(bound_sharing),
                 confinement == mip_concurrent::DualConfinement::kAll
                     ? ", every dual reduction confined"
                     : "");
    if (race.winner) {
        std::println("winner      worker {} ({})", *race.winner, seat_name(configs, *race.winner));
    } else {
        std::println("winner      none");
    }
    print_worker_stats(race);
    print_root_basis(race);
    for (const mip_concurrent::Incumbent& incumbent : race.trace) {
        std::println("incumbent   {:.3f} {:.17g} {}", incumbent.time_s, incumbent.objective,
                     incumbent.worker);
    }
}

int fail(std::string_view message) {
    std::println(stderr, "mip-concurrent: {}", message);
    return 1;
}

// The threads of `cli` whose estimated memory fits its limit, or the memory
// available now (SCIP's cap, see `thread_memory_mb`); says on stderr what it
// dropped.  It counts the entries before the ablations drop any, so with
// `--no-heuristics` under memory pressure it may keep fewer than would fit:
// the safe side, and rare enough not to fit twice.  The side root LP race is
// turned off when its threads do not fit beside those kept.
std::size_t fit_to_memory(CliArgs& cli, const HighsLp& model) {
    const std::optional<double> budget =
        cli.memory_limit_mb ? cli.memory_limit_mb : mip_concurrent::available_memory_mb();
    if (!budget) {
        return cli.threads;
    }
    const double per_thread = mip_concurrent::thread_memory_mb(
        model.num_row_, model.num_col_, static_cast<double>(model.a_matrix_.numNz()));
    const std::size_t threads =
        mip_concurrent::threads_within_memory(cli.threads, per_thread, *budget);
    if (threads < cli.threads) {
        std::println(stderr,
                     "mip-concurrent: {} of {} threads fit {:.0f} MB at an estimated {:.0f} MB "
                     "each; the last {} entries are dropped",
                     threads, cli.threads, *budget, per_thread, cli.threads - threads);
    }
    if (cli.heuristics.root_lp_race != mip_concurrent::RootLpRace::kOff &&
        !mip_concurrent::root_lp_race_fits(threads, per_thread, *budget)) {
        std::println(stderr,
                     "mip-concurrent: the side root LP race's {} threads do not fit {:.0f} MB "
                     "beside {} at an estimated {:.0f} MB each; it is off",
                     mip_concurrent::kRootLpRaceThreads, *budget, threads, per_thread);
        cli.heuristics.root_lp_race = mip_concurrent::RootLpRace::kOff;
    }
    return threads;
}

// The race's worker configs: the portfolio's first `threads` entries, less
// what `cli`'s ablations drop or turn, with its per-worker settings and log
// files.  Refused when no HiGHS seat is left.
std::expected<std::vector<WorkerConfig>, std::string> worker_configs(
    const CliArgs& cli, const mip_concurrent::Portfolio& portfolio, std::size_t threads) {
    std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(portfolio, threads, cli.seed);
    // Before the ablations, so a seat's threads do not depend on them: an LNS
    // entry the ablation without solution exchange turns runs on one thread.
    mip_concurrent::share_seat_threads(configs, cli.seat_threads);
    if (cli.no_heuristics) {
        mip_concurrent::drop_heuristic_workers(configs);
    }
    if (cli.early_fj && !mip_concurrent::early_fj_worker(configs)) {
        std::println(stderr, "mip-concurrent: --early-fj changes nothing: {}",
                     cli.no_heuristics
                         ? std::string("--no-heuristics dropped the LocalMIP entries")
                         : std::format("no LocalMIP entry among the {} threads", configs.size()));
    }
    if (!cli.solution_exchange) {
        mip_concurrent::lns_to_default_seats(configs);
    }
    if (!mip_concurrent::has_mip_worker(configs)) {
        return std::unexpected(
            std::format("the portfolio's first {} entries hold no HiGHS seat", threads));
    }
    if (!cli.seat_local_search) {
        mip_concurrent::drop_seat_local_search(configs);
    }
    if (cli.dfs_seats) {
        mip_concurrent::use_dfs_seats(configs);
    }
    if (!cli.log_dir.empty()) {
        // HiGHS and LNS workers only: a LocalMIP or FJ worker writes no log.
        for (std::size_t i = 0; i < configs.size(); ++i) {
            if (configs[i].kind == mip_concurrent::WorkerKind::kMip ||
                configs[i].kind == mip_concurrent::WorkerKind::kLns) {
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

int run(std::span<const std::string_view> args) {
    auto cli = mip_concurrent::parse_args(args);
    if (!cli) {
        std::print(stderr, "mip-concurrent: {}\n\n{}", cli.error(), mip_concurrent::kUsage);
        return 2;
    }
    if (cli->help) {
        std::print("{}", mip_concurrent::kUsage);
        return 0;
    }
    const std::size_t cores = mip_concurrent::physical_cores();
    mip_concurrent::resolve_threads(*cli, cores);

    const auto portfolio = load_portfolio(*cli);
    if (!portfolio) {
        return fail(portfolio.error());
    }
    if (!cli->log_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(cli->log_dir, ec);
        if (ec) {
            return fail(
                std::format("cannot create log directory '{}': {}", cli->log_dir, ec.message()));
        }
    }
    const auto model = mip_concurrent::read_model(cli->model_path);
    if (!model) {
        return fail(model.error());
    }
    // `auto` settled on the model, so the memory guard and the core warning
    // count the side race only where it would start.
    if (!mip_concurrent::runs_root_lp_race(*model, cli->heuristics)) {
        cli->heuristics.root_lp_race = mip_concurrent::RootLpRace::kOff;
    }

    auto configs = worker_configs(*cli, *portfolio, fit_to_memory(*cli, *model));
    if (!configs) {
        return fail(configs.error());
    }
    // The threads that run: after the ablations and the memory guard, the
    // side root LP race's while the seats are at their roots included.
    const std::size_t sides = cli->heuristics.root_lp_race == mip_concurrent::RootLpRace::kOff
                                  ? 0
                                  : mip_concurrent::kRootLpRaceThreads;
    const std::size_t running = std::ranges::fold_left(
        *configs, sides,
        [](std::size_t sum, const WorkerConfig& config) { return sum + config.threads; });
    if (running > cores) {
        std::println(
            stderr, "mip-concurrent: warning: {} threads on {} physical cores{}", running, cores,
            sides > 0 ? std::format(", {} of them the side root LP race's", sides) : std::string());
    }
    const mip_concurrent::RaceResult race = mip_concurrent::race_highs(
        *model, *configs, cli->time_limit_s, std::stop_source{}, /*exchange=*/true, cli->gaps,
        cli->bound_sharing, cli->heuristics, cli->dual_confinement);
    print_result(race, *configs, cli->solution_exchange, cli->bound_sharing, cli->dual_confinement);
    return mip_concurrent::all_mip_workers_failed(*configs, race.workers) ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    // A worker's `std::exception` becomes that worker's error inside the race
    // (`RaceBoard::run_worker`); anything else a worker throws reaches here
    // through the race, after every worker has stopped.
    try {
        const std::vector<std::string_view> args(argv + 1, argv + argc);
        return run(args);
    } catch (const std::exception& error) {
        // stdio, not std::print, which could throw again.
        std::fprintf(stderr, "mip-concurrent: %s\n", error.what());
    } catch (...) {
        std::fputs("mip-concurrent: unknown exception\n", stderr);
    }
    return 1;
}
