#include "highs_heuristic_worker.h"

#include "exchange_pool.h"
#include "fj.h"
#include "heuristic_common.h"
#include "heuristic_context.h"
#include "highs_exchange.h"
#include "local_mip.h"
#include "lp_data/HighsLp.h"
#include "lp_data/HighsOptions.h"
#include "original_model.h"
#include "race.h"
#include "rng.h"
#include "solution_sink.h"
#include "worker_base.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <expected>
#include <format>
#include <functional>
#include <limits>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mip_concurrent {

namespace {

// The heuristic's own solution sink, publishing to the race's pool.
//
// `on_accept` runs on the worker's thread for every solution the
// heuristic's own pool accepts, outside that pool's lock, and nowhere else:
// one worker runs one slot on one thread.  So the fields below are written
// and read on that thread only.
class PoolSink final : public SolutionSink {
public:
    PoolSink(const HeuristicModel& model, ExchangePool& pool, int worker,
             const std::function<void()>& on_new_best)
        : SolutionSink(*model.view().integrality, worker),
          pool_(pool),
          sense_(model.sense()),
          worker_(worker),
          on_new_best_(on_new_best) {}

    // The best solution, by the view's objective, it published that the pool
    // did not refuse as invalid; empty for none.
    [[nodiscard]] std::vector<double>& best() { return best_; }
    // Its publishes, counted as a HiGHS worker's are; a heuristic imports
    // nothing, it restarts from the pool instead.
    [[nodiscard]] const ExchangeCounts& counts() const { return counts_; }
    // Whether the heuristic's own pool has accepted any solution.
    [[nodiscard]] bool found() const { return found_; }

protected:
    void on_accept(double objective, const std::vector<double>& solution, int /*source*/,
                   const WorkerTrace& /*trace*/, size_t /*effort_at*/) override {
        found_ = true;
        // Only a solution better than the pool's best is published, as the
        // paper's perpetual local search publishes (section 2.3: "better than
        // the current best one in the pool").  The pool has something better
        // than any other, and its check is an O(nnz) pass for nothing.
        if (!improves_on_pool(pool_, sense_, objective)) {
            return;
        }
        // The pool checks the vector against the original model and computes
        // its objective there; `objective` is the view's, in minimisation
        // form, and serves only to rank this worker's own best.
        const PublishResult result = [&] {
            const ExchangeTimer timer(counts_.publish_s);
            return pool_.publish(worker_, solution);
        }();
        counts_.published += static_cast<std::size_t>(result == PublishResult::kAccepted ||
                                                      result == PublishResult::kNewBest);
        counts_.new_best += static_cast<std::size_t>(result == PublishResult::kNewBest);
        counts_.publish_refused += static_cast<std::size_t>(result == PublishResult::kInvalid);
        if (result == PublishResult::kInvalid) {
            return;
        }
        if (objective < best_objective_) {
            best_objective_ = objective;
            best_ = solution;
        }
        if (result == PublishResult::kNewBest && on_new_best_) {
            on_new_best_();
        }
    }

private:
    ExchangePool& pool_;
    const double sense_;
    const int worker_;
    const std::function<void()>& on_new_best_;
    double best_objective_ = std::numeric_limits<double>::infinity();
    bool found_ = false;
    std::vector<double> best_;
    ExchangeCounts counts_;
};

// A `run_until_stopped` budget from a heuristic's effort and patience
// options, sized as the presolve dispatch sizes one worker's: both in
// multiples of `nnz << 10`, patience clamped by the effort, and an attempt a
// tenth of the effort.  Only the stop ends the run; the effort is the
// attempt granularity, the patience when a stalled worker restarts.  An
// effort whose budget truncates to no work on this model is refused: the
// heuristic would end at once, as if it could not search the model.
std::expected<HeuristicBudget, std::string> until_stopped_budget(const ProblemView& view,
                                                                 std::string_view name,
                                                                 double effort, double patience) {
    const auto nnz = static_cast<size_t>(view.model->a_matrix_.numNz());
    const size_t total = heuristic_effort_budget(nnz, effort);
    if (total == 0) {
        return std::unexpected(std::format(
            "{} effort {:g} gives no work on this model of {} nonzeros", name, effort, nnz));
    }
    const size_t stale = patience_threshold(nnz, patience, total);
    return make_until_stopped_budget(make_budget(total, 1, stale).attempt_cap, stale);
}

}  // namespace

RestartSource pool_restart_source(ExchangePool& pool, double& seconds) {
    return [&pool, &seconds](Rng& rng, std::vector<double>& out) {
        const ExchangeTimer timer(seconds);
        return pool.get_restart(rng, out);
    };
}

bool improves_on_pool(const ExchangePool& pool, double sense, double view_objective) {
    // The fast lane in the view's minimisation form: +inf while the pool is
    // empty, in either sense.  A stale read, from another worker publishing
    // meanwhile, at worst publishes one solution the pool then ranks below
    // its best.
    // By more than rounding: the heuristic's objective is updated
    // incrementally, so the pool's own best, found again, can come back an
    // ulp or so lower.  The margin is the one imports use.
    return view_objective < tightened(sense * pool.best_objective());
}

