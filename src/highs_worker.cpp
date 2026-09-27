#include "highs_worker.h"

#include "exchange_pool.h"
#include "Highs.h"
#include "highs_exchange.h"
#include "highs_heuristic_worker.h"
#include "highs_original_model.h"
#include "original_model.h"
#include "race_board.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <fstream>
#include <functional>
#include <ios>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mip_concurrent {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

// Entries the race's exchange pool keeps, as mip-heuristics' own
// `kPoolCapacity`.
constexpr int kExchangeCapacity = 10;

template <typename T>
std::expected<void, std::string> set_option(Highs& highs, const std::string& name, const T& value) {
    if (highs.setOptionValue(name, value) == HighsStatus::kError) {
        return std::unexpected(std::format("HiGHS rejected option '{}'", name));
    }
    return {};
}

std::expected<void, std::string> apply_options(Highs& highs,
                                               std::span<const OptionSetting> options) {
    for (const OptionSetting& option : options) {
        if (highs.setOptionValue(option.name, option.value) == HighsStatus::kError) {
            return std::unexpected(
                std::format("option '{}' is unknown to HiGHS or cannot take the value '{}'",
                            option.name, option.value));
        }
    }
    return {};
}

// Everything a worker sets before its first run.  Output is off while the
// config's options are applied, and the worker-owned options come after them,
// so a config can neither log to the console nor override one.  `threads`
// must be set before the run: HiGHS's scheduler is thread-local and sized by
// the first run on its thread, and with `threads=0` that run starts a thread
// pool of its own.  Concurrent HiGHS instances must all use the same `threads`
// value, so it is 1 everywhere.  The optimality gaps are the race's, the same
// for every worker.
std::expected<void, std::string> configure(Highs& highs, const WorkerConfig& config,
                                           const GapLimits& gaps) {
    auto set =
        set_option(highs, "output_flag", false)
            .and_then([&] { return apply_options(highs, config.options); })
            .and_then([&] { return set_option(highs, "threads", HighsInt{1}); })
            .and_then([&] { return set_option(highs, "parallel", kHighsOffString); })
            .and_then([&] { return set_option(highs, "random_seed", HighsInt{config.seed}); })
            .and_then([&] { return set_option(highs, "mip_rel_gap", gaps.relative); })
            .and_then([&] { return set_option(highs, "mip_abs_gap", gaps.absolute); });
    if (set && !config.log_file.empty()) {
        // HiGHS appends to its log file and ignores a failed open: start the
        // file empty here, and refuse a path that cannot be written.
        if (!std::ofstream(config.log_file, std::ios::trunc)) {
            return std::unexpected(std::format("cannot write log file '{}'", config.log_file));
        }
        set = set_option(highs, "log_to_console", false)
                  .and_then([&] { return set_option(highs, "log_file", config.log_file); })
                  .and_then([&] { return set_option(highs, "output_flag", true); });
    }
    return set;
}

WorkerStatus to_worker_status(HighsModelStatus status) {
    switch (status) {
        case HighsModelStatus::kOptimal:
            return WorkerStatus::kOptimal;
        case HighsModelStatus::kInfeasible:
            return WorkerStatus::kInfeasible;
        case HighsModelStatus::kUnbounded:
            return WorkerStatus::kUnbounded;
        case HighsModelStatus::kUnboundedOrInfeasible:
            return WorkerStatus::kUnboundedOrInfeasible;
        case HighsModelStatus::kTimeLimit:
        case HighsModelStatus::kInterrupt:
            return WorkerStatus::kStopped;
        case HighsModelStatus::kObjectiveBound:
        case HighsModelStatus::kObjectiveTarget:
        case HighsModelStatus::kIterationLimit:
        case HighsModelStatus::kSolutionLimit:
        case HighsModelStatus::kMemoryLimit:
            return WorkerStatus::kOtherLimit;
        case HighsModelStatus::kNotset:
        case HighsModelStatus::kLoadError:
        case HighsModelStatus::kModelError:
        case HighsModelStatus::kPresolveError:
        case HighsModelStatus::kSolveError:
        case HighsModelStatus::kPostsolveError:
        case HighsModelStatus::kModelEmpty:
        case HighsModelStatus::kUnknown:
        // Set only by the MIP solver's terminator, which starts empty and
        // which nothing in the pinned HiGHS activates (sub-MIPs copy their
        // parent's), so a worker cannot end with it.
        case HighsModelStatus::kHighsInterrupt:
            return WorkerStatus::kError;
    }
    return WorkerStatus::kError;
}

