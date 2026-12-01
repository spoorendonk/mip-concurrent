#pragma once

// When the race stops, and what it found: the shared board every worker
// reports to, and the result read off the workers and the pool once they
// are done.  Engine-free, like the race itself.

#include "bound_pool.h"
#include "incumbent_trace.h"
#include "original_model.h"
#include "race.h"

#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <exception>
#include <optional>
#include <stop_token>
#include <string_view>
#include <utility>
#include <vector>

namespace mip_concurrent {

class ExchangePool;

// Why the race stopped.  The first reason recorded wins.
enum class StopReason {
    kNone,
    // A MIP worker proved its incumbent optimal within the gap, or ended
    // infeasible after importing a cutoff from the pool.
    kOptimal,
    // The pool's best objective and the best proven dual bound met the gap.
    kGapLimit,
    // A MIP worker proved the model infeasible or unbounded without having
    // imported anything or applied the pool's cutoff.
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
// offset included (`HighsMipSolverData::limitsToGap`): each bound within
// 1e-9 of zero taken as zero, the dual capped at the primal, then
// (ub - lb) / |ub|, with 0 / 0 = 0 and +inf without a primal bound.  HiGHS's
// zero threshold is `HighsMipSolverData::epsilon`, which it sets from
// `small_matrix_value` (default 1e-9); a config may not change that, so
// the default is the value.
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
//   is reported.  Written by every MIP worker from its callbacks, read by
//   anyone.  Release on a successful update, acquire on load; the value
//   guards nothing else, and a stale read only delays a gap stop to the next
//   check.  Raise-only, so a bound taken too high (consistent when it
//   arrived, but past a solution found later by more than the gaps' slack
//   and `kImportMargin`) stays: `check_gap` then refuses to stop on it, the
//   race loses gap stops, and `summarize` drops it.  A bound contradicted by
//   less, or by nothing, counts, so the result rests on the workers' bounds
//   being valid.  A solution feasible only at the tolerance can contradict a
//   valid one.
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
    // from a worker at the race's (loosest) feasibility tolerance, whose
    // bound holds at the race's tolerance, and only if finite and
    // consistent: not beyond the pool's best objective by more than the gap
    // tolerance and `kImportMargin`.  Thread-safe.
    void report_dual(double dual_bound, bool at_race_tolerance = true);

    // Stops the race with kGapLimit when the pool's best objective and the
    // best reported dual bound are within the gaps.  Thread-safe and cheap
    // (two loads, and a compare-exchange only when it stops); MIP workers
    // call it on every callback, heuristic workers after a new best.
    void check_gap();

    // A MIP worker's run has returned with `status`; `imported` says whether
    // it took any solution or bound from the pool or searched under the
    // pool's best objective as a cutoff, `at_race_tolerance` whether it
    // ran at the race's (loosest) feasibility tolerance, and
    // `incumbent_refused` whether the pool refused one of its incumbents.
    // - Optimal, or infeasible after an import while the pool holds a
    //   solution, stops the race as optimal, from a worker at the race's
    //   tolerance whose incumbents the pool all took: a tighter one proves a
    //   bound a looser solution can beat, and one whose incumbent was refused
    //   proved optimal a solution the race does not hold, under that
    //   incumbent as its cutoff.  Infeasible while the pool is empty is a
    //   proof of infeasibility, imports or not, from a worker at the race's
    //   tolerance whose incumbents the pool all took: with no incumbent
    //   anywhere, the shared bounds keep an optimal solution (see
    //   `ExchangeSide`), which a feasible model has unless it is unbounded
    //   (HiGHS's presolve, which every seat runs, reports an unbounded ray
    //   as unbounded-or-infeasible first).
    // - Unbounded without an import stops it with that proof.
    // - Infeasible, or unbounded-or-infeasible, without an import stops it
    //   with that proof only from a worker at the race's tolerance, since a
    //   tighter one can find infeasible what is feasible at the race's; and
    //   infeasible never while the pool holds a solution.
    // - A stop, a limit or an error is never a proof.
    // The last MIP worker to return stops the race in any case.  Call exactly
    // once per MIP worker.
    void worker_done(WorkerStatus status, bool imported, bool at_race_tolerance = true,
                     bool incumbent_refused = false);

    // Runs one worker of `kind` on the calling thread, its own: `run()`, or,
    // when a `std::exception` escapes it, an `error_result` with the
    // exception's message, so one worker's failure (a `bad_alloc`, say)
    // leaves the race's other workers, its pool and its proofs standing.  A
    // MIP worker's result then goes to `worker_done`, its imports, tolerance
    // and refusals read off the result, so the board's count of running MIP
    // workers reaches zero whatever happened.  Thread-safe, as `worker_done`.
    // A template, so nothing that could throw (a `std::function` built
    // around `run`) stands outside the `try`.
    template <std::invocable F>
    WorkerResult run_worker(WorkerKind kind, F&& run) {
        WorkerResult result;
        try {
            result = std::forward<F>(run)();
        } catch (const std::exception& error) {
            result = failed(kind, error);
        }
        if (kind == WorkerKind::kMip) {
            report_done(result);
        }
        return result;
    }

