#pragma once

// The LNS worker (Race, Exchange, Improve, section 2.3): repeatedly fixes part
// of a pooled solution and solves the rest as a sub-MIP with a separate HiGHS
// instance, the pool's best objective as its cutoff.  Worker adapter: it
// includes HiGHS.

#include "lns.h"
#include "race.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

class HighsLp;

namespace mip_concurrent {

class BoundPool;
class ExchangePool;
class RaceBoard;

// One sub-solve's limits.  `objective_bound`, in the model's sense with its
// offset, is what HiGHS searches below (its `objective_bound`); none: the
// cutoff.  With `live_cutoff` the sub-solve also follows the pool's best
// while it runs (mip-concurrent #50).
struct SubSolveLimits {
    std::int64_t nodes = 0;
    double time_s = 0.0;
    std::optional<double> objective_bound;
    bool live_cutoff = false;
};

// What one sub-solve did.
struct SubSolveResult {
    LnsOutcome outcome = LnsOutcome::kError;
    // The best objective the sub-solve found, in the model's sense with its
    // offset; +inf when minimising and -inf when maximising for none.
    double objective = 0.0;
    // The best solution the sub-solve found, over the original model's
    // columns; empty for none.  It need not beat the cutoff.
    std::vector<double> solution;
    double run_time_s = 0.0;
    std::int64_t nodes = 0;
    // Publishes the pool admitted, and of those the ones it reported as a new
    // best.  `published` is nonzero exactly when the outcome may be kImproved.
    std::size_t published = 0;
    std::size_t new_best = 0;
    // Seconds publishing, as `ExchangeCounts::publish_s`.
    double publish_s = 0.0;
    // The live cutoff's polls, the cutoffs it applied and the seconds spent
    // applying them, as `ExchangeCounts` counts a race worker's; zero
    // without a live cutoff.
    std::size_t polls = 0;
    std::size_t cutoffs = 0;
    double cutoff_s = 0.0;
    // The engine's status text, or what went wrong.
    std::string detail;
};

// Solves `model` with `fixings` applied, with a fresh single-threaded HiGHS on
// the calling thread, until it finishes, hits `limits`, `stop` is requested or
// `deadline` passes.  `cutoff` is the pool's best objective (model sense,
// offset included), infinite for none; HiGHS's objective bound is
// `limits.objective_bound`, or `cutoff` without one.  With
// `limits.live_cutoff` HiGHS also takes the pool's best as its cutoff
// whenever the pool's version changes, as a race worker does, but imports
// nothing.
// Each improving solution HiGHS reports that beats the pool's best by
// `kImportMargin` is published to `pool` as `worker` from inside the run, not
// when it returns; a publish the pool reports as a new best calls
// `on_new_best`, on this thread.  A fixing must name a column of
// `model` and lie within its bounds, up to the pool's feasibility tolerance;
// one that does not ends the call as `kError` without a run.  With
// `pool_lower` and `pool_upper` (the bound pool's bounds, one per column of
// `model`; empty for none), every column's bounds are first clamped to them,
// and a fixing outside them by more than that tolerance is dropped, as SCIP's
// ALNS drops one a later dual reduction excluded.  A column whose clamped
// bounds cross by more ends the call as `kNoBetter` without a run: pooled
// bounds keep an optimal solution unless the pool's best is optimal (see
// `ExchangeSide`), so the pool's best is as good as any.  HiGHS runs at
// `feasibility_tolerance` (`mip_feasibility_tolerance`): the race's heuristic
// tolerance, the tightest of its MIP workers' (`heuristic_tolerance`), so
// every MIP worker can import what the sub-solve publishes.  The run stops
// after three solutions that beat `cutoff`, as SCIP's ALNS sub-solve does.  `limits.nodes` is
// HiGHS's `mip_max_nodes`, clamped to its range; an infinite `limits.time_s` is no limit of its
// own.  With a `row` (local branching's, #54), it is added to the
// sub-problem; a row HiGHS refuses ends the call as `kError`.
//
// The outcome: `kStopped` when `stop` or `deadline` ended the run, whatever it
// found; otherwise `kImproved` when the pool admitted one of its publishes,
// each of which beat the pool's best by `kImportMargin` (as SCIP counts a
// neighbourhood's new incumbents; one that only beat a cutoff another worker
// has since beaten is no improvement); otherwise `kNoBetter` when HiGHS
// finished (optimal, or infeasible under the cutoff) or stopped at the
// solution limit, `kLimit` at the node or the neighbourhood's own time limit,
// and `kError` for anything else.  The terminator does not reach HiGHS's
// presolve, so a stop requested during it takes effect once presolve returns,
// within the neighbourhood's time limit at most.
SubSolveResult solve_neighbourhood(
    const HighsLp& model, std::span<const Fixing> fixings, double cutoff,
    const SubSolveLimits& limits, int seed, double feasibility_tolerance, ExchangePool& pool,
    int worker, const std::stop_token& stop, std::chrono::steady_clock::time_point deadline,
    const std::function<void()>& on_new_best = {}, std::span<const double> pool_lower = {},
    std::span<const double> pool_upper = {}, const LinearRow* row = nullptr);

// Runs the LNS worker on the calling thread until `stop` is requested or
// `deadline` passes, and returns what it found: status `kStopped`, its best
// published solution, and no dual bound, since a neighbourhood's proof is no
// proof for the model.  Its sub-solves run at `feasibility_tolerance` (see
// `solve_neighbourhood`).  `params` are its adaptation's tunables (see
// `LnsParams`); the race runs it at their defaults but for those
// `HeuristicSettings` sets: the time limit, the minimum improvement and the
// live cutoff.
//
// Each neighbourhood: the operator from the controller's bandit (crossover
// only while the pool holds solutions from two workers; with
// `params.extended_operators` also RINS once the pool holds the root LP
// solution, and local branching on a model with more than 3 binaries), its
// fixings around the pool's best or a crossover pair, then `solve_neighbourhood` with the
// pool's best as cutoff, whose outcome the controller adapts to.
// `params.min_improve` and `params.live_cutoff` set its sub-solve's
// objective bound (`min_improvement_bound`, against `board`'s best dual
// bound; none without a board) and live cutoff.  With `bounds`, it pulls the
// bound pool before each neighbourhood and clamps the sub-solve to what it
// holds (`solve_neighbourhood`).  While the pool is empty, each
// neighbourhood is a mutation around the point `empty_pool_start` gives, in
// the original model's columns, with no cutoff: the paper's LNS starts from
// the local search's latest retained point of smallest constraint violation
// (section 2.3, `least_violated_start`).  It waits while the pool is empty
// and `empty_pool_start` is empty or gives no point.  With `config.log_file` it
// writes there first its per-neighbourhood time limit (`# time_limit_s <s>`), then one line per
// neighbourhood: the parameters it ran with and what it did.
WorkerResult run_lns_worker(const HighsLp& model, const WorkerConfig& config,
                            const std::stop_token& stop,
                            std::chrono::steady_clock::time_point deadline, ExchangePool& pool,
                            int worker, double feasibility_tolerance,
                            const std::function<void()>& on_new_best = {},
                            const LnsParams& params = {}, BoundPool* bounds = nullptr,
                            const RaceBoard* board = nullptr,
                            const std::function<bool(std::vector<double>&)>& empty_pool_start = {});

}  // namespace mip_concurrent
