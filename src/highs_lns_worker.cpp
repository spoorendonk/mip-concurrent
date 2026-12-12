#include "highs_lns_worker.h"

#include "bound_pool.h"
#include "exchange_pool.h"
#include "Highs.h"
#include "highs_exchange.h"
#include "highs_run.h"
#include "lns.h"
#include "original_model.h"
#include "race.h"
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
#include <random>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace mip_concurrent {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

// Everything a sub-solve sets before its run, as `configure` does for a race
// worker (see highs_worker.cpp): output off, threads=1 with parallelism off,
// since every concurrent HiGHS must use the same `threads`, and the caller's
// seed.  Presolve on: the fixings make most of the model redundant, and
// presolve removes it before the root LP.
//
// mip-heuristics' chain (FJ, FPR, LocalMIP) is off: its three efforts are 0
// (mip-concurrent #22).  The race runs FJ and LocalMIP as workers of their
// own, and the sub-solve starts with the pool's best as its cutoff, so the
// chain's job, a first feasible solution, is mostly done.  Measured on five
// smoke instances (b1c1s1, CMS750_4, supportcase40, rococoB10-011000,
// nexp-150-20-8-5), mutation neighbourhoods at fixing rates 0.5, 0.7 and 0.85
// around HiGHS's third incumbent, 3 seeds, 1000 nodes and 10 s each: with the
// chain off 24 of 45 improved in 193 s, with it on 22 in 225 s.  Off matched
// on's objective in most neighbourhoods and was up to 5x faster on b1c1s1;
// on was faster only at proving CMS750_4's 0.5 neighbourhoods empty.
//
// `objective_bound` is the cutoff in HiGHS's internal minimisation space,
// offset included, so `sense * cutoff`.  From the patched source
// (HighsMipSolverData.cpp): `init` sets `upper_limit = objective_bound` and
// `runSetup` subtracts the presolved model's offset from it, the offset
// presolve negated with the costs when it turned a maximisation into a
// minimisation (HPresolve.cpp); incumbents are compared there (`runSetup`)
// as `solution_objective_ * sense - offset`.  The
// search then prunes a node whose LP bound reaches `upper_limit`
// (HighsNodeQueue::performBounding), but an incumbent at the cutoff is not
// strictly refused: one is reported through the improving-solution callback
// when `computeNewUpperLimit(objective) < upper_limit` (`saveReportMipSolution`),
// i.e. for an objective below cutoff + feastol, or at most the cutoff when
// the objective is integral.  So `solve_neighbourhood` judges an improvement
// itself, against the cutoff.  HiGHS never sets `kObjectiveBound` for a MIP:
// with no incumbent at all it ends `kInfeasible` (`cleanupSolve`), with only
// one at the cutoff `kOptimal`.
//
// The rest follows SCIP's ALNS sub-SCIP (`setupSubScip`, heur_alns.c,
// scipopt/scip commit a01de2cf), where HiGHS has a counterpart:
// - It stops after `kImprovingSolutions` solutions better than the cutoff
//   (`limits/bestsol` = `nsolslim` 3, lines 93 and 2209).  Not HiGHS's
//   `mip_max_improving_sols`, which would also count the reference found
//   again at the cutoff (see above): `solve_neighbourhood` counts strict
//   improvements itself and interrupts through the MIP interrupt callback.
// - No sub-MIP heuristics (`SCIPsetSubscipsOff` unless `usesubscipheurs`,
//   default FALSE, lines 146 and 2212-2215): RINS, RENS and the root
//   reduced-cost heuristic, HiGHS's three that solve a sub-MIP.
// - Separation off (line 2217): HiGHS can turn it off only below the root.
// - Fast presolve (line 2220): the light-separation seat's reading of it
//   (highs_portfolio.h), sparsify, probing and enumeration off.
// Not taken, for want of a counterpart: estimate node selection, inference
// branching and conflict analysis (lines 2223-2249), whose HiGHS switches do
// not exist; the stall-node limit, a share of the main tree's nodes (lines
// 2020-2024), and there is no main tree.  The cutoff's minimum improvement
// (`minimprove` 0.01, lines 2254-2268) is SCIP's by default (#50,
// `min_improvement_bound`); issue #20 had specified the pool's best itself.  The feasibility
// tolerance is the heuristic workers' (the tightest MIP worker's), so what the sub-solve finds
// every MIP worker can import, and the pool, at the loosest, admits.
constexpr int kImprovingSolutions = 3;
// sparsify (rule 14), probing (15) and enumeration (16) off, as the
// light-separation seat.
constexpr HighsInt kFastPresolveRulesOff = 114688;

