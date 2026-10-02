#pragma once

// Worker-adapter side: one HiGHS worker's side of the solution exchange.
// Includes HiGHS, so only targets that link it may include this.

#include "exchange_pool.h"
#include "lp_data/HConst.h"
#include "lp_data/HighsCallback.h"
#include "race.h"

#include <cstdint>
#include <optional>

namespace mip_concurrent {

// How much a pooled solution must beat a worker's primal bound by, relative
// to max(1, |bound|), before the worker imports it.  HiGHS recomputes an
// imported solution's objective in its own arithmetic, so the bound it then
// reports can sit an ulp or so above the pooled objective; a strict
// comparison would offer the same solution again at every later version
// change, and HiGHS would refuse it every time.  1e-9 is the margin
// mip-heuristics' `SolutionPool` itself counts an improvement by
// (`kImprovementObjMargin`), far below any gap tolerance.
inline constexpr double kImportMargin = 1e-9;

// One worker's side of the solution exchange, driven from HiGHS's callbacks.
//
// Thread confinement: a worker runs HiGHS with threads=1, so every callback
// runs on the worker's own thread, the MIP heuristics mip-heuristics injects
// included (with one thread, HiGHS runs their parallel `trySolution` inline).
// Nothing here is shared; the pool is.  A worker with threads > 1 would break
// this, which is one reason `threads` is refused in configs.
//
// HiGHS says nothing about what it did with a supplied solution: it checks
// it against the original model and adds it only if it improves the
// incumbent, silently either way.  So a supplied solution is held as pending
// and settled against the primal bound the next callback reports, or the
// final one: accepted if the bound has reached its objective, rejected
// otherwise.  A solution the worker found itself in between that is at least
// as good settles it as accepted too.  A refused solution is offered again
// whenever the pool's version changes, since the pool keeps no record of who
// refused what, and each offer counts.  The counts are statistics; nothing
// depends on them.
//
// HiGHS screens a supplied solution against its upper bound z, which is in
// reduced minimisation form.  Unpatched v1.15.1 compares the solution's
// original-space objective p there, so once a worker has an incumbent an
// improving import can be dropped; this repository's HiGHS patch screens
// s*p - f1 instead (s the sense, f1 the reduced model's offset), as HiGHS's
// MIP-start path does (mip-concurrent #32).  An import that beats the
// incumbent therefore lands at any offset and sense.
class ExchangeSide {
public:
    ExchangeSide(ExchangePool& pool, int worker, ObjSense sense);

    // The worker's callback hands every MIP callback here.  The three this
    // worker starts all carry the current primal bound: the interrupt only
    // settles a pending import with it; a new incumbent is published and a
    // user-solution query supplied, each settling first.
    void on_callback(int callback_type, const HighsCallbackOutput& out, HighsCallbackInput& in);

    // kCallbackMipImprovingSolution: a new incumbent, postsolved to the
    // original space, with HiGHS's own objective for it.  That objective is
    // kept unchanged so the pooled value equals this worker's primal bound.
    void publish(const HighsCallbackOutput& out);

    // kCallbackMipUserSolution: supply the best pooled solution this worker
    // did not publish and that beats its primal bound by `kImportMargin`,
    // straight into HiGHS's input buffer.
    void supply(const HighsCallbackOutput& out, HighsCallbackInput& in);

    // Settles a pending supply against a primal bound HiGHS reported after
    // it (see the class comment).  Every MIP callback calls this.
    void settle(double primal_bound);

    // The counts, once the run is over: settles a still-pending supply
    // against the run's final primal bound first, so it is the one way to
    // read them.
    [[nodiscard]] ExchangeCounts finish(double final_primal_bound);

private:
    ExchangePool& pool_;
    const int worker_;
    const double sense_;
    std::uint64_t seen_ = 0;
    std::optional<double> pending_;
    ExchangeCounts counts_;
};

}  // namespace mip_concurrent
