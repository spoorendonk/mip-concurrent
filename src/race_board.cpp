#include "race_board.h"

#include "exchange_pool.h"
#include "original_model.h"
#include "race.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <exception>
#include <limits>
#include <new>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mip_concurrent {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

// `HighsMipSolverData::epsilon`, HiGHS's `small_matrix_value` default, which
// configs may not change: `limitsToGap` takes a bound within it of zero as
// zero.
constexpr double kZeroTolerance = 1e-9;

// The gap tolerance, which a dual bound in minimisation form and the primal
// one are compared under anyway, as a distance: what `consistent` lets the
// first sit above the second, unless the margin is larger.
double consistency_slack(double primal_key, const GapLimits& gaps) {
    return std::max(gaps.absolute, gaps.relative * std::max(1.0, std::abs(primal_key)));
}

// Whether `dual_key` can stand beside `primal_key`: contradicted only by an
// objective that beats it by more than the gaps' slack and by more than the
// margin under which the pool and the imports take two objectives for the
// same one (`tightened`).  A solution feasible only at the tolerance can lie
// past a valid bound by more than a small absolute gap (#128); one past it by
// more than the margin as well is not told apart from a wrong bound, so the
// bound is dropped.
bool consistent(double dual_key, double primal_key, const GapLimits& gaps) {
    return std::isfinite(dual_key) &&
           (!std::isfinite(primal_key) || tightened(dual_key) <= primal_key ||
            dual_key <= primal_key + consistency_slack(primal_key, gaps));
}

// Whether a MIP worker searched under what the pools knew: an imported
// solution, the pool's best as a cutoff, or an imported bound (which may
// rest on an incumbent its exporter published) all bound its search, so its
// proof is one relative to the pool's best (see `RaceBoard::worker_done`).
bool searched_under_pool(const ExchangeCounts& counts) {
    return counts.imported > 0 || counts.cutoffs > 0 || counts.bounds_imported > 0;
}

}  // namespace

std::string_view to_string(StopReason reason) {
    switch (reason) {
        case StopReason::kNone:
            return "none";
        case StopReason::kOptimal:
            return "a worker proved optimality";
        case StopReason::kGapLimit:
            return "gap limit reached";
        case StopReason::kInfeasible:
            return "a worker proved infeasibility";
        case StopReason::kUnbounded:
            return "a worker proved unboundedness";
        case StopReason::kUnboundedOrInfeasible:
            return "a worker proved unboundedness or infeasibility";
        case StopReason::kWorkersDone:
            return "every MIP worker returned";
    }
    return "none";
}

std::string_view to_string(RaceStatus status) {
    switch (status) {
        case RaceStatus::kOptimal:
            return "optimal";
        case RaceStatus::kInfeasible:
            return "infeasible";
        case RaceStatus::kUnbounded:
            return "unbounded";
        case RaceStatus::kUnboundedOrInfeasible:
            return "unbounded or infeasible";
        case RaceStatus::kTimeLimit:
            return "time limit";
        case RaceStatus::kInterrupted:
            return "interrupted";
        case RaceStatus::kError:
            return "error";
    }
    return "error";
}

double relative_gap(double primal_key, double dual_key) {
    if (!std::isfinite(primal_key)) {
        return kInf;
    }
    const auto zeroed = [](double bound) {
        return std::abs(bound) <= kZeroTolerance ? 0.0 : bound;
    };
    const double ub = zeroed(primal_key);
    const double lb = std::min(ub, zeroed(dual_key));
    if (ub == 0.0) {
        return lb == 0.0 ? 0.0 : kInf;
    }
    return (ub - lb) / std::abs(ub);
}

bool within_gap(double primal_key, double dual_key, const GapLimits& gaps) {
    if (!std::isfinite(primal_key) || !std::isfinite(dual_key)) {
        return false;
    }
    return primal_key - dual_key <= gaps.absolute ||
           relative_gap(primal_key, dual_key) <= gaps.relative;
}

RaceBoard::RaceBoard(const ExchangePool* pool, OriginalModel::Sense sense, std::stop_source stop,
                     GapLimits gaps, std::size_t mip_workers)
    : pool_(pool),
      sense_(static_cast<double>(sense)),
      stop_(std::move(stop)),
      gaps_(gaps),
      dual_key_(kInf),
      mip_running_(mip_workers) {}

double RaceBoard::pool_key() const {
    return pool_ != nullptr ? sense_ * pool_->best_objective() : kInf;
}

void RaceBoard::report_dual(double dual_bound, bool at_race_tolerance) {
    const double key = sense_ * dual_bound;
    if (!at_race_tolerance || !consistent(key, pool_key(), gaps_)) {
        return;
    }
    // Stored negated, so lowering the stored value raises the bound.
    lower_to(dual_key_, -key);
}