std::expected<void, std::string> configure_sub_solve(Highs& highs, double objective_bound,
                                                     const SubSolveLimits& limits, int seed,
                                                     double time_limit,
                                                     double feasibility_tolerance) {
    const auto max_nodes =
        static_cast<HighsInt>(std::clamp<std::int64_t>(limits.nodes, 0, kHighsIInf));
    return set_option(highs, "output_flag", false)
        .and_then([&] { return set_option(highs, "threads", HighsInt{1}); })
        .and_then([&] { return set_option(highs, "parallel", kHighsOffString); })
        .and_then([&] { return set_option(highs, "random_seed", HighsInt{seed}); })
        .and_then([&] { return set_option(highs, "presolve", kHighsOnString); })
        .and_then([&] { return set_option(highs, "mip_max_nodes", max_nodes); })
        .and_then([&] { return set_option(highs, "time_limit", time_limit); })
        .and_then([&] { return set_option(highs, "objective_bound", objective_bound); })
        .and_then([&] { return set_option(highs, "mip_heuristic_fj_effort", 0.0); })
        .and_then([&] { return set_option(highs, "mip_heuristic_fpr_effort", 0.0); })
        .and_then([&] { return set_option(highs, "mip_heuristic_local_mip_effort", 0.0); })
        .and_then([&] { return set_option(highs, "mip_allow_cut_separation_at_nodes", false); })
        .and_then([&] { return set_option(highs, "presolve_rule_off", kFastPresolveRulesOff); })
        .and_then([&] { return set_option(highs, "mip_heuristic_run_rins", false); })
        .and_then([&] { return set_option(highs, "mip_heuristic_run_rens", false); })
        .and_then([&] { return set_option(highs, "mip_heuristic_run_root_reduced_cost", false); })
        .and_then([&] { return cpu_long_lived(highs); })
        .and_then(
            [&] { return set_option(highs, "mip_feasibility_tolerance", feasibility_tolerance); });
}

// How a finished sub-solve ended.  The race's stop comes first: a run it ended
// says nothing the adaptation may read, an improvement included, and the loop
// is ending anyway.  `deadline_limited` says that HiGHS's time limit was what
// was left of the race's deadline rather than the neighbourhood's own.
LnsOutcome classify(HighsModelStatus status, bool improved, bool deadline_limited) {
    switch (status) {
        case HighsModelStatus::kHighsInterrupt:
            return LnsOutcome::kStopped;
        // Only `solve_neighbourhood`'s own interrupt, after
        // `kImprovingSolutions` solutions beat the cutoff: SCIP's solution
        // limit, which lowers the fixing rate as a solved neighbourhood does.
        // Without a publish, other workers beat those solutions meanwhile.
        case HighsModelStatus::kInterrupt:
            return improved ? LnsOutcome::kImproved : LnsOutcome::kNoBetter;
        case HighsModelStatus::kTimeLimit:
            if (deadline_limited) {
                return LnsOutcome::kStopped;
            }
            return improved ? LnsOutcome::kImproved : LnsOutcome::kLimit;
        // The node limit ends HiGHS's search as kSolutionLimit
        // (`HighsMipSolverData::checkLimits`).
        case HighsModelStatus::kSolutionLimit:
        case HighsModelStatus::kIterationLimit:
            return improved ? LnsOutcome::kImproved : LnsOutcome::kLimit;
        // Proved: nothing at or below the cutoff (infeasible), or the best
        // the neighbourhood holds (optimal), which is better or is not.
        case HighsModelStatus::kOptimal:
        case HighsModelStatus::kInfeasible:
        case HighsModelStatus::kObjectiveBound:
            return improved ? LnsOutcome::kImproved : LnsOutcome::kNoBetter;
        case HighsModelStatus::kNotset:
        case HighsModelStatus::kLoadError:
        case HighsModelStatus::kModelError:
        case HighsModelStatus::kPresolveError:
        case HighsModelStatus::kSolveError:
        case HighsModelStatus::kPostsolveError:
        case HighsModelStatus::kModelEmpty:
        case HighsModelStatus::kUnbounded:
        case HighsModelStatus::kUnboundedOrInfeasible:
        case HighsModelStatus::kObjectiveTarget:
        case HighsModelStatus::kMemoryLimit:
        case HighsModelStatus::kUnknown:
            return LnsOutcome::kError;
    }
    return LnsOutcome::kError;
}

