#pragma once

// Worker-adapter side: one HiGHS worker's side of the solution exchange.
// Includes HiGHS, so only targets that link it may include this.

#include "bound_pool.h"
#include "exchange_pool.h"
#include "lp_data/HConst.h"
#include "lp_data/HighsCallback.h"
#include "race.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace mip_concurrent {

// How much a pooled solution must beat a worker's primal bound by, relative
// to max(1, |bound|), before the worker imports it.  HiGHS recomputes an
// imported solution's objective in its own arithmetic, so the bound it then
// reports can sit an ulp or so above the pooled objective; a strict
// comparison would offer the same solution again at every later version
// change, and HiGHS would map and refuse it every time.  1e-9 is the margin
// mip-heuristics' `SolutionPool` itself counts an improvement by
// (`kImprovementObjMargin`), far below any gap tolerance.
inline constexpr double kImportMargin = 1e-9;

// `key`, an objective in minimisation form, less the margin: what another
// objective must lie below to beat `key` rather than be `key` found again in
// HiGHS's arithmetic.  +inf stays +inf, which any finite objective beats; the
// margin would make it inf - inf, a NaN no objective compares below.
inline double tightened(double key) {
    return std::isfinite(key) ? key - (kImportMargin * std::max(1.0, std::abs(key))) : key;
}

// One worker's side of the solution exchange.
//
// Out of the worker: HiGHS's improving-solution callback hands each new
// incumbent, postsolved, to `publish`.
//
// Into it: this repository's HiGHS patch polls an external exchange hook
// (`HighsExternalExchange`, built by `hook`) after every node of a dive,
// before each plunge, after setup and at the root's query points.  The hook
// carries the pool's fast lane and version counter: while the version is
// unchanged a poll is one acquire load.  On a change HiGHS first calls
// `pull`, imports what it returns straight into its reduced space (an O(1)
// objective screen first, no second check in the original space, no repair
// LP: a solution that does not map is dropped), then applies the fast lane
// as an objective cutoff, mirroring its own incumbent update without an
// incumbent (mip-concurrent #15, #16).  HiGHS counts what it adopted and
// what it dropped, and times both paths, in the hook; `finish` reads them.
// A refused solution is offered again whenever the pool's version changes,
// since the pool keeps no record of who refused what, and each offer counts.
// The counts are statistics, except `imported` and `cutoffs`, which tell the
// race that the worker searched under a bound the pool set.
//
// Bounds (Stage 4), with a bound pool: the same hook carries the pool's
// version counter and two calls, all in the original model's columns.
// HiGHS hands its tightened integer bounds to `export_bounds` after setup,
// on entering its main loop and whenever its global domain changes there,
// and polls the version after setup and after each sync of its global
// domain, pulling and applying what changed (mip-concurrent #28, #29).  The
// dual/symmetry worker imports but never exports: its dual reductions and
// symmetry handling may cut off optima the others keep.  Nor does a worker
// below the race's feasibility tolerance, whose propagation can cut off
// what is feasible at the race's.  Nor does a worker
// export once the pool has refused one of its solutions: its bounds rest on
// its own incumbent (the objective cutoff that derives them), which the
// race then does not hold.
//
// Thread confinement: a worker runs HiGHS with threads=1, so the callback
// and the hook's `pull` run on the worker's own thread, the MIP heuristics
// mip-heuristics injects included (with one thread, HiGHS runs their
// parallel `trySolution` inline), and HiGHS polls only outside its parallel
// lock.  Nothing here is shared; the pool is.
class ExchangeSide {
public:
    // With `bounds`, the worker shares bounds through it, exporting only if
    // `export_bounds`; `bounds` must outlive the run.
    ExchangeSide(ExchangePool& pool, int worker, ObjSense sense, BoundPool* bounds = nullptr,
                 bool export_bounds = false);

    // kCallbackMipImprovingSolution: a new incumbent, postsolved to the
    // original space, with HiGHS's own objective for it.  That objective is
    // kept unchanged so the pooled value equals this worker's primal bound.
    void publish(const HighsCallbackOutput& out);

    // The hook to set on the worker's HiGHS: the pool's fast lane as the
    // cutoff, its version counter, and `pull`, which holds this side by
    // reference, so it must outlive the run.
    [[nodiscard]] HighsExternalExchange hook();

    // The hook's pull: copies into `x` the best pooled solution this worker
    // did not publish whose objective beats `primal_key`, the worker's
    // incumbent in minimisation form (+inf without one), by `kImportMargin`,
    // and its objective (model sense) into `objective`.  False for none.
    bool pull(double primal_key, std::vector<double>& x, double& objective);

    // The hook's bound calls, in original columns.  `export_bounds` hands
    // HiGHS's tightenings to the pool, dropping columns beyond the pool's
    // (HiGHS's original model can have more: a semi-continuous
    // reformulation); `pull_bounds` replaces the three vectors' contents
    // with what changed in the pool since this worker's last pull.
    void export_bounds(const std::vector<HighsInt>& cols, const std::vector<double>& lower,
                       const std::vector<double>& upper);
    void pull_bounds(std::vector<HighsInt>& cols, std::vector<double>& lower,
                     std::vector<double>& upper);

    // The counts once the run is over, with what HiGHS recorded in `hook`.
    [[nodiscard]] ExchangeCounts finish(const HighsExternalExchange& hook) const;

private:
    ExchangePool& pool_;
    const int worker_;
    const double sense_;
    std::uint64_t seen_ = 0;
    ExchangeCounts counts_;
    BoundPool* const bounds_;
    const bool export_bounds_;
    // This worker's reader state, and the one buffer both bound calls fill.
    BoundCursor cursor_;
    std::vector<BoundChange> changes_;
};

}  // namespace mip_concurrent