// The one callback.  HiGHS polls the interrupt at its MIP limit checks,
// answered from the race's shared stop signal; with an exchange, it reports
// each new incumbent, which is published, and asks for a user solution after
// setup, at five root points and before each dive, which is pulled.  Every
// MIP callback carries the current primal bound, which settles a pending
// import.  With a board, every MIP callback also reports the worker's dual
// bound and checks the race's gap; the interrupt's answer is read after
// that, so a gap stop reaches this worker at the same callback.  The callback
// holds `exchange` and `board` by reference: HiGHS invokes it only inside
// `Highs::run`, and both outlive that call, `exchange` as a local of
// `run_highs_worker` and `board` as the race's.
void start_callbacks(Highs& highs, std::stop_token stop, std::optional<ExchangeSide>& exchange,
                     RaceBoard* board, bool at_race_tolerance) {
    highs.setCallback([stop = std::move(stop), &exchange, board, at_race_tolerance](
                          int callback_type, const std::string& /*message*/,
                          const HighsCallbackOutput* data_out, HighsCallbackInput* data_in,
                          void* /*user_data*/) {
        if (exchange) {
            exchange->on_callback(callback_type, *data_out, *data_in);
        }
        if (board != nullptr) {
            board->report_dual(data_out->mip_dual_bound, at_race_tolerance);
            board->check_gap();
        }
        if (callback_type == kCallbackMipInterrupt) {
            data_in->user_interrupt = stop.stop_requested();
        }
    });
    highs.startCallback(kCallbackMipInterrupt);
    if (exchange) {
        highs.startCallback(kCallbackMipImprovingSolution);
        highs.startCallback(kCallbackMipUserSolution);
    }
}

}  // namespace

std::expected<HighsLp, std::string> read_model(const std::string& path) {
    Highs highs;
    highs.setOptionValue("output_flag", false);
    if (highs.readModel(path) == HighsStatus::kError) {
        return std::unexpected(std::format("cannot read model '{}'", path));
    }
    const HighsModel& model = highs.getModel();
    if (model.isQp()) {
        return std::unexpected(std::format("model '{}' has a quadratic objective", path));
    }
    if (!model.isMip()) {
        return std::unexpected(std::format("model '{}' has no integer variables", path));
    }
    return model.lp_;
}

std::expected<void, std::string> check_options(std::span<const OptionSetting> options) {
    for (const OptionSetting& option : options) {
        if (std::ranges::contains(kRefusedOptions, option.name)) {
            return std::unexpected(std::format(
                "option '{}' is set by the race, would change the model or what a worker's "
                "result means, or writes a file; a config may not set it",
                option.name));
        }
    }
    Highs highs;
    highs.setOptionValue("output_flag", false);
    return apply_options(highs, options);
}

std::expected<void, std::string> check_portfolio(const Portfolio& portfolio) {
    const std::size_t seats = std::max<std::size_t>(portfolio.seats.size(), 1);
    for (const WorkerConfig& seat : assign_seats(portfolio, seats, 0)) {
        if (auto checked = check_options(seat.options); !checked) {
            return std::unexpected(std::format("seat '{}': {}", seat.name, checked.error()));
        }
    }
    return {};
}