// Why a neighbourhood is not run: `kError` for a fixing that is wrong,
// `kNoBetter` for pooled bounds that prove nothing better exists.
struct NotRun {
    LnsOutcome outcome = LnsOutcome::kError;
    std::string detail;
};

// `model` with every column clamped to `pool_lower` and `pool_upper` (empty:
// none) and every fixing applied as lb = ub = value, or why not to run it.
// A fixing is wrong if its column is out of range or its value lies outside
// the model's bounds by more than `tolerance`, which would make every
// solution of the neighbourhood infeasible for the model.  Within the
// tolerance is allowed: the fixings round an integer column's value into
// bounds up to the feasibility tolerance (`mutation_fixings`), so a bound of
// 2 - 1e-9 admits 2.  The same tolerance applies to the pooled bounds: a
// column whose clamped bounds cross by more leaves nothing better than the
// pool's best anywhere, and one whose clamped bounds cross by less keeps
// the model's.  A fixing outside its pooled bounds by more is dropped, its
// column left free within them, as SCIP's ALNS drops a fixing a dual
// reduction made after the reference was found has excluded
// (`tryAdd2variableBuffer`, heur_alns.c lines 1381-1391): the reference is
// the pool's best, which the bounds derived under it as a cutoff routinely
// exclude, so skipping such a neighbourhood would skip most of them.
//
// The pooled bounds keep an optimal solution unless the pool's best is
// optimal (`ExchangeSide`, mip-concurrent #44), not every improving one: the
// clamped neighbourhood can miss an improving solution that is not optimal,
// as SCIP's ALNS, under its main SCIP's dual reductions, can.
std::expected<HighsLp, NotRun> fixed_copy(const HighsLp& model, std::span<const Fixing> fixings,
                                          double tolerance, std::span<const double> pool_lower,
                                          std::span<const double> pool_upper) {
    HighsLp fixed = model;
    for (std::size_t col = 0; col < pool_lower.size(); ++col) {
        const double lower = std::max(model.col_lower_[col], pool_lower[col]);
        const double upper = std::min(model.col_upper_[col], pool_upper[col]);
        if (lower > upper + tolerance) {
            return std::unexpected(NotRun{LnsOutcome::kNoBetter,
                                          std::format("pooled bounds of column {} cross", col)});
        }
        if (lower <= upper) {
            fixed.col_lower_[col] = lower;
            fixed.col_upper_[col] = upper;
        }
    }
    for (const Fixing& fixing : fixings) {
        if (fixing.col < 0 || fixing.col >= model.num_col_) {
            return std::unexpected(NotRun{
                LnsOutcome::kError, std::format("fixing of column {} out of range", fixing.col)});
        }
        const auto col = static_cast<std::size_t>(fixing.col);
        if (fixing.value < model.col_lower_[col] - tolerance ||
            fixing.value > model.col_upper_[col] + tolerance || std::isnan(fixing.value)) {
            return std::unexpected(NotRun{
                LnsOutcome::kError, std::format("fixing of column {} at {} is outside its bounds",
                                                fixing.col, fixing.value)});
        }
        if (fixing.value < fixed.col_lower_[col] - tolerance ||
            fixing.value > fixed.col_upper_[col] + tolerance) {
            continue;
        }
        fixed.col_lower_[col] = fixing.value;
        fixed.col_upper_[col] = fixing.value;
    }
    return fixed;
}

// Passes the neighbourhood's model to `highs`, with `row` added when there
// is one; what HiGHS refused, or nothing.
std::optional<std::string> load(Highs& highs, HighsLp model, const LinearRow* row) {
    if (highs.passModel(std::move(model)) == HighsStatus::kError) {
        return "HiGHS rejected the model";
    }
    if (row == nullptr) {
        return std::nullopt;
    }
    const std::vector<HighsInt> cols(row->cols.begin(), row->cols.end());
    if (cols.size() != row->values.size() ||
        highs.addRow(-kInf, row->upper, static_cast<HighsInt>(cols.size()), cols.data(),
                     row->values.data()) == HighsStatus::kError) {
        return "HiGHS rejected the neighbourhood's row";
    }
    return std::nullopt;
}

}  // namespace

