#pragma once

// When the race stops, and what it found: the shared board every worker
// reports to, and the result read off the workers and the pool once they
// are done.  Engine-free, like the race itself.

#include "exchange_pool.h"
#include "original_model.h"
#include "race.h"

#include <atomic>
#include <cstddef>
#include <optional>
#include <stop_token>
#include <string_view>
#include <vector>

namespace mip_concurrent {

// The race's optimality tolerances, as HiGHS's `mip_rel_gap` and
// `mip_abs_gap`, whose defaults these are.  Held race-wide: each HiGHS worker
// runs with them too, and a config may not set its own.
struct GapLimits {
    double relative = 1e-4;
    double absolute = 1e-6;
};

// Why the race stopped.  The first reason recorded wins.
enum class StopReason {
    kNone,
    // A MIP worker proved its incumbent optimal within the gap, or ended
    // infeasible after importing a cutoff from the pool.
    kOptimal,
    // The pool's best objective and the best proven dual bound met the gap.
    kGapLimit,
    // A MIP worker proved the model infeasible or unbounded without having
    // imported anything.
    kInfeasible,
    kUnbounded,
    kUnboundedOrInfeasible,
    // Every MIP worker returned without a proof: its own limits, errors or a
    // stop.  Requested so heuristic workers, which never return on their
    // own, end too.
    kWorkersDone,
};

std::string_view to_string(StopReason reason);

// HiGHS's gap between a primal and a dual bound in minimisation form,
// offset included (`HighsMipSolverData::limitsToGap`): (ub - lb) / |ub|,
// with 0 / 0 = 0 and +inf without a primal bound.
double relative_gap(double primal_key, double dual_key);

// Whether a primal and a dual bound in minimisation form are within `gaps`:
// ub - lb within the absolute tolerance, or the relative gap within the
// relative one.
bool within_gap(double primal_key, double dual_key, const GapLimits& gaps);

// The race's shared state for stopping, with no coordinator thread: whoever
// sees a stop condition records the reason and requests the stop.
//
// Owned by the race driver for the race's duration; every worker holds a
// reference.  Shared state, all atomics:
// - `dual_key_`: the best proven dual bound in minimisation form, stored
//   negated so `lower_to` raises the bound; +inf (a bound of -inf) until one
//   is reported.  Written by
//   every MIP worker from its callbacks, read by anyone.  Release on a
//   successful update, acquire on load; the value guards nothing else, and a
//   stale read only delays a gap stop to the next check.
// - `reason_`: kNone until the first stop, set once by compare-exchange
//   (acq_rel), so concurrent stops cannot overwrite each other; read after
//   the join.
// - `mip_running_`: MIP workers that have not returned, decremented once
//   each (acq_rel), so exactly one worker sees it reach zero.
// The pool is the primal side: its best objective is a verified solution's.
class RaceBoard {
public:
    // `pool` may be null, for a race without exchange: the board then has
    // no primal side and never stops on the gap itself; each worker still
    // stops at the race's gap on its own.  `sense` is the model's.
    // `mip_workers` is the number of MIP (HiGHS) workers, which call
    // `worker_done`; heuristic workers never do.
    RaceBoard(const ExchangePool* pool, OriginalModel::Sense sense, std::stop_source stop,
              GapLimits gaps, std::size_t mip_workers);

    RaceBoard(const RaceBoard&) = delete;
    RaceBoard& operator=(const RaceBoard&) = delete;

    [[nodiscard]] const GapLimits& gaps() const { return gaps_; }

    // A MIP worker's current dual bound, in the model's sense.  Taken only
    // if finite and consistent: not beyond the pool's best objective by more
    // than the gap tolerance.  Thread-safe.
    void report_dual(double dual_bound);

    // Stops the race with kGapLimit when the pool's best objective and the
    // best reported dual bound are within the gaps.  Thread-safe and cheap
    // (two loads, and a compare-exchange only when it stops); MIP workers
    // call it on every callback, heuristic workers after a new best.
    void check_gap();

    // A MIP worker's run has returned with `status`; `imported` says whether
    // it took any solution from the pool.  An optimal status, or infeasible
    // after an import, stops the race as optimal; infeasible or unbounded
    // without an import stops it with that proof; a stop, limit or error is
    // never a proof.  The last MIP worker to return stops the race in any
    // case.  Call exactly once per MIP worker.
    void worker_done(WorkerStatus status, bool imported);

    // Records `reason` if none is yet, and requests the race's stop.
    void stop(StopReason reason);

    [[nodiscard]] StopReason reason() const { return reason_.load(std::memory_order_acquire); }

    // The best dual bound reported, in the model's sense; the opposite
    // infinity of an empty primal bound when none has been.
    [[nodiscard]] double best_dual() const;

private:
    [[nodiscard]] double pool_key() const;

    const ExchangePool* pool_;
    const double sense_;
    std::stop_source stop_;
    const GapLimits gaps_;
    std::atomic<double> dual_key_;
    std::atomic<StopReason> reason_{StopReason::kNone};
    std::atomic<std::size_t> mip_running_;
};

enum class RaceStatus {
    kOptimal,
    kInfeasible,
    kUnbounded,
    kUnboundedOrInfeasible,
    kTimeLimit,
    // Stopped without a proof or the time limit: from outside, or every MIP
    // worker ended on a limit of its own.
    kInterrupted,
    // Every worker ended in an error.
    kError,
};

std::string_view to_string(RaceStatus status);

// What the race found.
struct RaceResult {
    RaceStatus status = RaceStatus::kError;
    StopReason reason = StopReason::kNone;
    // In the model's sense, offset included; the infinity of a missing bound
    // when there is none, as in `WorkerResult`.
    double objective = 0.0;
    double dual_bound = 0.0;
    // HiGHS's relative gap; +inf without a solution.
    double gap = 0.0;
    // The worker whose solution is reported; nullopt without one.
    std::optional<std::size_t> winner;
    // Re-checked against the original model; empty without a solution.
    std::vector<double> solution;
    std::vector<WorkerResult> workers;
};

// The race's result once every worker has returned.
//
// Solution: the better of the pool's best entry and the best worker
// solution, each only if it passes `model`'s check (the pool's on a tie);
// `winner` is its publisher.  Status, in
// order: optimal if a worker proved it, the board stopped on optimality or
// the gap, or a worker ended infeasible after importing while a solution
// exists (the rule SCIP's concurrent mode uses: the worker's tree emptied
// under a cutoff the pool's best solution set); else unbounded if a worker
// proved it without importing, or proved unbounded-or-infeasible while a
// solution exists; else unbounded-or-infeasible or infeasible if a worker
// proved it without importing and no solution exists; else time limit if it was reached; else error
// if every worker failed; else interrupted.  Dual bound: the best of the board's and the workers'
// final ones that are finite and consistent with the objective; a worker
// whose tree emptied under an imported cutoff reports +inf (when
// minimising), which is not.
RaceResult summarize(std::vector<WorkerResult> workers, ExchangePool* pool,
                     const OriginalModel& model, const RaceBoard& board, bool time_limit_reached);

}  // namespace mip_concurrent