    // Records `reason` if none is yet, and requests the race's stop.
    void stop(StopReason reason);

    [[nodiscard]] StopReason reason() const { return reason_.load(std::memory_order_acquire); }

    // The best dual bound reported, in the model's sense; the opposite
    // infinity of an empty primal bound when none has been.
    [[nodiscard]] double best_dual() const;

private:
    [[nodiscard]] double pool_key() const;

    // `run_worker`'s error result for `error`; makes it even when memory
    // has run out.
    [[nodiscard]] WorkerResult failed(WorkerKind kind, const std::exception& error) const;

    // `worker_done` for a MIP worker's `result`, its imports, tolerance and
    // refusals read off it.
    void report_done(const WorkerResult& result);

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
    // Stopped without a proof or the time limit: from outside, every MIP
    // worker ended on a limit of its own, or a proof that does not stand for
    // the solution reported: one it contradicts, or one whose own solution
    // failed the check.
    kInterrupted,
    // Every MIP worker ended in an error.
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
    // Every improvement of the race's best objective, in order (see
    // `IncumbentTrace`).  Its last entry is `objective`, with one exception:
    // without exchange the entries are the HiGHS workers' incumbents as HiGHS
    // reports them, unchecked, and one that then fails the re-check leaves
    // the trace better than the solution reported.  Empty without a
    // solution.  Filled by the race driver, not by `summarize`.
    std::vector<Incumbent> trace;
    // Wall-clock seconds from the race's start, which the trace's times and
    // the time limit count from, to its result.
    double run_time_s = 0.0;
    // The process's CPU seconds over `run_time_s`: every thread's, a
    // multi-threaded seat's engine threads (#118) and the side root LP
    // race's included, which `WorkerResult::cpu_time_s` (its worker's own
    // thread) does not count.  Filled by the race driver.
    double cpu_time_s = 0.0;
    // Of `run_time_s`, the race's setup: wall-clock seconds from the race's
    // start to the launch of its first worker thread, building what the
    // workers share (the original model, the exchange and bound pools, the
    // board, the heuristic workers' model) and reading the configs'
    // tolerances.  Not each worker's own setup on its thread (a HiGHS
    // worker's model copy and presolve), which runs concurrently, inside its
    // run.  Filled by the race driver.
    double setup_time_s = 0.0;
    // The race's start, the origin of `run_time_s`, `setup_time_s` and the
    // trace's times; a worker's `search_started` read against it is its
    // time to search, the setup and its own presolve together.  Filled by
    // the race driver.
    std::chrono::steady_clock::time_point start;
    // The bound pool's counters once the race is over; nullopt without bound
    // sharing.  Filled by the race driver.
    std::optional<BoundPool::Stats> bound_pool;
    // Seconds from the race's start to the root LP solution's publish
    // (`ExchangePool::publish_root_lp`); nullopt when none was published.
    // Filled by the race driver.
    std::optional<double> root_lp_s;
    // The side race of the root LP (#97): whether it ran; the side solve
    // whose basis won ("ipx" or "pdlp"), empty for none; and the seconds from
    // the race's start to its publish.  Filled by the race driver.
    bool root_lp_race = false;
    std::string root_lp_race_winner;
    std::optional<double> root_lp_race_s;
};

// The race's result once every worker has returned and reported to
// `board`.
//
// Solution: the better of the pool's best entry and the best worker
// solution, each only if it passes `model`'s check (the pool's on a tie);
// `winner` is its publisher.  A worker's solution is ranked and reported by
// its own primal bound only if that agrees with the objective the check
// computes, as the pool requires of a publish
// (`OriginalModel::kObjectiveAgreement`); one that does not is passed over.
//
// Dual bound: the best of the board's and the MIP workers' final ones that
// are finite and consistent with the objective, capped at it, taking only
// workers at the race's tolerance, as the board does; a worker whose
// tree emptied under an imported cutoff reports +inf (when minimising),
// which is not.  When the board stopped on a proof of optimality it is
// raised to the proved objective, as SCIP sets the dual bound to the primal:
// the proving worker's own when it ended optimal (one the board counts, so
// none whose incumbent the pool refused), the objective reported when it
// ended infeasible under an imported cutoff.  Consistent: the objective beats
// the bound by no more than the larger of the gaps' slack and `kImportMargin`,
// below which the race calls two objectives the same.  A gap stop gets no
// exception: a bound beaten by more is dropped, and the race not called
// optimal on it.
//
// Status, read off the board's stop reason, which holds the race's proofs:
// - optimal on kOptimal or kGapLimit when there is a solution within the
//   gap of the dual bound; a proved optimum whose solution failed the check,
//   leaving a worse one to report, is not claimed optimal;
// - unbounded on kUnbounded, or on kUnboundedOrInfeasible with a solution;
// - unbounded-or-infeasible or infeasible on that reason without one;
// - else time limit if it was reached, error if every MIP worker failed, and
//   interrupted otherwise.
RaceResult summarize(std::vector<WorkerResult> workers, ExchangePool* pool,
                     const OriginalModel& model, const RaceBoard& board, bool time_limit_reached);

}  // namespace mip_concurrent