double RaceBoard::best_dual() const {
    return sense_ * -dual_key_.load(std::memory_order_acquire);
}

void RaceBoard::check_gap() {
    // A dual bound taken before the pool had a solution was checked against
    // nothing; one the pool's best contradicts (`consistent`) is not a proof
    // of anything, so it stops nothing either.
    const double dual_key = -dual_key_.load(std::memory_order_acquire);
    const double primal_key = pool_key();
    if (consistent(dual_key, primal_key, gaps_) && within_gap(primal_key, dual_key, gaps_)) {
        stop(StopReason::kGapLimit);
    }
}

void RaceBoard::worker_done(WorkerStatus status, bool imported, bool at_race_tolerance,
                            bool incumbent_refused) {
    switch (status) {
        case WorkerStatus::kOptimal:
            if (at_race_tolerance && !incumbent_refused) {
                stop(StopReason::kOptimal);
            }
            break;
        case WorkerStatus::kInfeasible:
            // A tighter tolerance can empty a tree the race's would not, so
            // neither reading is a proof from such a worker.  Infeasible
            // cannot stand beside a solution in the pool.  With the pool
            // still empty, whatever the worker imported keeps an optimal
            // solution (the proof assumes a feasible model has an optimum,
            // see the header): a bound exported with no incumbent anywhere
            // rests on none (a worker whose incumbent the pool refused
            // exports no more), and the pool is monotone, so it was empty
            // at every export.  This rests on HiGHS publishing an incumbent
            // before it tightens anything under it, which holds at threads=1
            // only: its parallel workers lower their limits before the sync
            // that publishes.  A worker whose incumbent the pool refused
            // proves nothing either: its own incumbent, which the race does
            // not hold, cut off its tree.
            if (!at_race_tolerance || incumbent_refused) {
                break;
            }
            if (!std::isfinite(pool_key())) {
                stop(StopReason::kInfeasible);
            } else if (imported) {
                stop(StopReason::kOptimal);
            }
            break;
        case WorkerStatus::kUnbounded:
            if (!imported) {
                stop(StopReason::kUnbounded);
            }
            break;
        case WorkerStatus::kUnboundedOrInfeasible:
            if (!imported && at_race_tolerance) {
                stop(StopReason::kUnboundedOrInfeasible);
            }
            break;
        case WorkerStatus::kStopped:
        case WorkerStatus::kOtherLimit:
        case WorkerStatus::kError:
            break;
    }
    if (mip_running_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        stop(StopReason::kWorkersDone);
    }
}

void RaceBoard::stop(StopReason reason) {
    StopReason expected = StopReason::kNone;
    reason_.compare_exchange_strong(expected, reason, std::memory_order_acq_rel,
                                    std::memory_order_acquire);
    stop_.request_stop();
}

WorkerResult RaceBoard::failed(WorkerKind kind, const std::exception& error) const {
    // An empty detail and a short literal allocate nothing, so after a
    // `bad_alloc` the result is still made and `worker_done` still reached;
    // the message is added only if there is memory for it.
    WorkerResult result = error_result(kind, sense_, {});
    try {
        result.detail = std::string("exception: ") + error.what();
    } catch (const std::bad_alloc&) {
        result.detail = "exception";
    }
    return result;
}

void RaceBoard::report_done(const WorkerResult& result) {
    worker_done(result.status, searched_under_pool(result.exchange), result.at_race_tolerance,
                result.exchange.publish_refused > 0);
}