HeuristicModel::HeuristicModel(const HighsLp& model, double feastol, double epsilon)
    : sense_(model.sense_ == ObjSense::kMaximize ? -1.0 : 1.0) {
    auto made = make_problem(model, storage_, feastol, epsilon);
    if (!made) {
        throw std::invalid_argument(
            std::format("heuristic workers cannot search this model: {}", made.error().message));
    }
    view_ = *made;
}

WorkerResult run_heuristic_worker(const HeuristicModel& model, const WorkerConfig& config,
                                  const std::stop_token& stop, ExchangePool& pool, int worker,
                                  const std::function<void()>& on_new_best,
                                  const HeuristicSettings& settings) {
    const auto start = std::chrono::steady_clock::now();
    // The race's stop as the flag mip-heuristics polls.  The callback runs
    // inside `request_stop`, on the requesting thread, or here if the stop
    // is already requested.  Relaxed: the flag only ends the run and
    // publishes nothing a reader would need to see with it.
    std::atomic<bool> stopped{false};
    const std::stop_callback bridge(stop,
                                    [&stopped] { stopped.store(true, std::memory_order_relaxed); });

    // The options object gives a log sink with output off.
    HighsOptions options;
    options.output_flag = false;
    const ProblemView& view = model.view();
    PoolSink sink(model, pool, worker, on_new_best);
    // Both run on this thread: mip-heuristics runs the one slot on its
    // caller's thread.
    double pool_read_s = 0.0;
    // Without solution exchange (#68) the worker restarts as with an empty
    // pool: from its heuristic's own pool, its own best solutions.
    const RestartSource from_pool =
        config.reads_pool ? pool_restart_source(pool, pool_read_s)
                          : [](Rng& /*rng*/, std::vector<double>& /*out*/) { return false; };
    const uint32_t base_seed = heuristic_base_seed(config.seed);
    // A model without nonzeros gives every effort a budget of no work: no
    // effort is at fault, so the worker ends as one that cannot search the
    // model, not with an effort's refusal.
    if (view.model->a_matrix_.numNz() == 0) {
        WorkerResult result = error_result(config.kind, model.sense(), "no nonzeros to search");
        result.status = WorkerStatus::kOtherLimit;
        return result;
    }
    // Both budgets before either search runs, so a refused one ends the
    // worker before it searches at all.  The FJ worker's LocalMIP follows
    // its FJ, so every worker needs LocalMIP's.
    const bool fj_first = config.kind == WorkerKind::kFj;
    const auto fj_budget =
        fj_first ? until_stopped_budget(view, "FJ", settings.fj_effort, settings.fj_patience)
                 : std::expected<HeuristicBudget, std::string>{};
    const auto local_mip_budget = until_stopped_budget(view, "LocalMIP", settings.local_mip_effort,
                                                       settings.local_mip_patience);
    for (const auto* budget : {&fj_budget, &local_mip_budget}) {
        if (!budget->has_value()) {
            return error_result(config.kind, model.sense(), budget->error());
        }
    }

    bool ran_fj = false;
    if (fj_first) {
        // FJ until the pool holds a solution, from any worker, or without
        // solution exchange until FJ found one itself: the terminator is
        // polled between attempts.
        const bool reads_pool = config.reads_pool;
        const ExecutionContext fj_exec{
            .num_workers = 1,
            .base_seed = base_seed,
            .deadline = {},
            .log_options = options.log_options,
            .terminator = [&pool, &sink,
                           reads_pool] { return reads_pool ? pool.version() > 0 : sink.found(); },
            .stop = &stopped};
        static_cast<void>(
            fj::run_until_stopped(view, *fj_budget, fj_exec, /*worker=*/0, from_pool, sink));
        ran_fj = true;
    }
    bool ran_local_mip = false;
    if (!stop.stop_requested()) {
        const ExecutionContext exec{.num_workers = 1,
                                    .base_seed = base_seed,
                                    .deadline = {},
                                    .log_options = options.log_options,
                                    .terminator = {},
                                    .stop = &stopped};
        // After FJ, slot 1, whose first start is perturbed: the pool's best
        // is then likely FJ's own point, and slot 0 would start on it as is.
        static_cast<void>(local_mip::run_until_stopped(view, *local_mip_budget, exec,
                                                       /*worker=*/ran_fj ? 1 : 0, from_pool, sink));
        ran_local_mip = true;
    }

    WorkerResult result;
    result.kind = config.kind;
    // Only the race's stop ends a heuristic that can search; one that
    // returned without it had a model its workers could not search at all.
    result.status = stop.stop_requested() ? WorkerStatus::kStopped : WorkerStatus::kOtherLimit;
    if (ran_fj) {
        result.detail = ran_local_mip ? "fj, then local-mip" : "fj";
    } else {
        result.detail = "local-mip";
    }
    const double sense = model.sense();
    result.solution = std::move(sink.best());
    // Its objective recomputed here on the pool's original model, as the
    // pool's check computed it on taking the solution, not the view's: the
    // search keeps that one incrementally, and the race reports a worker's
    // solution only with a bound that agrees with its point's.
    result.primal_bound = pool.model()
                              .checked_objective(result.solution)
                              .value_or(sense * std::numeric_limits<double>::infinity());
    result.dual_bound = -sense * std::numeric_limits<double>::infinity();
    result.exchange = sink.counts();
    result.exchange.pool_read_s = pool_read_s;
    result.run_time_s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    return result;
}

}  // namespace mip_concurrent