SubSolveResult solve_neighbourhood(const HighsLp& model, std::span<const Fixing> fixings,
                                   double cutoff, const SubSolveLimits& limits, int seed,
                                   double feasibility_tolerance, ExchangePool& pool, int worker,
                                   const std::stop_token& stop,
                                   std::chrono::steady_clock::time_point deadline,
                                   const std::function<void()>& on_new_best,
                                   std::span<const double> pool_lower,
                                   std::span<const double> pool_upper, const LinearRow* row) {
    const double sense = model.sense_ == ObjSense::kMinimize ? 1.0 : -1.0;
    SubSolveResult result{.objective = sense * kInf};
    const double left =
        deadline == std::chrono::steady_clock::time_point::max()
            ? kInf
            : std::chrono::duration<double>(deadline - std::chrono::steady_clock::now()).count();
    if (stop.stop_requested() || left <= 0.0) {
        result.outcome = LnsOutcome::kStopped;
        result.detail = "stopped before the sub-solve";
        return result;
    }

    // The fixings come from pooled solutions, which lie within the bounds up
    // to the pool's tolerance.
    auto fixed =
        fixed_copy(model, fixings, pool.model().feasibility_tolerance, pool_lower, pool_upper);
    if (!fixed) {
        result.outcome = fixed.error().outcome;
        result.detail = std::move(fixed.error().detail);
        return result;
    }
    Highs highs;
    const bool deadline_limited = left <= limits.time_s;
    const double objective_bound = limits.objective_bound.value_or(cutoff);
    if (auto configured = configure_sub_solve(
            highs, std::isfinite(objective_bound) ? sense * objective_bound : kInf, limits, seed,
            std::min(limits.time_s, left), feasibility_tolerance);
        !configured) {
        result.detail = std::move(configured.error());
        return result;
    }
    if (std::optional<std::string> refused = load(highs, std::move(*fixed), row)) {
        result.detail = std::move(*refused);
        return result;
    }

    // Each improving solution, published from inside the run: HiGHS hands it
    // over postsolved, in the original model's columns, with its objective in
    // the model's sense with the offset, as `ExchangeSide::publish` takes it.
    // Those that beat the cutoff by the import margin are counted, and once
    // there are `kImprovingSolutions` the interrupt callback, at HiGHS's next
    // limit check, ends the run as `kInterrupt` (the race's stop ends it as
    // `kHighsInterrupt`).  Only those that also beat the pool's best *now*,
    // which other workers may have lowered below the cutoff, are published:
    // the reference, found again at the cutoff (see above), would otherwise
    // be pooled again at every neighbourhood, crowding out the entries
    // crossover draws from.  The callback runs on this thread (threads=1) and
    // holds `result`, `pool`, `on_new_best` and `strict` by reference, all of
    // which outlive the run.
    int strict = 0;
    // An infinite cutoff, of either sign, is none: every solution beats it.
    const double cutoff_key = std::isfinite(cutoff) ? tightened(sense * cutoff) : kInf;
    highs.setCallback([&result, &pool, worker, &on_new_best, &strict, sense, cutoff_key](
                          int callback_type, const std::string& /*message*/,
                          const HighsCallbackOutput* data_out, HighsCallbackInput* data_in,
                          void* /*user_data*/) {
        if (callback_type == kCallbackMipInterrupt) {
            data_in->user_interrupt = strict >= kImprovingSolutions;
            return;
        }
        if (callback_type != kCallbackMipImprovingSolution) {
            return;
        }
        const double key = sense * data_out->objective_function_value;
        strict += static_cast<int>(key < cutoff_key);
        if (key >= tightened(sense * pool.best_objective())) {
            return;
        }
        const PublishResult published = [&] {
            const ExchangeTimer timer(result.publish_s);
            // The LNS worker's own letter, not its sub-solve's source.
            return pool.publish(worker, data_out->mip_solution, data_out->objective_function_value,
                                'L');
        }();
        result.published += static_cast<std::size_t>(published == PublishResult::kAccepted ||
                                                     published == PublishResult::kNewBest);
        if (published == PublishResult::kNewBest) {
            ++result.new_best;
            if (on_new_best) {
                on_new_best();
            }
        }
    });
    highs.startCallback(kCallbackMipImprovingSolution);
    highs.startCallback(kCallbackMipInterrupt);
    // The live cutoff: the pool's fast lane and version only, so HiGHS's
    // patched poll applies the pool's best as a cutoff, rounded for an
    // integral objective, whenever the version changes, and imports nothing
    // (no `pull`) and shares no bounds.  The sub-solve's model has the race
    // model's columns, objective and offset, the space the fast lane is in.
    // The first poll comes after presolve, which reads `objective_bound`.
    if (limits.live_cutoff) {
        HighsExternalExchange hook;
        hook.cutoff = &pool.best_key_atomic();
        hook.version = &pool.version_atomic();
        highs.setExternalExchange(std::move(hook));
    }
    const MipStopBridge stop_bridge(highs, stop);

    const HighsStatus run_status = highs.run();
    const HighsModelStatus model_status = highs.getModelStatus();
    const HighsInfo& info = highs.getInfo();
    const HighsSolution& solution = highs.getSolution();
    if (solution.value_valid) {
        result.objective = info.objective_function_value;
        result.solution = solution.col_value;
    }
    result.run_time_s = highs.getRunTime();
    result.nodes = info.mip_node_count;
    result.outcome = run_status == HighsStatus::kError
                         ? LnsOutcome::kError
                         : classify(model_status, result.published > 0, deadline_limited);
    result.detail = highs.modelStatusToString(model_status);
    const HighsExternalExchange& hook = highs.getExternalExchange();
    result.polls = static_cast<std::size_t>(hook.polls);
    result.cutoffs = static_cast<std::size_t>(hook.cutoffs);
    result.cutoff_s = hook.cutoff_time;
    return result;
}

