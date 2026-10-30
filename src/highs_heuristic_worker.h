#pragma once

// The heuristic workers: mip-heuristics' LocalMIP and FJ on threads of their
// own for the whole race, feeding the solution pool and restarting from it.
// Worker adapter, like highs_worker.h: it includes mip-heuristics' core and
// HiGHS's model types.

#include "heuristic_context.h"
#include "lp_data/HighsLp.h"
#include "race.h"

#include <cstddef>
#include <functional>
#include <span>
#include <stop_token>
#include <vector>

namespace mip_concurrent {

class ExchangePool;

// The model the heuristic workers search, built once per race and read by
// all of them: mip-heuristics' view over the original model, minimally
// presolved.  The paper's perpetual local search (Race, Exchange, Improve,
// section 2.3) runs on a minimally presolved problem, which here means the
// reductions whose postsolve only puts values back (mip-concurrent #69):
// fixed columns are removed, empty rows dropped and singleton rows turned
// into bounds on their column, until none is left; a bound that fixes a
// column removes it in turn.  No aggregation and no dual reduction.  So a
// point of the view becomes one of the original model by putting the
// removed columns' values back, and a pooled point becomes one of the view
// by dropping them, both in O(columns), and every solution reaches the pool
// in its space.  A model the reductions leave without nonzeros (every row a
// singleton, say) gives the workers nothing to search: they end as on a
// model without nonzeros, publishing nothing, and the HiGHS workers, whose
// presolve removes the same, solve it.
class HeuristicModel {
public:
    // `feastol` is the tolerance the workers search to: at most every HiGHS
    // worker's `mip_feasibility_tolerance`, so what a heuristic publishes
    // every HiGHS worker can import; the reductions round integer bounds and
    // check removed rows with it.  `epsilon` is HiGHS's `small_matrix_value`.
    // `presolve` false searches the original model as it is.  Throws
    // `std::invalid_argument` on a model mip-heuristics refuses, or one the
    // reductions prove infeasible.
    HeuristicModel(const HighsLp& model, double feastol, double epsilon, bool presolve = true);
    HeuristicModel(const HeuristicModel&) = delete;
    HeuristicModel& operator=(const HeuristicModel&) = delete;
    HeuristicModel(HeuristicModel&&) = delete;
    HeuristicModel& operator=(HeuristicModel&&) = delete;
    ~HeuristicModel() = default;

    [[nodiscard]] const ProblemView& view() const { return view_; }
    // +1 for a minimisation, -1 for a maximisation: the view is in
    // minimisation form, the pool and the results in the model's own sense.
    [[nodiscard]] double sense() const { return sense_; }
    // How many of the original model's columns the reductions removed.
    [[nodiscard]] std::size_t removed_columns() const { return values_.size() - kept_.size(); }

    // `view_x`, a point of the view, as a point of the original model, in
    // `out`: the removed columns at their fixed values.
    void to_original(std::span<const double> view_x, std::vector<double>& out) const;
    // `original_x`, a point of the original model, as a point of the view,
    // in `out`: the removed columns dropped.
    void to_view(std::span<const double> original_x, std::vector<double>& out) const;

private:
    // The model the view is over, the original one reduced.
    HighsLp model_;
    // View column j is the original model's column `kept_[j]`; `values_`,
    // one per original column, holds each removed one's value.
    std::vector<HighsInt> kept_;
    std::vector<double> values_;
    ProblemStorage storage_;
    ProblemView view_;
    double sense_;
};

// The restart source a heuristic worker hands mip-heuristics: the pool's best
// with `best_only`, otherwise a crossover of pooled entries or a copy of one
// drawn towards the better ones (`ExchangePool::get_restart`), mapped into
// `model`'s view, false while the pool is empty.  Each call adds its
// seconds, the pool's lock, the copy and the mapping, to `seconds`
// (`ExchangeCounts::pool_read_s`); the source must be called on the thread
// that owns `seconds`, and `model`, `pool` and `seconds` must outlive it.
RestartSource pool_restart_source(const HeuristicModel& model, ExchangePool& pool, double& seconds,
                                  bool best_only);

// The LNS worker's start while the pool is empty (see `run_lns_worker`):
// `point`'s retained point, mapped into the original model's columns, into
// `out`; false, with `out` untouched, before a LocalMIP search has retained
// one.  Thread-safe as `point` is, so the LNS thread may call it while the
// LocalMIP workers offer; `model` and `point` must outlive it.
std::function<bool(std::vector<double>&)> least_violated_start(const HeuristicModel& model,
                                                               const LeastViolatedPoint& point);

// Whether a solution with objective `view_objective`, in the heuristic
// view's minimisation form, beats the pool's best; `sense` is the model's,
// as `HeuristicModel::sense`.  A heuristic worker publishes only those.
[[nodiscard]] bool improves_on_pool(const ExchangePool& pool, double sense, double view_objective);

// Runs one heuristic worker on the calling thread until `stop` is requested,
// and returns what it found: status `kStopped`, its best published solution
// and objective, and no dual bound, since a heuristic proves nothing.
//
// `config.kind` picks the heuristic:
// - `kLocalMip`: LocalMIP throughout.
// - `kFj`: FJ until the pool holds a solution, then LocalMIP on the same
//   thread.  This is our reading of "FJ early on": FJ is a feasibility
//   heuristic, and once the race has a solution the thread is worth more as
//   a second local search than as an idle core.
// `config.seed` seeds the worker; `config.options` are not read.
// `settings` gives each heuristic's effort, patience and restart (see
// `HeuristicSettings`); the other fields are not read.  An effort whose
// budget comes to no work on this model (one below 1 / (nnz << 10)) ends
// the worker at once, before it searches, as `kError` with the reason as its
// detail: it would otherwise end as if it could not search the model.  A
// model without nonzeros, which no effort gives any work, ends it at once
// as `kOtherLimit`, a model it cannot search, blaming no effort.
//
// Every solution the heuristic's own pool accepts that beats `pool`'s best
// is published to it as worker `worker`, which checks it against the
// original model; a publish the pool counts a new best calls
// `on_new_best`, on this thread.  A
// stalled search restarts from the pool's best, as the paper's local search
// does (section 2.3), or with `settings.crossover_restarts` from
// `pool.get_restart`, the best or a crossover of pooled solutions; either
// falls back to the heuristic's own pool and a fresh construction while the
// pool is empty; `settings.fj_restart` and `local_mip_restart` say what is
// made of that point, `local_mip_restart_weights` whether the restarted
// LocalMIP search draws its weights.  With `least_violated`, every LocalMIP search offers it
// its least-violated infeasible point, the LNS worker's start while the
// pool is empty (`least_violated_start`).  Without
// `config.reads_pool` it never restarts from the pool, and the FJ worker
// turns to LocalMIP once FJ has found a solution itself (#68).
//
// `stop` is polled on the heuristic's own cadence (mip-heuristics'
// `run_until_stopped`): LocalMIP every fixed amount of counted work, FJ in
// every callback, and both between attempts.  Only building a fresh worker
// polls nothing.
WorkerResult run_heuristic_worker(const HeuristicModel& model, const WorkerConfig& config,
                                  const std::stop_token& stop, ExchangePool& pool, int worker,
                                  const std::function<void()>& on_new_best = {},
                                  const HeuristicSettings& settings = {},
                                  LeastViolatedPoint* least_violated = nullptr);

}  // namespace mip_concurrent