WorkerResult run_highs_worker(const HighsLp& model, const WorkerConfig& config,
                              std::stop_token stop, std::chrono::steady_clock::time_point deadline,
                              ExchangePool* pool, int worker, RaceBoard* board,
                              bool at_race_tolerance) {
    WorkerResult result;
    Highs highs;
    const GapLimits gaps = board != nullptr ? board->gaps() : GapLimits{};
    if (auto configured = configure(highs, config, gaps); !configured) {
        result.detail = std::move(configured.error());
        return result;
    }
    HighsInt threads = 0;
    highs.getOptionValue("threads", threads);
    if (threads != 1) {
        result.detail = std::format("HiGHS has threads={}, not 1", threads);
        return result;
    }
    if (highs.passModel(model) == HighsStatus::kError) {
        result.detail = "HiGHS rejected the model";
        return result;
    }

    std::optional<ExchangeSide> exchange;
    if (pool != nullptr) {
        exchange.emplace(*pool, worker, model.sense_);
    }
    start_callbacks(highs, std::move(stop), exchange, board, at_race_tolerance);

    // HiGHS's clock starts inside `run`, so the limit is what is left of the
    // deadline now, after the setup and the model copy above.
    if (deadline != std::chrono::steady_clock::time_point::max()) {
        const double left =
            std::chrono::duration<double>(deadline - std::chrono::steady_clock::now()).count();
        if (auto set = set_option(highs, "time_limit", std::max(left, 0.0)); !set) {
            result.detail = std::move(set.error());
            return result;
        }
    }

    const HighsStatus run_status = highs.run();
    const HighsModelStatus model_status = highs.getModelStatus();
    result.status =
        run_status == HighsStatus::kError ? WorkerStatus::kError : to_worker_status(model_status);
    result.detail = run_status == HighsStatus::kError
                        ? std::format("HiGHS run failed, model status '{}'",
                                      highs.modelStatusToString(model_status))
                        : highs.modelStatusToString(model_status);
    result.run_time_s = highs.getRunTime();

    // HiGHS reports both bounds in the model's own sense; the infinities
    // standing in for missing ones are chosen here to match.
    const double sense = model.sense_ == ObjSense::kMinimize ? 1.0 : -1.0;
    const HighsInfo& info = highs.getInfo();
    const HighsSolution& solution = highs.getSolution();
    result.primal_bound = solution.value_valid ? info.objective_function_value : sense * kInf;
    result.dual_bound = info.valid ? info.mip_dual_bound : -sense * kInf;
    if (solution.value_valid) {
        result.solution = solution.col_value;
    }
    if (exchange) {
        result.exchange = exchange->finish(result.primal_bound);
        const ExchangeCounts& c = result.exchange;
        highsLogUser(highs.getOptions().log_options, HighsLogType::kInfo,
                     "mip-concurrent worker %d exchange: published %zu (%zu new best, %zu "
                     "refused), imported %zu, import rejected %zu\n",
                     worker, c.published, c.new_best, c.publish_refused, c.imported,
                     c.import_rejected);
    }
    return result;
}

std::vector<double> feasibility_tolerances(std::span<const WorkerConfig> configs) {
    static constexpr std::string_view kName = "mip_feasibility_tolerance";
    Highs parser;
    parser.setOptionValue("output_flag", false);
    const double default_tolerance = parser.getOptions().mip_feasibility_tolerance;
    std::vector<double> tolerances;
    tolerances.reserve(configs.size());
    for (const WorkerConfig& config : configs) {
        // As `apply_options` does: in order, the last setting wins, parsed by
        // HiGHS itself.  One HiGHS rejects leaves the worker failing at
        // configure time, so it counts for nothing here.
        double tolerance = default_tolerance;
        for (const OptionSetting& option : config.options) {
            if (option.name == kName &&
                parser.setOptionValue(option.name, option.value) != HighsStatus::kError) {
                tolerance = parser.getOptions().mip_feasibility_tolerance;
            }
        }
        tolerances.push_back(tolerance);
    }
    return tolerances;
}

namespace {

// The MIP workers' entries of `tolerances`, one per config: a heuristic
// worker's counts for nothing.
std::vector<double> mip_tolerances(std::span<const WorkerConfig> configs,
                                   std::span<const double> tolerances) {
    std::vector<double> mip;
    mip.reserve(configs.size());
    for (std::size_t i = 0; i < configs.size(); ++i) {
        if (configs[i].kind == WorkerKind::kMip) {
            mip.push_back(tolerances[i]);
        }
    }
    return mip;
}

// The loosest of `tolerances`; HiGHS's default when there are none.
double loosest_of(std::span<const double> tolerances) {
    return tolerances.empty() ? Highs{}.getOptions().mip_feasibility_tolerance
                              : std::ranges::max(tolerances);
}

}  // namespace

double exchange_tolerance(std::span<const WorkerConfig> configs) {
    return loosest_of(mip_tolerances(configs, feasibility_tolerances(configs)));
}

double heuristic_tolerance(std::span<const WorkerConfig> configs) {
    const std::vector<double> mip = mip_tolerances(configs, feasibility_tolerances(configs));
    return mip.empty() ? Highs{}.getOptions().mip_feasibility_tolerance : std::ranges::min(mip);
}