namespace {

// How long the worker sleeps between looks at a pool that is still empty, and
// after a sub-solve that failed, so a persistent failure does not spin on the
// pool's lock.
constexpr auto kEmptyPoolWait = std::chrono::milliseconds(10);

// The relative improvement of the pool's best from `before` to `after`, both
// in the model's sense: what `LnsController::record` reads as the gain.  A
// first solution counts as 1, as SCIP counts a first incumbent as closing the
// whole gap.
double relative_gain(double sense, double before, double after) {
    if (!std::isfinite(before)) {
        return 1.0;
    }
    return std::max(0.0, sense * (before - after)) / std::max(1.0, std::abs(before));
}

// The bound pool's bounds as this worker last pulled them, starting from the
// model's; empty without a bound pool.  The pool only tightens, so each
// change replaces a column's pair.  Owned by the LNS worker's thread.
class PooledBounds {
public:
    PooledBounds(const HighsLp& model, BoundPool* pool) : pool_(pool) {
        if (pool_ != nullptr) {
            lower_ = model.col_lower_;
            upper_ = model.col_upper_;
            changes_.reserve(pool_->num_cols());
        }
    }

    // Takes in what the pool tightened since the last pull, counted and
    // timed in `counts`; nothing without a pool.
    void pull(ExchangeCounts& counts) {
        if (pool_ == nullptr) {
            return;
        }
        const ExchangeTimer timer(counts.bound_import_s);
        changes_.clear();
        pool_->pull(cursor_, changes_);
        for (const BoundChange& change : changes_) {
            const auto col = static_cast<std::size_t>(change.col);
            if (col < lower_.size()) {
                lower_[col] = change.lower;
                upper_[col] = change.upper;
            }
        }
        counts.bounds_imported += changes_.size();
    }

