#pragma once

// The heuristic workers: mip-heuristics' LocalMIP and FJ on threads of their
// own for the whole race, feeding the solution pool and restarting from it.
// Worker adapter, like highs_worker.h: it includes mip-heuristics' core and
// HiGHS's model types.

#include "heuristic_context.h"
#include "race.h"

#include <functional>
#include <stop_token>

class HighsLp;

namespace mip_concurrent {

class ExchangePool;

// The model the heuristic workers search, built once per race and read by
// all of them: mip-heuristics' view over the original model, not a presolved
// one.  The paper's perpetual local search (Race, Exchange, Improve, section
// 2.3) runs on a minimally presolved problem; running on the original model
// is this repository's deviation, which keeps every solution in the pool's
// space as it is found.
class HeuristicModel {
public:
    // `model` must outlive this.  `feastol` is the tolerance the workers
    // search to: at most every HiGHS worker's `mip_feasibility_tolerance`,
    // so what a heuristic publishes every HiGHS worker can import.
    // `epsilon` is HiGHS's `small_matrix_value`.  Throws
    // `std::invalid_argument` on a model mip-heuristics refuses.
    HeuristicModel(const HighsLp& model, double feastol, double epsilon);
    HeuristicModel(const HeuristicModel&) = delete;
    HeuristicModel& operator=(const HeuristicModel&) = delete;
    HeuristicModel(HeuristicModel&&) = delete;
    HeuristicModel& operator=(HeuristicModel&&) = delete;
    ~HeuristicModel() = default;

    [[nodiscard]] const ProblemView& view() const { return view_; }
    // +1 for a minimisation, -1 for a maximisation: the view is in
    // minimisation form, the pool and the results in the model's own sense.
    [[nodiscard]] double sense() const { return sense_; }

private:
    ProblemStorage storage_;
    ProblemView view_;
    double sense_;
};

// The restart source a heuristic worker hands mip-heuristics: a crossover of
// pooled entries or a copy of one drawn towards the better ones
// (`ExchangePool::get_restart`), false while the pool is empty.  Each call
// adds its seconds, the pool's lock and the copy, to `seconds`
// (`ExchangeCounts::pool_read_s`); the source must be called on the thread
// that owns `seconds`, and both `pool` and `seconds` must outlive it.
RestartSource pool_restart_source(ExchangePool& pool, double& seconds);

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
// `settings` gives each heuristic's effort and patience (see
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
// stalled search restarts from `pool.get_restart`: the pool's best or a
// crossover of pooled solutions, falling back to the heuristic's own pool
// and a fresh construction while the pool is empty.  Without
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
                                  const HeuristicSettings& settings = {});

}  // namespace mip_concurrent