namespace {

// The solution to report and its publisher: the better of the pool's best
// and the best worker solution, each only if it passes the check.  A worker's
// own incumbent can be better than the pool's best: the pool may have
// refused it, or it may be the one solution never published.
//
// A worker's solution counts only with a primal bound that agrees with the
// check's objective, the pool's rule for a publish; it is then ranked and
// reported by that bound, as a pooled one is by its publisher's, rather than
// by the objective the check recomputes: the same solution, pooled and kept
// by a worker, then ties on the same number, and a worker that reported its
// point's objective wrongly says nothing the race should repeat.
void choose_solution(RaceResult& result, ExchangePool* pool, const OriginalModel& model) {
    const auto sense = static_cast<double>(model.sense);
    for (std::size_t i = 0; i < result.workers.size(); ++i) {
        const WorkerResult& worker = result.workers[i];
        if (worker.solution.empty() ||
            !model.checked_objective(worker.solution, worker.primal_bound)) {
            continue;
        }
        if (!result.winner || sense * worker.primal_bound < sense * result.objective) {
            result.objective = worker.primal_bound;
            result.winner = i;
        }
    }
    std::optional<ExchangePool::PooledEntry> best =
        pool != nullptr ? pool->best_entry() : std::nullopt;
    // The pool's on a tie: it is what the workers shared.
    if (best && model.checked_objective(*best->solution) &&
        (!result.winner || sense * best->objective <= sense * result.objective)) {
        result.objective = best->objective;
        result.winner = static_cast<std::size_t>(best->worker);
        result.solution = *best->solution;
        return;
    }
    if (result.winner) {
        result.solution = result.workers[*result.winner].solution;
    }
}

// The status, read off the board's reason (see `summarize`).
RaceStatus decide_status(const RaceResult& result, bool time_limit_reached, bool within) {
    const bool has_solution = !result.solution.empty();
    switch (result.reason) {
        case StopReason::kOptimal:
        case StopReason::kGapLimit:
            if (has_solution && within) {
                return RaceStatus::kOptimal;
            }
            break;
        case StopReason::kUnbounded:
            return RaceStatus::kUnbounded;
        case StopReason::kUnboundedOrInfeasible:
            return has_solution ? RaceStatus::kUnbounded : RaceStatus::kUnboundedOrInfeasible;
        case StopReason::kInfeasible:
            if (!has_solution) {
                return RaceStatus::kInfeasible;
            }
            break;
        case StopReason::kNone:
        case StopReason::kWorkersDone:
            break;
    }
    if (time_limit_reached) {
        return RaceStatus::kTimeLimit;
    }
    // Every MIP worker failed, whatever the heuristic workers found.
    const auto is_mip = [](const WorkerResult& w) { return w.kind == WorkerKind::kMip; };
    if (std::ranges::any_of(result.workers, is_mip) &&
        std::ranges::all_of(result.workers, [&](const WorkerResult& w) {
            return !is_mip(w) || w.status == WorkerStatus::kError;
        })) {
        return RaceStatus::kError;
    }
    return RaceStatus::kInterrupted;
}

// Whether `worker`'s final bounds and optimality count, as the board's gate
// has them: a MIP worker at the race's tolerance.
bool takes_bounds_from(const WorkerResult& worker) {
    return worker.kind == WorkerKind::kMip && worker.at_race_tolerance;
}

// The dual bound in minimisation form: the best consistent one, capped at
// the objective, raised to the proved objective on a proof of optimality
// (see `summarize`).
double decide_dual(const RaceResult& result, const RaceBoard& board, double sense) {
    const double objective_key = sense * result.objective;
    double dual_key = -kInf;
    const auto take = [&](double dual_bound) {
        const double key = sense * dual_bound;
        if (consistent(key, objective_key, board.gaps())) {
            dual_key = std::max(dual_key, std::min(key, objective_key));
        }
    };
    take(board.best_dual());
    for (const WorkerResult& worker : result.workers) {
        if (takes_bounds_from(worker) && worker.status != WorkerStatus::kError) {
            take(worker.dual_bound);
        }
    }
    if (result.reason == StopReason::kOptimal && !result.solution.empty()) {
        // The proved objective: the best an optimal worker ended with, or,
        // without one, the reported objective, which an infeasible worker
        // proved under the cutoff it imported.  Raised to only when the
        // reported solution is that good; a worse one, left after the proved
        // solution failed the check, keeps the plain bound and is not called
        // optimal.
        double proved_key = kInf;
        for (const WorkerResult& worker : result.workers) {
            // The optimal workers the board counts as proofs.
            if (takes_bounds_from(worker) && worker.status == WorkerStatus::kOptimal &&
                worker.exchange.publish_refused == 0) {
                proved_key = std::min(proved_key, sense * worker.primal_bound);
            }
        }
        if (!std::isfinite(proved_key)) {
            proved_key = objective_key;
        }
        if (within_gap(objective_key, proved_key, board.gaps())) {
            dual_key = std::max(dual_key, std::min(proved_key, objective_key));
        }
    }
    return dual_key;
}

}  // namespace

RaceResult summarize(std::vector<WorkerResult> workers, ExchangePool* pool,
                     const OriginalModel& model, const RaceBoard& board, bool time_limit_reached) {
    const auto sense = static_cast<double>(model.sense);
    RaceResult result;
    result.reason = board.reason();
    result.workers = std::move(workers);
    result.objective = sense * kInf;
    choose_solution(result, pool, model);

    const double objective_key = sense * result.objective;
    double dual_key = decide_dual(result, board, sense);
    result.status = decide_status(result, time_limit_reached,
                                  within_gap(objective_key, dual_key, board.gaps()));
    if (result.status == RaceStatus::kInfeasible) {
        dual_key = kInf;
    }
    result.dual_bound = sense * dual_key;
    result.gap = result.solution.empty() ? kInf : relative_gap(objective_key, dual_key);
    return result;
}

}  // namespace mip_concurrent