    [[nodiscard]] std::span<const double> lower() const { return lower_; }
    [[nodiscard]] std::span<const double> upper() const { return upper_; }

private:
    BoundPool* pool_;
    std::vector<double> lower_;
    std::vector<double> upper_;
    BoundCursor cursor_;
    std::vector<BoundChange> changes_;
};

// The sub-solve's objective bound for the pool's best `cutoff`: with a
// minimum improvement, `min_improvement_bound` against the race's best dual
// bound (none without a board); without one, none, so the cutoff.
std::optional<double> objective_bound(const LnsParams& params, double sense, double cutoff,
                                      const RaceBoard* board) {
    if (params.min_improve <= 0.0) {
        return std::nullopt;
    }
    const double dual = board != nullptr ? board->best_dual() : -sense * kInf;
    return min_improvement_bound(sense, cutoff, dual, params.min_improve);
}

// What an LNS worker builds neighbourhoods from besides the pool's
// solutions: whether the extended operators run and, for local branching,
// whether the model has enough binaries (`local_branching_row`), fixed for
// the run.  `row` is local branching's row for the current reference.
struct Extended {
    bool on = false;
    bool local_branching = false;
    LinearRow row;
};

// Fills `fixings` for the operator the controller chooses (crossover only
// while the pool holds a pair from two workers, RINS once the root LP
// solution is published, local branching with enough binaries) and returns
// it, with `extended.row` set for local branching.  Its reads of the pool are
// timed in `counts`; `a` and `b` hold the solutions the fixings came from.
// The pool must hold a solution.
LnsOperator next_neighbourhood(ExchangePool& pool, LnsController& controller,
                               const LnsParams& params, SharedSolution& a, SharedSolution& b,
                               std::vector<Fixing>& fixings, Extended& extended,
                               ExchangeCounts& counts) {
    std::mt19937_64& rng = controller.rng();
    const std::vector<double>* lp = nullptr;
    const bool paired = [&] {
        const ExchangeTimer timer(counts.pool_read_s);
        lp = extended.on ? pool.root_lp() : nullptr;
        return pool.crossover_pair(rng, a, b);
    }();
    LnsAvailable available{};
    available[static_cast<std::size_t>(LnsOperator::kCrossover)] = paired;
    available[static_cast<std::size_t>(LnsOperator::kRins)] = lp != nullptr;
    available[static_cast<std::size_t>(LnsOperator::kLocalBranching)] = extended.local_branching;
    const LnsOperator op = controller.choose(available);
    if (op == LnsOperator::kCrossover) {
        crossover_fixings(pool.model(), *a, *b, controller.fixing_rate(), rng, fixings,
                          params.fix_tolerance, params.unfix_tolerance);
        return op;
    }
    {
        const ExchangeTimer timer(counts.pool_read_s);
        a = pool.best_solution();  // non-null: the pool holds a solution
    }
    switch (op) {
        case LnsOperator::kRins:
            rins_fixings(pool.model(), *a, *lp, controller.fixing_rate(), rng, fixings,
                         params.fix_tolerance, params.unfix_tolerance);
            break;
        case LnsOperator::kLocalBranching:
            local_branching_fixings(pool.model(), *a, controller.fixing_rate(), rng, fixings,
                                    params.fix_tolerance, params.unfix_tolerance);
            local_branching_row(pool.model(), *a, extended.row);
            break;
        default:
            mutation_fixings(pool.model(), *a, controller.fixing_rate(), rng, fixings);
            break;
    }
    return op;
}

// While the pool is empty: fills `fixings` with a mutation around the point
// `start` gives, read into `point` and timed in `counts`, and returns the
// operator, or nothing when `start` is empty or gives no point.  The
// controller chooses as it does without a crossover pair, so its bandit sees
// these neighbourhoods as any other; the paper does not say whether they
// count towards its adaptation.
std::optional<LnsOperator> empty_pool_neighbourhood(
    const ExchangePool& pool, LnsController& controller,
    const std::function<bool(std::vector<double>&)>& start, std::vector<double>& point,
    std::vector<Fixing>& fixings, ExchangeCounts& counts) {
    const bool started = [&] {
        const ExchangeTimer timer(counts.pool_read_s);
        return start && start(point);
    }();
    if (!started) {
        return std::nullopt;
    }
    const LnsOperator op = controller.choose(LnsAvailable{});
    mutation_fixings(pool.model(), point, controller.fixing_rate(), controller.rng(), fixings);
    return op;
}

}  // namespace

