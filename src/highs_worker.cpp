#include "highs_worker.h"

#include "bound_pool.h"
#include "exchange_pool.h"
#include "Highs.h"
#include "highs_exchange.h"
#include "highs_heuristic_worker.h"
#include "highs_lns_worker.h"
#include "highs_local_search.h"
#include "highs_original_model.h"
#include "highs_portfolio.h"
#include "highs_root_lp_race.h"
#include "highs_run.h"
#include "incumbent_trace.h"
#include "least_violated.h"
#include "live_table.h"
#include "lns.h"
#include "lp_data/HighsModelUtils.h"
#include "original_model.h"
#include "race_board.h"
#include "rng.h"
#include "solution_files.h"

#include <algorithm>
#include <array>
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
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace mip_concurrent {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

// Entries the race's exchange pool keeps, as mip-heuristics' own
// `kPoolCapacity`.
constexpr int kExchangeCapacity = 10;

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
// must be set before the run: HiGHS's scheduler is thread-local, sized by
// the first run on its thread, and every later run there must ask for that
// size.  Each worker runs on a thread of its own, so its scheduler is its
// own: `config.threads` threads, its own and a pool of the rest, with
// parallelism off at one thread and HiGHS's choice above it (its parallel
// tree search, #118).  The optimality gaps are the race's, the same for
// every worker.  mip-heuristics' long-lived arm is off unless the config's
// options turn it on (`cpu_long_lived`; `confine_gpu_arm` does for one seat).
std::expected<void, std::string> configure(Highs& highs, const WorkerConfig& config,
                                           const GapLimits& gaps) {
    const auto threads = static_cast<HighsInt>(config.threads);
    auto set =
        set_option(highs, "output_flag", false)
            .and_then([&] { return cpu_long_lived(highs); })
            .and_then([&] { return apply_options(highs, config.options); })
            .and_then([&] { return set_option(highs, "threads", threads); })
            .and_then([&] {
                return set_option(highs, "parallel",
                                  threads == 1 ? kHighsOffString : kHighsChooseString);
            })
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
        // The race's stop reaches HiGHS through its MIP terminator
        // (`run_highs_worker`), which ends the run with kHighsInterrupt.
        case HighsModelStatus::kTimeLimit:
        case HighsModelStatus::kInterrupt:
        case HighsModelStatus::kHighsInterrupt:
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
            return WorkerStatus::kError;
    }
    return WorkerStatus::kError;
}

// The one callback.  HiGHS calls it at each of its MIP limit checks (the
// interrupt callback, never answered: the race's stop reaches HiGHS through
// its terminator, see `run_highs_worker`); with an exchange, it reports each
// new incumbent, which is published.  It asks for a user solution after
// setup, at five root points and before each plunge, which supplies none:
// imports do not go through the callback, HiGHS polls the exchange's hook
// itself (see `ExchangeSide`).  The first query of the root node's
// evaluation stamps `search_started` (`WorkerResult::search_started`),
// which, like the callback, lives on the worker's thread.  With a board,
// every MIP callback also reports the worker's dual bound and checks the race's gap; a gap stop
// sets every worker's terminator before the check returns, so this worker stops at its next limit
// check.  It also hands the board the nodes searched since the last, `nodes` keeping the highest
// count so far: HiGHS's default, -1, and a count that falls add nothing.
// Without an exchange but with a `trace`, each new incumbent is recorded there as `worker`.
// The callback holds `exchange`, `board`, `trace`, `search_started` and `nodes` by reference: HiGHS
// invokes it only inside `Highs::run`, and all outlive that call, `exchange`, `search_started` and
// `nodes` as locals of `run_highs_worker`, the others as the race's.
void start_callbacks(Highs& highs, std::optional<ExchangeSide>& exchange, RaceBoard* board,
                     bool at_race_tolerance, IncumbentTrace* trace, int worker,
                     std::optional<std::chrono::steady_clock::time_point>& search_started,
                     std::int64_t& nodes) {
    if (exchange) {
        trace = nullptr;  // the pool records improvements
    }
    highs.setCallback([&exchange, board, at_race_tolerance, trace, worker, &search_started, &nodes](
                          int callback_type, const std::string& /*message*/,
                          const HighsCallbackOutput* data_out, HighsCallbackInput* data_in,
                          void* /*user_data*/) {
        if (callback_type == kCallbackMipUserSolution && !search_started &&
            data_out->external_solution_query_origin ==
                ExternalMipSolutionQueryOrigin::kExternalMipSolutionQueryOriginEvaluateRootNode0) {
            search_started = std::chrono::steady_clock::now();
        }
        if (callback_type == kCallbackMipImprovingSolution) {
            if (exchange) {
                exchange->publish(*data_out);
            } else if (trace != nullptr) {
                // HiGHS's incumbent in the original model's space, unchecked
                // (see `RaceResult::trace`); copied only for the files.
                std::shared_ptr<const std::vector<double>> solution;
                if (trace->keeps_solutions()) {
                    solution = std::make_shared<const std::vector<double>>(data_out->mip_solution);
                }
                trace->record(static_cast<std::size_t>(worker), data_out->objective_function_value,
                              incumbent_source(*data_out), std::move(solution));
            }
        }
        if (board != nullptr) {
            board->report_dual(data_out->mip_dual_bound, at_race_tolerance);
            if (data_out->mip_node_count > nodes) {
                board->count_nodes(data_out->mip_node_count - nodes);
                nodes = data_out->mip_node_count;
            }
            board->check_gap();
        }
    });
    highs.startCallback(kCallbackMipInterrupt);
    if (exchange || trace != nullptr) {
        highs.startCallback(kCallbackMipImprovingSolution);
    }
    if (exchange) {
        highs.setExternalExchange(exchange->hook());
    }
    // Supplies nothing: with an exchange HiGHS polls the hook first at each
    // of these queries.  It keeps them as callbacks, after setup, at the
    // root's five points and before each plunge, where the board checks the
    // gap; at the root nothing else calls back between them.  The root's
    // first, once its LP is loaded and before it is solved, also stamps
    // `search_started`, with or without an exchange: HiGHS's
    // `evaluateRootNode` queries it unconditionally on every seat (outside
    // a sub-MIP), again after a restart, which the stamp, set once, ignores.
    highs.startCallback(kCallbackMipUserSolution);
}

}  // namespace

