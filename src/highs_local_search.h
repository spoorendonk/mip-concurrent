#pragma once

// FJ and LocalMIP inside a HiGHS worker's own search (mip-concurrent #66), as
// the B&B seats of Race, Exchange, Improve (Mexi & Rehfeldt, section 2.1) and
// of SCIP 11's concurrent solver run feasibility jump and local search.
// Worker adapter, like highs_worker.h: it includes HiGHS and mip-heuristics'
// core.

#include "heuristic_context.h"
#include "lp_data/HighsCallback.h"
#include "lp_data/HighsLp.h"
#include "lp_data/HighsOptions.h"
#include "race.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace mip_concurrent {

// This repository's HiGHS patch calls the hook (`HighsLocalSearchHook`)
// before every run's root node, the first and each restart's, and, by
// `mip_local_search_freq`, at nodes in the tree (see the patch script).  Each
// call runs FJ, then LocalMIP, one mip-heuristics slot each on the worker's
// own thread, over the presolved model within the bounds HiGHS hands over,
// and offers what they find to HiGHS as its own heuristics' solutions; its
// improving-solution callback then publishes them to the race like any other
// incumbent.  FJ follows HiGHS's own FJ (HighsFeasibilityJump.cpp), which
// ranks above SCIP's feasjump for FJ, except for its start; LocalMIP
// follows SCIP's localsearch (heur_localsearch.c):
// - FJ starts afresh, as SCIP's (`useinitialsol` false), not from the
//   incumbent as HiGHS's: from there it tends to stay stuck near it.  As
//   HiGHS's FJ, it runs until `kFjStall` x nnz of its effort without
//   progress (upstream FJ's `effortSinceLastImprovement`: neither a better
//   solution nor a new low in violated rows) or `kFjTotal` x nnz in all
//   (mip-heuristics' `fj_stall_ends_run`, with `per_worker` as the total),
//   and then offers HiGHS its last solution, its best, if it found one and
//   the race has not stopped.
// - LocalMIP starts from HiGHS's incumbent, after FJ's, and counts only
//   solutions better than it (SCIP's objective target, the cutoff); it stops
//   at the first, or after `kLocalMipPatience` x (nnz + the objective's
//   nonzeros) of its effort without progress: neither a better solution nor
//   its violated rows falling to at most 90% of their count when the counter
//   last restarted (mip-heuristics' `local_mip_stall_ends_run`).  It is one
//   run, as SCIP's: a worker that retires for any reason (that patience, or
//   its feasible random walks used up) ends the call, never rebuilt.
// Our readings where the two differ:
// - mip-heuristics' effort units (FJ steps, LocalMIP coefficient accesses)
//   stand in for SCIP's.
// - FJ checks both limits only at upstream FJ's callbacks, a new solution
//   or every 500000 units of effort (`CALLBACK_EFFORT`), as HiGHS's FJ
//   does, so below about 1950 nonzeros its stall limit is that, not
//   `kFjStall` x nnz (and below about 490 its total).
// - LocalMIP's progress is SCIP's rule in both starts.  From the incumbent,
//   whose one violated row is the cutoff, it is a better solution, which
//   resets the count to 0, so only the objective counts from then on.  With
//   no incumbent (FJ found nothing) the bound is infinite, and the 10% cuts
//   in violated rows keep the run going while they fall.  mip-heuristics
//   reads the 10% against the count at the counter's last restart, not the
//   fewest seen, so a LocalMIP restart, which raises the count, must cut
//   below that again.
// - FJ takes equality rows as the worker's `mip_heuristic_fj_native_equal`
//   has it, as mip-heuristics' FJ does (whole by default), where HiGHS's
//   splits them.
// - The presolved model's rows stand in for SCIP's LP rows, so no cuts.
// - LocalMIP never restarts from where the previous call ended (SCIP's
//   `useterminalsol`): the core does not hand that point back.
// Below the root a call runs only FJ or only LocalMIP when the worker's
// `TreeLocalSearch` says so, as the paper's periodic feasibility jump and
// periodic local search seats run one heuristic each (#67).
// The race's stop (`stop`), which the race also requests at its deadline,
// ends a call inside the core's attempts, at FJ's or LocalMIP's own polls,
// and FJ then offers nothing unless the stop comes after its last check.
// HiGHS's terminator and time limit are polled only between attempts, a
// tenth of a patience each, and only every other one, so they end a call
// within two attempts.
//
// One per worker: everything but `stop` runs on the worker's thread.
// `hook` holds this by reference, so it must outlive the run.
class SeatLocalSearch {
public:
    // HiGHS's FJ limits: effort without progress, and in all.
    static constexpr std::size_t kFjStall = 256;
    static constexpr std::size_t kFjTotal = 1024;
    // SCIP's `maxeffortfac` for localsearch.
    static constexpr std::size_t kLocalMipPatience = 256;

    // The budget of one FJ call over a view of `nnz` nonzeros.
    [[nodiscard]] static HeuristicBudget fj_budget(std::size_t nnz);
    // The budget of one LocalMIP call over a view of `size` nonzeros, the
    // objective's included.  Without `violations` (the
    // `--no-local-mip-violation-patience` ablation, the rule before #89) only
    // a better solution restarts the patience, and a worker LocalMIP retires
    // is rebuilt from the incumbent.
    [[nodiscard]] static HeuristicBudget local_mip_budget(std::size_t size, bool violations = true);

    // `seed` is the worker's; `feastol` its `mip_feasibility_tolerance`,
    // `epsilon` HiGHS's `small_matrix_value`; `tree` what runs below the
    // root; `violations` as `local_mip_budget`'s; `fj_native_equal` the
    // worker's `mip_heuristic_fj_native_equal`, so its FJ takes equality rows
    // as its presolve and long-lived FJ do.
    SeatLocalSearch(int seed, double feastol, double epsilon,
                    TreeLocalSearch tree = TreeLocalSearch::kBoth, bool violations = true,
                    bool fj_native_equal = HighsOptions{}.mip_heuristic_fj_native_equal);

    [[nodiscard]] HighsLocalSearchHook hook();

    // Ends the running call, if any, and every later one; any thread may
    // call it (the race's stop callback does).
    void stop();

    // The hook's `run` (see `HighsLocalSearchHook`); `depth` 0 is a root.
    void run(const HighsLp& model, const std::vector<double>& col_lower,
             const std::vector<double>& col_upper, const std::vector<double>& incumbent,
             HighsInt depth, const std::function<bool()>& stopped,
             const std::function<bool(const std::vector<double>&, bool)>& submit);

private:
    // A log sink with output off, for the core's solvers.
    HighsOptions quiet_;
    // The model with the call's bounds, and the view's storage over it,
    // reused from call to call, as is FJ's best.
    HighsLp model_;
    ProblemStorage storage_;
    std::vector<double> fj_best_;
    // Shared with `stop`'s thread.  `stopped_`: the race has stopped, set
    // by `stop` only.  `done_`: the core's `ExecutionContext::stop` for the
    // running heuristic, set by `stop` and by the call's sink at its first
    // LocalMIP solution, cleared by `arm` before each heuristic.  Sequentially
    // consistent, so `arm` never clears a stop away (see `arm`).
    std::atomic<bool> stopped_{false};
    std::atomic<bool> done_{false};
    // Clears `done_` for the next heuristic unless the race has stopped.
    void arm();
    std::uint32_t seed_;
    std::uint32_t calls_ = 0;
    double feastol_;
    double epsilon_;
    TreeLocalSearch tree_;
    bool violations_;
    bool fj_native_equal_;
};

}  // namespace mip_concurrent