WorkerResult run_lns_worker(const HighsLp& model, const WorkerConfig& config,
                            const std::stop_token& stop,
                            std::chrono::steady_clock::time_point deadline, ExchangePool& pool,
                            int worker, double feasibility_tolerance,
                            const std::function<void()>& on_new_best, const LnsParams& params,
                            BoundPool* bounds, const RaceBoard* board,
                            const std::function<bool(std::vector<double>&)>& empty_pool_start) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start = Clock::now();
    const double sense = model.sense_ == ObjSense::kMinimize ? 1.0 : -1.0;
    WorkerResult result{.kind = config.kind,
                        .status = WorkerStatus::kStopped,
                        .detail = "lns",
                        .primal_bound = sense * kInf,
                        .dual_bound = -sense * kInf};

    // One line per neighbourhood, so the adaptation can be followed over the
    // run (#21): its parameters before the sub-solve, then what it did.
    std::ofstream log;
    if (!config.log_file.empty()) {
        log.open(config.log_file, std::ios::trunc);
        if (!log) {
            result.status = WorkerStatus::kError;
            result.detail = std::format("cannot write log file '{}'", config.log_file);
            return result;
        }
        log << std::format("# time_limit_s {}\n", params.time_limit_s);
        log << "# time_s operator p_mutation fixing_rate node_limit fixings outcome objective "
               "nodes run_s\n";
    }

    Extended extended{.on = params.extended_operators};
    // Whether the model has enough binaries, read once: the reference only
    // sets the row's coefficients.
    extended.local_branching =
        extended.on &&
        local_branching_row(pool.model(),
                            std::vector<double>(static_cast<std::size_t>(pool.model().num_col)),
                            extended.row);
    LnsController controller(params, static_cast<std::uint64_t>(config.seed),
                             extended.local_branching);
    std::mt19937_64& rng = controller.rng();
    SharedSolution a;
    SharedSolution b;
    std::vector<Fixing> fixings;
    PooledBounds pooled(model, bounds);
    std::vector<double> start_point;
    while (!stop.stop_requested() && Clock::now() < deadline) {
        // Read once, so a first solution arriving meanwhile cannot pair an
        // empty-pool neighbourhood with its cutoff: infinite iff the pool is
        // empty.
        double cutoff = pool.best_objective();
        LnsOperator op = LnsOperator::kMutation;
        if (!std::isfinite(cutoff)) {
            const std::optional<LnsOperator> started = empty_pool_neighbourhood(
                pool, controller, empty_pool_start, start_point, fixings, result.exchange);
            if (!started) {
                std::this_thread::sleep_for(kEmptyPoolWait);
                continue;
            }
            op = *started;
        } else {
            op = next_neighbourhood(pool, controller, params, a, b, fixings, extended,
                                    result.exchange);
            // Again, after the reference: the pool only improves, so the
            // cutoff is never worse than the solution the fixings came from.
            cutoff = pool.best_objective();
        }
        const double rate = controller.fixing_rate();
        const double p_mutation = controller.probability(LnsOperator::kMutation);
        pooled.pull(result.exchange);
        const SubSolveLimits limits{
            .nodes = controller.node_limit(),
            .time_s = controller.time_limit_s(),
            .objective_bound = objective_bound(params, sense, cutoff, board),
            .live_cutoff = params.live_cutoff};
        // A fresh HiGHS seed per neighbourhood, in [0, 2^31).
        const int seed = static_cast<int>(rng() >> 33);
        SubSolveResult sub =
            solve_neighbourhood(model, fixings, cutoff, limits, seed, feasibility_tolerance, pool,
                                worker, stop, deadline, on_new_best, pooled.lower(), pooled.upper(),
                                op == LnsOperator::kLocalBranching ? &extended.row : nullptr);
        const double gain = sub.outcome == LnsOutcome::kImproved
                                ? relative_gain(sense, cutoff, sub.objective)
                                : 0.0;
        controller.record(op, sub.outcome, gain, sub.nodes);
        result.exchange.published += sub.published;
        result.exchange.new_best += sub.new_best;
        result.exchange.publish_s += sub.publish_s;
        result.exchange.polls += sub.polls;
        result.exchange.cutoffs += sub.cutoffs;
        result.exchange.cutoff_s += sub.cutoff_s;
        if (!sub.solution.empty() && sense * sub.objective < sense * result.primal_bound) {
            result.primal_bound = sub.objective;
            result.solution = std::move(sub.solution);
        }
        if (log) {
            log << std::format("{:.3f} {} {:.4f} {:.4f} {} {} {} {:.17g} {} {:.3f}\n",
                               std::chrono::duration<double>(Clock::now() - start).count(),
                               to_string(op), p_mutation, rate, limits.nodes, fixings.size(),
                               to_string(sub.outcome), sub.objective, sub.nodes, sub.run_time_s);
        }
        if (sub.outcome == LnsOutcome::kError) {
            result.detail = std::format("lns, last sub-solve failed: {}", sub.detail);
            std::this_thread::sleep_for(kEmptyPoolWait);
        }
    }
    result.lns = {controller.counts(LnsOperator::kMutation),
                  controller.counts(LnsOperator::kCrossover), controller.counts(LnsOperator::kRins),
                  controller.counts(LnsOperator::kLocalBranching)};
    result.run_time_s = std::chrono::duration<double>(Clock::now() - start).count();
    return result;
}

}  // namespace mip_concurrent