std::expected<HighsLp, std::string> read_model(const std::string& path) {
    Highs highs;
    highs.setOptionValue("output_flag", false);
    if (highs.readModel(path) == HighsStatus::kError) {
        return std::unexpected(std::format("cannot read model '{}'", path));
    }
    const HighsModel& model = highs.getModel();
    if (auto raceable = check_raceable(model); !raceable) {
        return std::unexpected(std::format("model '{}' {}", path, raceable.error()));
    }
    return model.lp_;
}

std::expected<void, std::string> check_raceable(const HighsModel& model) {
    if (model.isQp()) {
        return std::unexpected("has a quadratic objective");
    }
    if (!model.isMip()) {
        return std::unexpected("has no integer variables");
    }
    return {};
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

static_assert(kDualPresolveRules ==
              ((1 << kPresolveRuleDominatedCol) | (1 << kPresolveRuleForcingCol) |
               (1 << kPresolveRuleDependentFreeCols) | (1 << kPresolveRuleParallelRowsAndCols) |
               (1 << kPresolveRuleDualFixing) | (1 << kPresolveRuleColStuffing) |
               (1 << kPresolveRuleDualFixProbing) | (1 << kPresolveRuleWeaklyDominatedCol)));

void confine_dual_reductions(std::span<WorkerConfig> configs, DualConfinement confinement) {
    static const std::string kRuleOff = "presolve_rule_off";
    Highs parser;
    parser.setOptionValue("output_flag", false);
    for (WorkerConfig& config : configs) {
        if (config.kind != WorkerKind::kMip || config.dual_worker) {
            continue;
        }
        config.options.push_back({.name = "mip_detect_symmetry", .value = "false"});
        if (confinement == DualConfinement::kStrong) {
            config.options.push_back({.name = "presolve_strong_dual_reductions", .value = "false"});
            continue;
        }
        // The mask the worker would run with, read as `feasibility_tolerances`
        // reads a tolerance: in order, the last setting wins, parsed by HiGHS
        // itself.  One HiGHS rejects leaves the worker failing at configure
        // time whatever follows it.
        parser.setOptionValue(kRuleOff, HighsInt{0});
        for (const OptionSetting& option : config.options) {
            if (option.name == kRuleOff) {
                parser.setOptionValue(option.name, option.value);
            }
        }
        const HighsInt mask = parser.getOptions().presolve_rule_off | kDualPresolveRules;
        config.options.push_back({.name = kRuleOff, .value = std::to_string(mask)});
    }
}

namespace {

// Fisher-Yates: `order[r]` is the model's row that becomes row r under
// `seed`.  The modulo's bias is below 2^-40 for any model HiGHS reads.
std::vector<HighsInt> row_order(std::size_t rows, std::uint32_t seed) {
    std::vector<HighsInt> order(rows);
    std::ranges::iota(order, HighsInt{0});
    Xoshiro256PlusPlus rng(seed);
    for (std::size_t i = rows; i > 1; --i) {
        std::swap(order[i - 1], order[rng() % i]);
    }
    return order;
}

}  // namespace

HighsLp permute_rows(const HighsLp& model, std::uint32_t seed) {
    HighsLp lp = model;
    if (seed == 0) {
        return lp;
    }
    lp.ensureColwise();
    const auto rows = static_cast<std::size_t>(lp.num_row_);
    const std::vector<HighsInt> order = row_order(rows, seed);
    std::vector<HighsInt> position(rows);
    for (std::size_t r = 0; r < rows; ++r) {
        position[static_cast<std::size_t>(order[r])] = static_cast<HighsInt>(r);
    }
    const auto reorder = [&]<typename T>(std::vector<T>& values) {
        if (values.size() != rows) {
            return;  // names are optional
        }
        std::vector<T> old = std::move(values);
        values.clear();
        values.reserve(rows);
        for (const HighsInt r : order) {
            values.push_back(std::move(old[static_cast<std::size_t>(r)]));
        }
    };
    reorder(lp.row_lower_);
    reorder(lp.row_upper_);
    reorder(lp.row_names_);
    lp.row_hash_.clear();
    HighsSparseMatrix& a = lp.a_matrix_;
    std::vector<std::pair<HighsInt, double>> column;
    for (HighsInt j = 0; j < lp.num_col_; ++j) {
        const auto begin = static_cast<std::size_t>(a.start_[j]);
        const auto end = static_cast<std::size_t>(a.start_[j + 1]);
        column.clear();
        for (std::size_t k = begin; k < end; ++k) {
            column.emplace_back(position[static_cast<std::size_t>(a.index_[k])], a.value_[k]);
        }
        std::ranges::sort(column, {}, &std::pair<HighsInt, double>::first);
        for (std::size_t k = begin; k < end; ++k) {
            std::tie(a.index_[k], a.value_[k]) = column[k - begin];
        }
    }
    return lp;
}

void drop_seat_local_search(std::span<WorkerConfig> configs) {
    for (WorkerConfig& config : configs) {
        if (config.kind == WorkerKind::kMip) {
            config.options.push_back({.name = "mip_local_search_freq", .value = "-1"});
        }
    }
}

void use_dfs_seats(std::span<WorkerConfig> configs) {
    for (WorkerConfig& config : configs) {
        const auto* const seat = std::ranges::find(kDfsSeats, config.name, &DfsSeat::name);
        if (config.kind != WorkerKind::kMip || seat == kDfsSeats.end()) {
            continue;
        }
        config.options.push_back(
            {.name = "mip_child_selection", .value = std::string(seat->child_selection)});
        config.options.push_back({.name = "mip_best_bound_interval", .value = "0"});
    }
}

void confine_gpu_arm(std::span<WorkerConfig> configs) {
    if (!heuristics::long_lived_gpu_default()) {
        return;
    }
    const auto first = std::ranges::find(configs, WorkerKind::kMip, &WorkerConfig::kind);
    if (first == configs.end()) {
        return;
    }
    const std::array<OptionSetting, 2> arm{{{.name = "mip_heuristic_long_lived", .value = "true"},
                                            {.name = "mip_heuristic_fj_gpu", .value = "true"}}};
    first->options.insert(first->options.begin(), arm.begin(), arm.end());
}

namespace {

// A seat's side of the side race (#97), with its row order; null without one.
std::unique_ptr<SeatRootLp> seat_root_lp(const HighsLp& model, const WorkerConfig& config,
                                         RootLpSides* sides) {
    if (sides == nullptr) {
        return nullptr;
    }
    std::vector<HighsInt> order;
    if (config.row_permutation != 0) {
        order = row_order(static_cast<std::size_t>(model.num_row_), config.row_permutation);
    }
    return std::make_unique<SeatRootLp>(*sides, std::move(order));
}

// The seat's root hooks: its root LP solution (#75) goes to `publish_to`'s
// root LP slot and tells `side` the seat is past its root; `side` arms the
// root basis hook.  Neither does anything when null.  The rows are permuted
// at most, never the columns, so HiGHS's original columns are the model's.
void set_root_hooks(Highs& highs, ExchangePool* publish_to, SeatRootLp* side) {
    if (publish_to == nullptr && side == nullptr) {
        return;
    }
    highs.setRootLpHook({.run = [publish_to, side](const std::vector<double>& x) {
        if (publish_to != nullptr) {
            (void)publish_to->publish_root_lp(x);
        }
        if (side != nullptr) {
            side->pass();
        }
    }});
    if (side != nullptr) {
        side->arm(highs);
    }
}

}  // namespace

WorkerResult run_highs_worker(const HighsLp& model, const WorkerConfig& config,
                              std::stop_token stop, std::chrono::steady_clock::time_point deadline,
                              ExchangePool* pool, int worker, RaceBoard* board,
                              bool at_race_tolerance, IncumbentTrace* trace, BoundPool* bounds,
                              bool continuous_bounds, bool publishes_root_lp, RootLpSides* sides) {
    // The seat's side of the side race (#97), told it is past its root at
    // its root LP solution or, failing that, on any way out.
    const std::unique_ptr<SeatRootLp> side = seat_root_lp(model, config, sides);
    // HiGHS reports both bounds in the model's own sense; the infinities
    // standing in for missing ones, on an early return too, match it.
    const double sense = model.sense_ == ObjSense::kMinimize ? 1.0 : -1.0;
    WorkerResult result = error_result(WorkerKind::kMip, sense, {});
    result.at_race_tolerance = at_race_tolerance;
    Highs highs;
    const GapLimits gaps = board != nullptr ? board->gaps() : GapLimits{};
    if (auto configured = configure(highs, config, gaps); !configured) {
        result.detail = std::move(configured.error());
        return result;
    }
    HighsInt threads = 0;
    highs.getOptionValue("threads", threads);
    if (std::cmp_not_equal(threads, config.threads)) {
        result.detail = std::format("HiGHS has threads={}, not {}", threads, config.threads);
        return result;
    }
    const HighsStatus passed = config.row_permutation == 0
                                   ? highs.passModel(model)
                                   : highs.passModel(permute_rows(model, config.row_permutation));
    if (passed == HighsStatus::kError) {
        result.detail = "HiGHS rejected the model";
        return result;
    }

    std::optional<ExchangeSide> exchange;
    if (pool != nullptr) {
        // A worker below the race's tolerance never exports: its propagation
        // rounds integer bounds with a smaller slack, and an exact continuous
        // bound of its sits further inside what is feasible at the race's
        // tolerance (every worker's may cut off a point feasible only at
        // tolerance; see the patch's export notes).
        exchange.emplace(*pool, worker, model.sense_,
                         ExchangeOptions{
                             .bounds = bounds,
                             .export_bounds = config.exports_bounds && at_race_tolerance,
                             .continuous_bounds = continuous_bounds,
                             .bound_strengthening = config.bound_strengthening,
                             .import_tries = config.import_tries,
                             .reads_pool = config.reads_pool,
                             .repair_imports = config.repair_imports,
                         });
    }
    std::int64_t nodes = 0;
    start_callbacks(highs, exchange, board, at_race_tolerance, trace, worker, result.search_started,
                    nodes);
    set_root_hooks(highs, publishes_root_lp ? pool : nullptr, side.get());
    // FJ and LocalMIP at the roots and in the tree, as the config's
    // `mip_local_search_freq` asks (none by HiGHS's default).
    SeatLocalSearch local_search(config.seed, highs.getOptions().mip_feasibility_tolerance,
                                 highs.getOptions().small_matrix_value, config.tree_local_search,
                                 config.local_mip_violation_patience,
                                 highs.getOptions().mip_heuristic_fj_native_equal);
    highs.setLocalSearchHook(local_search.hook());
    // The race's stop reaches a running call inside its attempts, before the
    // terminator's poll between them.
    const std::stop_callback stop_local_search(stop, [&local_search] { local_search.stop(); });

    // The race's stop, as HiGHS's MIP terminator; the deadline below covers
    // what it does not reach.
    const MipStopBridge stop_bridge(highs, std::move(stop));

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
    if (threads > 1) {
        // Joins the run's pool beyond this thread, so the run leaves no
        // thread behind and the calling thread may run HiGHS at another size
        // afterwards.  A single-threaded scheduler starts no thread, and a
        // later run at one thread reuses it.
        Highs::resetThreadScheduler(/*blocking=*/true);
    }
    const HighsModelStatus model_status = highs.getModelStatus();
    result.status =
        run_status == HighsStatus::kError ? WorkerStatus::kError : to_worker_status(model_status);
    result.detail = run_status == HighsStatus::kError
                        ? std::format("HiGHS run failed, model status '{}'",
                                      highs.modelStatusToString(model_status))
                        : highs.modelStatusToString(model_status);
    result.run_time_s = highs.getRunTime();
    if (side) {
        side->report(highs, result.root_basis_taken, result.root_lp_iterations, result.root_passed);
    }

    const HighsInfo& info = highs.getInfo();
    const HighsSolution& solution = highs.getSolution();
    result.primal_bound = solution.value_valid ? info.objective_function_value : sense * kInf;
    result.dual_bound = info.valid ? info.mip_dual_bound : -sense * kInf;
    if (solution.value_valid) {
        result.solution = solution.col_value;
    }
    if (const HighsLocalSearchHook& hook = highs.getLocalSearchHook();
        hook.root_calls + hook.tree_calls > 0) {
        highsLogUser(highs.getOptions().log_options, HighsLogType::kInfo,
                     "mip-concurrent worker %d local search: %lld at roots, %lld in the tree, "
                     "%lld solutions, %.6f s\n",
                     worker, static_cast<long long>(hook.root_calls),
                     static_cast<long long>(hook.tree_calls),
                     static_cast<long long>(hook.solutions), hook.time);
    }
    if (exchange) {
        result.exchange = exchange->finish(highs.getExternalExchange());
        const ExchangeCounts& c = result.exchange;
        highsLogUser(highs.getOptions().log_options, HighsLogType::kInfo,
                     "mip-concurrent worker %d exchange: published %zu (%zu new best, %zu "
                     "refused), imported %zu, import rejected %zu, repaired %zu of %zu, "
                     "cutoffs %zu, polls %zu, cutoff %.6f s, import %.6f s, publish %.6f s, "
                     "adopt %.6f s\n",
                     worker, c.published, c.new_best, c.publish_refused, c.imported,
                     c.import_rejected, c.import_repaired, c.import_repairs, c.cutoffs, c.polls,
                     c.cutoff_s, c.import_s, c.publish_s, c.adopt_s);
        if (bounds != nullptr) {
            highsLogUser(highs.getOptions().log_options, HighsLogType::kInfo,
                         "mip-concurrent worker %d bounds: exported %zu, imported %zu (%zu "
                         "infeasible), export %.6f s, import %.6f s; at the root exported %zu, "
                         "imported %zu\n",
                         worker, c.bounds_exported, c.bounds_imported, c.bound_import_infeasible,
                         c.bound_export_s, c.bound_import_s, c.root_bounds_exported,
                         c.root_bounds_imported);
        }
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

// The MIP workers' entries of `tolerances`, one per config: a heuristic or
// LNS worker's counts for nothing.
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

// The configs a race runs.  Shared bounds keep an optimal solution (see
// `ExchangeSide`) only if no two workers' strong dual reductions or symmetry
// handling combine: with `share_bounds`, all but the dual worker run without
// them, and a second dual worker that exports is refused (throws
// `std::invalid_argument`).
std::vector<WorkerConfig> race_configs(std::span<const WorkerConfig> configs, bool share_bounds,
                                       DualConfinement confinement) {
    std::vector<WorkerConfig> race(configs.begin(), configs.end());
    confine_gpu_arm(race);
    if (share_bounds) {
        const auto exporting_dual = std::ranges::count_if(race, [](const WorkerConfig& config) {
            return config.kind == WorkerKind::kMip && config.dual_worker && config.exports_bounds;
        });
        if (exporting_dual > 1) {
            throw std::invalid_argument(
                "with shared bounds at most one dual worker may export: two could keep "
                "different optima and the pool cut off both");
        }
        confine_dual_reductions(race, confinement);
    }
    return race;
}

// Throws `std::invalid_argument` for a mix of `workers` workers, `mip` of
// them MIP workers, that cannot race.  LNS, LocalMIP and FJ workers prove
// nothing and work through the pool only, so they need `exchange`; and they
// return only on the race's stop, which the board requests once its last MIP
// worker returns, so without MIP workers only the time limit (`limited`)
// would end the race.
void check_worker_mix(std::size_t workers, std::size_t mip, bool exchange, bool limited) {
    if (mip == workers) {
        return;
    }
    if (!exchange) {
        throw std::invalid_argument(
            "heuristic and LNS workers need the solution pool, which a race "
            "without exchange does not have");
    }
    if (mip == 0 && !limited) {
        throw std::invalid_argument(
            "a race of heuristic and LNS workers alone needs a time limit: nothing else ends it");
    }
}

// The loosest of `tolerances`; HiGHS's default when there are none.
double loosest_of(std::span<const double> tolerances) {
    return tolerances.empty() ? Highs{}.getOptions().mip_feasibility_tolerance
                              : std::ranges::max(tolerances);
}

// Closes the race's trace on its reported result.  When the trace's last
// entry is the reported objective up to the margin, the reported solution can
// be that entry's found again, an ulp better in another worker's arithmetic
// (a HiGHS worker reporting back the solution it imported), so the win goes
// to the entry's finder.  The last entry can also be better than the
// reported objective by more: without exchange, a worker's incumbent is
// traced before the race checks it, and the check may refuse it.
// `files`, when set, gets the reported solution as its last file, from the
// worker that reported it.
void close_trace(RaceResult& result, IncumbentTrace& trace, SolutionFiles* files) {
    result.trace = trace.finish(result.objective, result.winner);
    if (files != nullptr && result.winner && !result.trace.empty()) {
        files->post_reported(result.trace.back().time_s, result.objective, *result.winner,
                             result.solution);
    }
    if (result.winner && !result.trace.empty() &&
        std::abs(result.trace.back().objective - result.objective) <=
            kImportMargin * std::max(1.0, std::abs(result.objective))) {
        result.winner = result.trace.back().worker;
    }
}

// HiGHS's text for the model status that stands for `status`, a solution
// file's second line.
std::string highs_status_text(RaceStatus status) {
    switch (status) {
        case RaceStatus::kOptimal:
            return utilModelStatusToString(HighsModelStatus::kOptimal);
        case RaceStatus::kInfeasible:
            return utilModelStatusToString(HighsModelStatus::kInfeasible);
        case RaceStatus::kUnbounded:
            return utilModelStatusToString(HighsModelStatus::kUnbounded);
        case RaceStatus::kUnboundedOrInfeasible:
            return utilModelStatusToString(HighsModelStatus::kUnboundedOrInfeasible);
        case RaceStatus::kTimeLimit:
            return utilModelStatusToString(HighsModelStatus::kTimeLimit);
        case RaceStatus::kInterrupted:
            return utilModelStatusToString(HighsModelStatus::kInterrupt);
        case RaceStatus::kError:
            return utilModelStatusToString(HighsModelStatus::kSolveError);
    }
    return utilModelStatusToString(HighsModelStatus::kUnknown);
}

// `output.dir`'s writer, started at the race's `start`; null without one.
std::unique_ptr<SolutionFiles> solution_files_for(const SolutionOutput& output,
                                                  const OriginalModel& original,
                                                  const SolutionNames& names) {
    if (output.dir.empty()) {
        return nullptr;
    }
    return std::make_unique<SolutionFiles>(output.dir, original, names);
}

// Writes the race's last solution files once its result is final: waits for
// `files` (null: no `--solution-dir`), then writes the reported solution to
// `output.file`, each failure a line of `result.solution_file_errors`.
void write_solutions(RaceResult& result, SolutionFiles* files, const SolutionOutput& output,
                     const OriginalModel& original, const SolutionNames& names) {
    if (files != nullptr) {
        if (auto failed = files->finish()) {
            result.solution_file_errors.push_back(std::move(*failed));
        }
    }
    if (!output.file.empty()) {
        const std::string status = highs_status_text(result.status);
        auto written = write_solution_file(output.file, original, names, result.solution,
                                           {.status = status,
                                            .comment = {},
                                            .objective = result.objective,
                                            .dual_bound = result.dual_bound,
                                            .gap = result.gap});
        if (!written) {
            result.solution_file_errors.push_back(std::move(written.error()));
        }
    }
}

// What the LocalMIP, FJ and LNS workers share, built once per race in
// place, before any worker starts, and read-only to them after but for the
// retained point, which is thread-safe.
struct HeuristicShared {
    HeuristicShared(const HighsLp& lp, std::span<const WorkerConfig> configs, double feastol,
                    const HeuristicSettings& settings) {
        const auto is_local_search = [](const WorkerConfig& config) {
            return config.kind == WorkerKind::kLocalMip || config.kind == WorkerKind::kFj;
        };
        if (!std::ranges::any_of(configs, is_local_search)) {
            return;
        }
        try {
            model.emplace(lp, feastol, HighsOptions{}.small_matrix_value,
                          settings.local_search_presolve);
        } catch (const std::invalid_argument& refusal) {
            // The HiGHS workers race alone and decide the model as they
            // would without the heuristic workers, which report the refusal.
            refused = refusal.what();
            return;
        }
        const auto is_lns = [](const WorkerConfig& config) {
            return config.kind == WorkerKind::kLns;
        };
        if (settings.lns_least_violated_start && std::ranges::any_of(configs, is_lns)) {
            least_violated.emplace();
            lns_start = least_violated_start(*model, *least_violated);
        }
    }

    // `lns_start` refers to the members below, so the struct stays put.
    HeuristicShared(const HeuristicShared&) = delete;
    HeuristicShared& operator=(const HeuristicShared&) = delete;
    HeuristicShared(HeuristicShared&&) = delete;
    HeuristicShared& operator=(HeuristicShared&&) = delete;
    ~HeuristicShared() = default;

    [[nodiscard]] LeastViolatedPoint* retained() {
        return least_violated ? &*least_violated : nullptr;
    }

    // The LocalMIP and FJ workers' view of the model, only for them: an LNS
    // worker sub-solves the HiGHS model itself.  Empty without such a worker
    // or when mip-heuristics refuses the model, `refused` then saying why.
    std::optional<HeuristicModel> model;
    std::string refused;
    // Where the LocalMIP searches retain their least-violated point, and the
    // LNS workers' start from it while the pool is empty (#52); only when
    // both kinds run.
    std::optional<LeastViolatedPoint> least_violated;
    std::function<bool(std::vector<double>&)> lns_start;
};

}  // namespace

double exchange_tolerance(std::span<const WorkerConfig> configs) {
    return loosest_of(mip_tolerances(configs, feasibility_tolerances(configs)));
}

double heuristic_tolerance(std::span<const WorkerConfig> configs) {
    const std::vector<double> mip = mip_tolerances(configs, feasibility_tolerances(configs));
    return mip.empty() ? Highs{}.getOptions().mip_feasibility_tolerance : std::ranges::min(mip);
}

bool runs_root_lp_race(const HighsLp& model, const HeuristicSettings& settings) {
    switch (settings.root_lp_race) {
        case RootLpRace::kOff:
            return false;
        case RootLpRace::kOn:
            return true;
        case RootLpRace::kAuto:
            return static_cast<double>(model.a_matrix_.numNz()) >=
                   settings.root_lp_race_min_nonzeros;
    }
    return false;
}

namespace {

// Starts the side race in `sides` for `seats` HiGHS seats when there are
// any and `settings` start it on `model`.
void start_root_lp_race(std::optional<RootLpSides>& sides, const HighsLp& model,
                        const HeuristicSettings& settings, std::size_t seats,
                        std::chrono::steady_clock::time_point deadline) {
    if (seats > 0 && runs_root_lp_race(model, settings)) {
        sides.emplace(model, seats, deadline);
    }
}

// The side race's report, from its finished `sides` (null: it did not
// run), timed from `start`.
void report_root_lp_race(const RootLpSides* sides, std::chrono::steady_clock::time_point start,
                         RaceResult& result) {
    if (sides == nullptr) {
        return;
    }
    const RootLpSlot& slot = sides->slot();
    result.root_lp_race = true;
    if (slot.state() == RootLpSlot::State::kReady) {
        result.root_lp_race_winner = slot.basis().solver;
        result.root_lp_race_s = std::chrono::duration<double>(slot.basis().at - start).count();
    }
}

}  // namespace

RaceResult race_highs(const HighsLp& model, std::span<const WorkerConfig> configs,
                      double time_limit_s, std::stop_source stop, bool exchange, GapLimits gaps,
                      BoundSharing bound_sharing, const HeuristicSettings& settings,
                      DualConfinement confinement, IncumbentTrace::OnRecord on_incumbent,
                      LiveTable* live, const SolutionOutput& output) {
    using Clock = std::chrono::steady_clock;
    // The race's clock: the deadline every worker's own HiGHS limit counts
    // down to, and the origin of the trace's times.
    const Clock::time_point start = Clock::now();
    const double cpu_started = process_cpu_seconds();
    const bool limited = time_limit_s < kNoTimeLimit;
    const Clock::time_point deadline =
        limited ? start + std::chrono::duration_cast<Clock::duration>(
                              std::chrono::duration<double>(std::max(time_limit_s, 0.0)))
                : Clock::time_point::max();
    const bool share_bounds = exchange && bound_sharing != BoundSharing::kOff;
    const std::vector<WorkerConfig> confined = race_configs(configs, share_bounds, confinement);
    configs = confined;
    const auto is_mip = [](const WorkerConfig& config) { return config.kind == WorkerKind::kMip; };
    const auto mip_workers = static_cast<std::size_t>(std::ranges::count_if(configs, is_mip));
    check_worker_mix(configs.size(), mip_workers, exchange, limited);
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
    // The solution files, the trace, the pool and the board, owned here for
    // the race's duration, each declared before what writes to it: the files
    // before the trace, the trace before the pool.  The board counts the MIP
    // workers only: a heuristic worker proves nothing and returns only on the
    // race's stop.
    const SolutionNames names{.columns = model.col_names_, .rows = model.row_names_};
    const std::unique_ptr<SolutionFiles> files = solution_files_for(output, original, names);
    SolutionFiles* const solution_files = files.get();
    IncumbentTrace trace(original.sense, start, std::move(on_incumbent), solution_files);
    std::optional<ExchangePool> pool;
    if (exchange) {
        pool.emplace(original, kExchangeCapacity, &trace);
    }
    ExchangePool* shared = pool ? &*pool : nullptr;
    // The bound pool, over the original model's columns and bounds; only the
    // HiGHS workers use it.
    std::optional<BoundPool> bound_pool;
    if (share_bounds) {
        bound_pool.emplace(original.col_lower, original.col_upper);
    }
    BoundPool* bounds = bound_pool ? &*bound_pool : nullptr;
    RaceBoard board(shared, original.sense, stop, gaps, mip_workers);
    // A heuristic or LNS worker's new best can close the race's gap as a MIP
    // worker's can; it checks it on its own thread, as they do.
    const std::function<void()> check_gap = [&board] { board.check_gap(); };
    // The heuristic and LNS workers search at the tightest MIP worker's
    // tolerance, so each MIP worker can import what they publish.
    const double heuristic_feastol = heuristic_tolerance(configs);
    HeuristicShared heuristics(model, configs, heuristic_feastol, settings);

    // The LNS adaptation at its defaults, with the race's neighbourhood limit
    // and #50's options.
    LnsParams lns_params;
    lns_params.time_limit_s = settings.lns_time_limit_s;
    lns_params.min_improve = settings.lns_min_improve;
    lns_params.live_cutoff = settings.lns_live_cutoff;
    lns_params.extended_operators = settings.lns_extended_operators;
    // The LNS worker reads the bound pool unless told not to (#50).
    BoundPool* lns_bounds = settings.lns_pool_bounds ? bounds : nullptr;

    // The side race of the root LP (#97), for the HiGHS seats, started here
    // so it runs beside their presolve; stopped once each is past its root.
    std::optional<RootLpSides> sides;
    start_root_lp_race(sides, model, settings, mip_workers, deadline);
    RootLpSides* const side_race = sides ? &*sides : nullptr;

    // The first HiGHS seat publishes the root LP solution (#75).
    const auto root_lp_seat =
        static_cast<std::size_t>(std::ranges::find_if(configs, is_mip) - configs.begin());

    const double sense = model.sense_ == ObjSense::kMinimize ? 1.0 : -1.0;
    // Everything shared is built: the rest of the clock is the workers'.
    const double setup_time_s = std::chrono::duration<double>(Clock::now() - start).count();
    // The live table's rows, written by this thread while it waits.  The
    // clock is read before the trace (see `LiveTable::update`).
    std::function<void()> tick;
    if (live != nullptr) {
        tick = [live, &trace, &board, start] {
            const double now_s = std::chrono::duration<double>(Clock::now() - start).count();
            const std::vector<Incumbent> found = trace.since(live->rows());
            live->update(now_s, found, board.best_dual(), board.nodes());
        };
    }
    // Each worker runs through the board, which turns an exception into the
    // worker's error and reports a MIP worker's end, whatever it was.  The
    // race waits for the same `deadline` that every HiGHS worker's own limit
    // counts down to, from a later start, so a HiGHS time limit never
    // expires before the race's deadline: one that ends the race through the
    // board counts as the time limit (see `RaceRun::timed_out`).
    RaceRun run = race(
        configs.size(), deadline, std::move(stop),
        [&](std::size_t worker, std::stop_token token) {
            const WorkerConfig& config = configs[worker];
            return board.run_worker(config.kind, [&] {
                if (config.kind == WorkerKind::kLns) {
                    return run_lns_worker(model, config, token, deadline, *shared,
                                          static_cast<int>(worker), heuristic_feastol, check_gap,
                                          lns_params, lns_bounds, &board, heuristics.lns_start);
                }
                if (!is_mip(config)) {
                    if (!heuristics.model) {
                        return error_result(config.kind, sense, heuristics.refused);
                    }
                    return run_heuristic_worker(*heuristics.model, config, token, *shared,
                                                static_cast<int>(worker), check_gap, settings,
                                                heuristics.retained());
                }
                return run_highs_worker(
                    model, config, std::move(token), deadline, shared, static_cast<int>(worker),
                    &board, tolerances[worker] == loosest, &trace, bounds,
                    bound_sharing == BoundSharing::kAll, worker == root_lp_seat, side_race);
            });
        },
        tick);
    // Every seat is past its root by now; the side race ends before the
    // result is read.
    if (side_race != nullptr) {
        side_race->finish();
    }
    RaceResult result = summarize(std::move(run.workers), shared, original, board, run.timed_out);
    report_root_lp_race(side_race, start, result);
    close_trace(result, trace, solution_files);
    if (live != nullptr) {
        // What came since the last tick, and the entry `finish` may add.
        live->incumbents(std::span(result.trace).subspan(live->rows()), board.best_dual(),
                         board.nodes());
    }
    if (bound_pool) {
        result.bound_pool = bound_pool->stats();
    }
    if (const auto at = shared != nullptr ? shared->root_lp_time() : std::nullopt) {
        result.root_lp_s = std::chrono::duration<double>(*at - start).count();
    }
    result.cpu_time_s = process_cpu_seconds() - cpu_started;
    result.run_time_s = std::chrono::duration<double>(Clock::now() - start).count();
    result.setup_time_s = setup_time_s;
    result.start = start;
    // After the result's time: what the files take is not the race's.
    write_solutions(result, solution_files, output, original, names);
    return result;
}

}  // namespace mip_concurrent