RaceResult race_highs(const HighsLp& model, std::span<const WorkerConfig> configs,
                      double time_limit_s, std::stop_source stop, bool exchange, GapLimits gaps) {
    const auto is_mip = [](const WorkerConfig& config) { return config.kind == WorkerKind::kMip; };
    const auto mip_workers = static_cast<std::size_t>(std::ranges::count_if(configs, is_mip));
    const bool has_heuristics = mip_workers < configs.size();
    if (has_heuristics && !exchange) {
        throw std::invalid_argument(
            "heuristic workers need the solution pool, which a race "
            "without exchange does not have");
    }
    // Heuristic workers return only on the race's stop, which the board
    // requests once its last MIP worker returns; with none, only the time
    // limit would end the race.
    if (has_heuristics && mip_workers == 0 && !(time_limit_s < kNoTimeLimit)) {
        throw std::invalid_argument(
            "a race of heuristic workers alone needs a time limit: nothing else ends it");
    }
    // The original model the final solution is re-checked against, and the
    // race's exchange pool checks every published one against.  At the
    // loosest MIP worker tolerance (see `exchange_tolerance`).
    const std::vector<double> tolerances = feasibility_tolerances(configs);
    const double loosest = exchange_tolerance(configs);
    auto made = to_original_model(model, loosest);
    if (!made) {
        throw std::invalid_argument(std::format("cannot race this model: {}", made.error()));
    }
    const OriginalModel original = std::move(*made);
    // The pool and the board, owned here for the race's duration.  The board
    // counts the MIP workers only: a heuristic worker proves nothing and
    // returns only on the race's stop.
    std::optional<ExchangePool> pool;
    if (exchange) {
        pool.emplace(original, kExchangeCapacity);
    }
    ExchangePool* shared = pool ? &*pool : nullptr;
    RaceBoard board(shared, original.sense, stop, gaps, mip_workers);
    // A heuristic worker's new best can close the race's gap as a MIP
    // worker's can; it checks it on its own thread, as they do.
    const std::function<void()> check_gap = [&board] { board.check_gap(); };
    // The heuristic workers' view of the model, built once and read by all
    // of them.  At the tightest MIP worker's tolerance, so each MIP worker
    // can import what they publish.
    std::optional<HeuristicModel> heuristics;
    std::string heuristics_refused;
    if (has_heuristics) {
        try {
            heuristics.emplace(model, heuristic_tolerance(configs),
                               HighsOptions{}.small_matrix_value);
        } catch (const std::invalid_argument& refused) {
            // The HiGHS workers race alone and decide the model as they
            // would without the heuristic workers, which report the refusal.
            heuristics_refused = refused.what();
        }
    }

    using Clock = std::chrono::steady_clock;
    // The race's deadline, which every worker's own HiGHS limit counts down to.
    const Clock::time_point deadline =
        time_limit_s < kNoTimeLimit
            ? Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                 std::chrono::duration<double>(std::max(time_limit_s, 0.0)))
            : Clock::time_point::max();
    std::vector<WorkerResult> workers =
        race(configs.size(), time_limit_s, std::move(stop),
             [&](std::size_t worker, std::stop_token token) {
                 const WorkerConfig& config = configs[worker];
                 if (!is_mip(config)) {
                     if (!heuristics) {
                         return WorkerResult{.kind = config.kind,
                                             .status = WorkerStatus::kError,
                                             .detail = heuristics_refused};
                     }
                     return run_heuristic_worker(*heuristics, config, token, *shared,
                                                 static_cast<int>(worker), check_gap);
                 }
                 const bool at_race_tolerance = tolerances[worker] == loosest;
                 WorkerResult result =
                     run_highs_worker(model, config, std::move(token), deadline, shared,
                                      static_cast<int>(worker), &board, at_race_tolerance);
                 result.at_race_tolerance = at_race_tolerance;
                 board.worker_done(result.status, result.exchange.imported > 0, at_race_tolerance);
                 return result;
             });
    const bool time_limit_reached =
        deadline != Clock::time_point::max() && Clock::now() >= deadline;
    return summarize(std::move(workers), shared, original, board, time_limit_reached);
}

}  // namespace mip_concurrent
