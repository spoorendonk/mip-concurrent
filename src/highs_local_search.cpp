#include "highs_local_search.h"

#include "exchange_pool.h"
#include "fj.h"
#include "heuristic_common.h"
#include "heuristic_context.h"
#include "local_mip.h"
#include "rng.h"
#include "solution_sink.h"
#include "worker_base.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <utility>
#include <vector>

namespace mip_concurrent {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

using Submit = std::function<bool(const std::vector<double>&, bool)>;

// Offers HiGHS the first solution LocalMIP's own pool accepts that beats
// `below`, in the view's minimisation form, and then ends LocalMIP through
// `done`, its `ExecutionContext::stop`.  One heuristic, one thread; only the
// worker's thread stores to `done` here.
class SubmitSink final : public SolutionSink {
public:
    SubmitSink(const ProblemView& view, const Submit& submit, double below, std::atomic<bool>& done)
        : SolutionSink(*view.integrality, 0), submit_(submit), below_(below), done_(done) {}

protected:
    void on_accept(double objective, const std::vector<double>& solution, int /*source*/,
                   const WorkerTrace& /*trace*/, size_t /*effort_at*/) override {
        if (!(objective < below_) || done_.load(std::memory_order_relaxed)) {
            return;
        }
        static_cast<void>(submit_(solution, /*local_mip=*/true));
        done_.store(true, std::memory_order_relaxed);
    }

private:
    const Submit& submit_;
    const double below_;
    std::atomic<bool>& done_;
};

// Effort between two of the runner's checks: a tenth of a patience, or
// for FJ its next callback past that.
std::size_t check_interval(std::size_t patience) {
    return std::max<std::size_t>(patience / 10, 1);
}

}  // namespace

// SCIP's single localsearch run: LocalMIP's patience counter, reset by a
// better solution or by its violated rows falling to at most 90% of their
// count at the last reset, crossing `kLocalMipPatience` x `size` ends the
// run (mip-heuristics' `local_mip_stall_ends_run`), as do the caller's stop
// and the terminator; no ceiling on the run.  At least 1, because 0 would
// mean no gate.  Without `violations`, the patience is the slot's, effort
// since the sink's best moved alone, and a worker is never retired for
// staleness.
HeuristicBudget SeatLocalSearch::local_mip_budget(std::size_t size, bool violations) {
    const std::size_t patience = std::max<std::size_t>(kLocalMipPatience * size, 1);
    HeuristicBudget budget = make_until_stopped_budget(check_interval(patience), patience);
    if (violations) {
        budget.local_mip_stall_ends_run = true;
    } else {
        std::swap(budget.stale, budget.worker_stale);
    }
    return budget;
}

// HiGHS's single FJ run: FJ's own stall counter, reset by a new low in
// violated rows as well as by a better solution, crossing `kFjStall` x nnz,
// or its effort crossing `kFjTotal` x nnz, ends the run, as do the caller's
// stop and the terminator.  Both at least 1, for the stall because 0 would
// mean no gate.
HeuristicBudget SeatLocalSearch::fj_budget(std::size_t nnz) {
    const std::size_t stall = std::max<std::size_t>(kFjStall * nnz, 1);
    HeuristicBudget budget = make_until_stopped_budget(check_interval(stall), stall);
    budget.per_worker = std::max<std::size_t>(kFjTotal * nnz, 1);
    budget.fj_stall_ends_run = true;
    return budget;
}

SeatLocalSearch::SeatLocalSearch(int seed, double feastol, double epsilon, TreeLocalSearch tree,
                                 bool violations, bool fj_native_equal)
    : seed_(heuristic_base_seed(seed)),
      feastol_(feastol),
      epsilon_(epsilon),
      tree_(tree),
      violations_(violations),
      fj_native_equal_(fj_native_equal) {
    quiet_.output_flag = false;
}

void SeatLocalSearch::stop() {
    stopped_.store(true);
    done_.store(true);
}

