#include "highs_solve.h"

#include "cli.h"
#include "Highs.h"
#include "highs_api.h"
#include "highs_portfolio.h"
#include "highs_worker.h"
#include "live_table.h"
#include "lp_data/HighsLp.h"
#include "original_model.h"
#include "portfolio.h"
#include "solution_files.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <format>
#include <optional>
#include <print>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

namespace mip_concurrent {

namespace {

// `message` to `callbacks.on_log`, when set.
void log(const Callbacks& callbacks, const std::string& message) {
    if (callbacks.on_log) {
        callbacks.on_log(message);
    }
}

// The portfolio the race uses: the built-in one, with `--config` on top.
std::expected<Portfolio, std::string> load_portfolio(const Options& options) {
    auto portfolio = parse_portfolio(kDefaultPortfolio);
    if (!portfolio) {
        return std::unexpected("built-in portfolio, " + portfolio.error());
    }
    if (!options.config_path.empty()) {
        auto config = read_portfolio_file(options.config_path);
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

// The threads of `options` whose estimated memory fits its limit, or the
// memory available now (SCIP's cap, see `thread_memory_mb`); logs what it
// dropped.  It counts the entries before the ablations drop any, so with
// `--no-heuristics` under memory pressure it may keep fewer than would fit:
// the safe side, and rare enough not to fit twice.  The side root LP race is
// turned off when its threads do not fit beside those kept.
std::size_t fit_to_memory(Options& options, const HighsLp& model, const Callbacks& callbacks) {
    const std::optional<double> budget =
        options.memory_limit_mb ? options.memory_limit_mb : available_memory_mb();
    if (!budget) {
        return options.threads;
    }
    const double per_thread = thread_memory_mb(model.num_row_, model.num_col_,
                                               static_cast<double>(model.a_matrix_.numNz()));
    const std::size_t threads = threads_within_memory(options.threads, per_thread, *budget);
    if (threads < options.threads) {
        log(callbacks,
            std::format("mip-concurrent: {} of {} threads fit {:.0f} MB at an estimated {:.0f} MB "
                        "each; the last {} entries are dropped",
                        threads, options.threads, *budget, per_thread, options.threads - threads));
    }
    if (options.heuristics.root_lp_race != RootLpRace::kOff &&
        !root_lp_race_fits(threads, per_thread, *budget)) {
        log(callbacks,
            std::format("mip-concurrent: the side root LP race's {} threads do not fit {:.0f} MB "
                        "beside {} at an estimated {:.0f} MB each; it is off",
                        kRootLpRaceThreads, *budget, threads, per_thread));
        options.heuristics.root_lp_race = RootLpRace::kOff;
    }
    return threads;
}

// The race's worker configs: the portfolio's first `threads` entries, less
// what `options`' ablations drop or turn, with its per-worker settings and
// log files.  Refused when no HiGHS seat is left.
std::expected<std::vector<WorkerConfig>, std::string> worker_configs(const Options& options,
                                                                     const Portfolio& portfolio,
                                                                     std::size_t threads,
                                                                     const Callbacks& callbacks) {
    std::vector<WorkerConfig> configs = assign_seats(portfolio, threads, options.seed);
    // Before the ablations, so a seat's threads do not depend on them: an LNS
    // entry the ablation without solution exchange turns runs on one thread.
    share_seat_threads(configs, options.seat_threads);
    if (options.no_heuristics) {
        drop_heuristic_workers(configs);
    }
    if (options.early_fj && !early_fj_worker(configs)) {
        log(callbacks, std::format("mip-concurrent: --early-fj changes nothing: {}",
                                   options.no_heuristics
                                       ? std::string("--no-heuristics dropped the LocalMIP entries")
                                       : std::format("no LocalMIP entry among the {} threads",
                                                     configs.size())));
    }
    if (!options.solution_exchange) {
        lns_to_default_seats(configs);
    }
    if (!has_mip_worker(configs)) {
        return std::unexpected(
            std::format("the portfolio's first {} entries hold no HiGHS seat", threads));
    }
    if (!options.seat_local_search) {
        drop_seat_local_search(configs);
    }
    if (options.dfs_seats) {
        use_dfs_seats(configs);
    }
    if (!options.log_dir.empty()) {
        // HiGHS and LNS workers only: a LocalMIP or FJ worker writes no log.
        for (std::size_t i = 0; i < configs.size(); ++i) {
            if (configs[i].kind == WorkerKind::kMip || configs[i].kind == WorkerKind::kLns) {
                configs[i].log_file =
                    (std::filesystem::path(options.log_dir) / std::format("worker_{}.log", i))
                        .string();
            }
        }
    }
    for (WorkerConfig& config : configs) {
        config.import_tries = options.import_tries;
        if (!options.permute_rows) {
            config.row_permutation = 0;
        }
        config.exports_bounds = options.dual_worker_exports || !config.dual_worker;
        config.reads_pool = options.solution_exchange;
        config.repair_imports = options.repair_imports;
        config.local_mip_violation_patience = options.local_mip_violation_patience;
        if (options.bound_import_any) {
            config.bound_strengthening = 0.0;
        }
    }
    return configs;
}

// `model` as the live table's header names it.
ModelSummary summary(const HighsLp& model) {
    const auto integers = std::ranges::count_if(
        model.integrality_, [](HighsVarType type) { return type != HighsVarType::kContinuous; });
    return {.name = model.model_name_,
            .rows = static_cast<std::size_t>(model.num_row_),
            .columns = static_cast<std::size_t>(model.num_col_),
            .integers = static_cast<std::size_t>(integers),
            .nonzeros = static_cast<std::size_t>(model.a_matrix_.numNz()),
            .sense = model.sense_ == ObjSense::kMinimize ? OriginalModel::Sense::kMinimize
                                                         : OriginalModel::Sense::kMaximize};
}

// Readies `--solution-dir` and `--solution-file` before the race, so a path
// that cannot take them fails at once rather than after a long solve:
// creates the directory, refuses one that holds an earlier race's files
// (their numbers would mix with this race's), and probes the first file
// the writer would create in it, and the file's own (`probe_solution_file`).
// A directory it created stays when this or a later setup step fails, as
// `--log-dir`'s does.
std::expected<void, std::string> prepare_solution_output(const Options& options) {
    if (!options.solution_dir.empty()) {
        const std::filesystem::path dir = options.solution_dir;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            return std::unexpected(std::format("cannot create solution directory '{}': {}",
                                               options.solution_dir, ec.message()));
        }
        if (holds_solution_files(dir)) {
            return std::unexpected(
                std::format("solution directory '{}' already holds sol-*.sol files: give one "
                            "without them",
                            options.solution_dir));
        }
        if (auto probed = probe_solution_file(dir / solution_file_name(1)); !probed) {
            return probed;
        }
    }
    if (!options.solution_file.empty()) {
        return probe_solution_file(options.solution_file);
    }
    return {};
}

}  // namespace

std::expected<SolvedRace, std::string> solve_race(const HighsLp& model, Options options,
                                                  std::stop_token stop, const Callbacks& callbacks,
                                                  LiveTable* live) {
    // The race's own stop, which the caller's `stop` requests from any thread
    // until the race returns; the callback is declared after the source, so
    // it is gone before the source is.  A stop already requested runs
    // nothing: no log directory, no warning.
    std::stop_source race_stop;
    const std::stop_callback forward(std::move(stop), [&race_stop] { race_stop.request_stop(); });
    if (race_stop.stop_requested()) {
        return std::unexpected("stopped before the race");
    }
    if (auto valid = validate(options); !valid) {
        return std::unexpected(std::move(valid.error()));
    }
    const std::size_t cores = physical_cores();
    resolve_threads(options, cores);

    const auto portfolio = load_portfolio(options);
    if (!portfolio) {
        return std::unexpected(portfolio.error());
    }
    if (!options.log_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(options.log_dir, ec);
        if (ec) {
            return std::unexpected(
                std::format("cannot create log directory '{}': {}", options.log_dir, ec.message()));
        }
    }
    if (auto output = prepare_solution_output(options); !output) {
        return std::unexpected(std::move(output.error()));
    }
    // `auto` settled on the model, so the memory guard and the core warning
    // count the side race only where it would start.
    if (!runs_root_lp_race(model, options.heuristics)) {
        options.heuristics.root_lp_race = RootLpRace::kOff;
    }

    auto configs =
        worker_configs(options, *portfolio, fit_to_memory(options, model, callbacks), callbacks);
    if (!configs) {
        return std::unexpected(std::move(configs.error()));
    }
    // The threads that run: after the ablations and the memory guard, the
    // side root LP race's while the seats are at their roots included.
    const std::size_t sides =
        options.heuristics.root_lp_race == RootLpRace::kOff ? 0 : kRootLpRaceThreads;
    const std::size_t running = std::ranges::fold_left(
        *configs, sides,
        [](std::size_t sum, const WorkerConfig& config) { return sum + config.threads; });
    if (running > cores) {
        log(callbacks,
            std::format("mip-concurrent: warning: {} threads on {} physical cores{}", running,
                        cores,
                        sides > 0 ? std::format(", {} of them the side root LP race's", sides)
                                  : std::string()));
    }
    // A stop during the setup (Ctrl-C from Python) starts no race.
    if (race_stop.stop_requested()) {
        return std::unexpected("stopped before the race");
    }
    if (live != nullptr) {
        live->header(summary(model), options, *configs);
    }
    try {
        RaceResult race =
            race_highs(model, *configs, options.time_limit_s, race_stop,
                       /*exchange=*/true, options.gaps, options.bound_sharing, options.heuristics,
                       options.dual_confinement, callbacks.on_incumbent, live,
                       {.file = options.solution_file, .dir = options.solution_dir});
        for (const std::string& error : race.solution_file_errors) {
            log(callbacks, std::format("mip-concurrent: warning: {}", error));
        }
        return SolvedRace{.race = std::move(race), .configs = std::move(*configs)};
    } catch (const std::invalid_argument& refused) {
        // A model whose columns the race cannot check solutions over.
        return std::unexpected(refused.what());
    }
}

std::expected<SolvedRace, std::string> solve_cli(const CliArgs& cli, std::stop_token stop,
                                                 LiveTable& live) {
    const auto model = read_model(cli.model_path);
    if (!model) {
        return std::unexpected(model.error());
    }
    const Callbacks callbacks{.on_incumbent = {}, .on_log = [](std::string_view message) {
                                  std::println(stderr, "{}", message);
                              }};
    return solve_race(*model, static_cast<const Options&>(cli), std::move(stop), callbacks, &live);
}

Result to_result(const SolvedRace& solved) {
    const RaceResult& race = solved.race;
    const auto seat = [&solved](std::size_t i) {
        return i < solved.configs.size() ? solved.configs[i].name : std::string("-");
    };
    Result result{
        .status = race.status,
        .reason = race.reason,
        .objective = race.objective,
        .dual_bound = race.dual_bound,
        .gap = race.gap,
        .solution = race.solution,
        .winner = race.winner,
        .winner_seat = race.winner ? std::optional(seat(*race.winner)) : std::nullopt,
        .run_time_s = race.run_time_s,
        .workers = {},
        .trace = race.trace,
    };
    result.workers.reserve(race.workers.size());
    for (std::size_t i = 0; i < race.workers.size(); ++i) {
        const WorkerResult& r = race.workers[i];
        result.workers.push_back({.seat = seat(i),
                                  .status = r.status,
                                  .primal_bound = r.primal_bound,
                                  .dual_bound = r.dual_bound,
                                  .run_time_s = r.run_time_s,
                                  .published = r.exchange.published,
                                  .imported = r.exchange.imported,
                                  .rejected = r.exchange.import_rejected,
                                  .detail = r.detail});
    }
    return result;
}

std::expected<Result, std::string> solve(const HighsModel& model, const Options& options,
                                         std::stop_token stop, const Callbacks& callbacks) {
    // Through a `Highs` of its own, which checks the model as HiGHS checks
    // any it is passed and keeps its matrix column-wise, as the race reads it.
    Highs highs;
    highs.setOptionValue("output_flag", false);
    if (highs.passModel(model) == HighsStatus::kError) {
        return std::unexpected("HiGHS refuses the model");
    }
    return solve(highs, options, std::move(stop), callbacks);
}

std::expected<Result, std::string> solve(const Highs& highs, const Options& options,
                                         std::stop_token stop, const Callbacks& callbacks) {
    const HighsModel& model = highs.getModel();
    if (auto raceable = check_raceable(model); !raceable) {
        return std::unexpected("the model " + raceable.error());
    }
    // HiGHS keeps a model column-wise only from `passModel` or a run on:
    // rows added since leave it row-wise, which the race does not read.
    auto solved = [&] {
        if (model.lp_.a_matrix_.isColwise()) {
            return solve_race(model.lp_, options, std::move(stop), callbacks);
        }
        HighsLp colwise = model.lp_;
        colwise.a_matrix_.ensureColwise();
        return solve_race(colwise, options, std::move(stop), callbacks);
    }();
    if (!solved) {
        return std::unexpected(std::move(solved.error()));
    }
    return to_result(*solved);
}

}  // namespace mip_concurrent