void SeatLocalSearch::arm() {
    // After the clear, not before: a `stop` between the two leaves `done_`
    // set by its own second store, one before the clear is seen here.
    done_.store(false);
    if (stopped_.load()) {
        done_.store(true);
    }
}

HighsLocalSearchHook SeatLocalSearch::hook() {
    HighsLocalSearchHook hook;
    hook.run = [this](const HighsLp& model, const std::vector<double>& col_lower,
                      const std::vector<double>& col_upper, const std::vector<double>& incumbent,
                      HighsInt depth, const std::function<bool()>& stopped, const Submit& submit) {
        run(model, col_lower, col_upper, incumbent, depth, stopped, submit);
    };
    return hook;
}

void SeatLocalSearch::run(const HighsLp& model, const std::vector<double>& col_lower,
                          const std::vector<double>& col_upper,
                          const std::vector<double>& incumbent, HighsInt depth,
                          const std::function<bool()>& stopped, const Submit& submit) {
    if (stopped_.load()) {
        return;
    }
    const bool root = depth == 0;
    const bool run_fj = root || tree_ != TreeLocalSearch::kLocalMip;
    const bool run_local_mip = root || tree_ != TreeLocalSearch::kFj;
    model_ = model;
    model_.col_lower_ = col_lower;
    model_.col_upper_ = col_upper;
    const auto made = make_problem(model_, storage_, feastol_, epsilon_);
    if (!made || made->degenerate()) {
        return;
    }
    const ProblemView& view = *made;
    // A seed of its own for every call, as SCIP's generator moves on.
    const std::uint32_t base_seed = seed_ + calls_++;
    const ExecutionContext exec{.num_workers = 1,
                                .base_seed = base_seed,
                                .deadline = {},
                                .log_options = quiet_.log_options,
                                .terminator = stopped,
                                .stop = &done_,
                                .fj_native_equal = fj_native_equal_};

    if (run_fj) {
        arm();
        // The call's own pool: every FJ offer strictly improves on FJ's own
        // best, so the pool's best is FJ's last solution.
        SolutionSink sink(*view.integrality, 0);
        // A fresh start, SCIP's `useinitialsol` false, not HiGHS's start from
        // the incumbent: from the incumbent FJ tends to stay stuck near it
        // (Simon's choice, #73).
        const RestartSource fresh = [](Rng& /*rng*/, std::vector<double>& /*out*/) {
            return false;
        };
        static_cast<void>(fj::run_until_stopped(view, fj_budget(view.nnz), exec,
                                                /*worker=*/0, fresh, sink));
        // As HiGHS's FJ hands its last solution to `trySolution` once its
        // run ends; but nothing once the race's stop is seen here (our
        // choice: HiGHS's FJ has no such stop).  A stop after this check
        // still lets the offer through, as it does LocalMIP's.
        if (!stopped_.load() && sink.copy_best(fj_best_)) {
            static_cast<void>(submit(fj_best_, /*local_mip=*/false));
        }
    }
    if (!run_local_mip || stopped_.load() || stopped()) {
        return;
    }

    // `incumbent` is HiGHS's own, so it holds what FJ just found.  One of
    // another length, from before a restart's presolve, counts as none.
    const auto has_incumbent = [&incumbent, ncol = static_cast<std::size_t>(view.ncol)] {
        return incumbent.size() == ncol;
    };
    const auto objective_nnz = static_cast<std::size_t>(
        std::ranges::count_if(*view.col_cost, [](double c) { return c != 0.0; }));
    const double below = has_incumbent() ? tightened(view.objective(incumbent)) : kInf;
    arm();
    SubmitSink sink(view, submit, below, done_);
    const RestartSource from_incumbent = [&](Rng& /*rng*/, std::vector<double>& out) {
        if (!has_incumbent()) {
            return false;
        }
        out = incumbent;
        return true;
    };
    static_cast<void>(local_mip::run_until_stopped(
        view, local_mip_budget(view.nnz + objective_nnz, violations_), exec,
        /*worker=*/0, from_incumbent, sink));
}

}  // namespace mip_concurrent
