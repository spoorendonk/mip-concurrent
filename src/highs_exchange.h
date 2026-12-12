#pragma once

// Worker-adapter side: one HiGHS worker's side of the solution exchange.
// Includes HiGHS, so only targets that link it may include this.

#include "bound_pool.h"
#include "exchange_pool.h"
#include "lp_data/HConst.h"
#include "lp_data/HighsCallback.h"
#include "race.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mip_concurrent {

// How an `ExchangeSide` exchanges (outside the class, so it can be a
// default argument of its constructor).
struct ExchangeOptions {
    // With `bounds`, the worker shares bounds through it, exporting only
    // if `export_bounds`, and continuous columns' only if
    // `continuous_bounds`; `bounds` must outlive the run.
    // `bound_strengthening` is the hook's
    // (`WorkerConfig::bound_strengthening`).
    BoundPool* bounds = nullptr;
    bool export_bounds = false;
    bool continuous_bounds = false;
    double bound_strengthening = 0.0;
    // Caps the pooled solutions one change of the pool's version offers;
    // 0 is no cap.
    std::size_t import_tries = 0;
    // Off, the hook carries neither the pool's version nor its best as a
    // cutoff, so HiGHS never polls the pool: the worker only publishes
    // to it, the record of a race without solution exchange (#68).
    bool reads_pool = true;
    // The hook's `repair_imports` (`WorkerConfig::repair_imports`).
    bool repair_imports = false;
};

// The `Incumbent::source` of an improving solution HiGHS reports: its log's
// letter, `kUnknownSource` where the log has none (a start solution).
char incumbent_source(const HighsCallbackOutput& out);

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
// LP unless `repair_imports`: a solution that does not map is dropped),
// then applies the fast lane as an objective cutoff, mirroring its own
// incumbent update without an incumbent (mip-concurrent #15, #16).  HiGHS
// counts what it adopted and what it dropped, and times both paths, in the
// hook; `finish` reads them.  A solution that does not map is reported
// through the hook's `rejected`, and HiGHS pulls the next one in the same
// poll: each version change offers every pooled solution that beats the
// incumbent, best first (the paper's "next best solution from the pool and
// so on", as SCIP's sync heuristic tries every new one; mip-concurrent #48,
// #70), or up to `import_tries`.  The side remembers what HiGHS refused, or
// imported only as repaired (#61), by publisher and objective, and never
// offers it again while pooled, even
// after a restart re-presolves the model into a space it might map into: a
// refusal is for the run, as in the paper.
// The counts are statistics, except `imported` and `cutoffs`, which tell the
// race that the worker searched under a bound the pool set.
//
// Bounds (Stage 4), with a bound pool: the same hook carries the pool's
// version counter and two calls, all in the original model's columns.
// HiGHS hands its tightened integer bounds, and with `continuous_bounds` its
// continuous ones, exactly, as SCIP shares them (mip-concurrent #43, #63),
// to `export_bounds` after setup,
// on entering its main loop and whenever its global domain changes there,
// and polls the version after setup and after each sync of its global
// domain, pulling and applying what changed (mip-concurrent #28, #29), each
// pulled bound only if it strengthens the worker's by SCIP's minimum
// (`bound_strengthening`, #63).
//
// What the pooled bounds keep (mip-concurrent #44): an optimal solution, unless the
// pool's best is optimal.  The dual worker exports, as SCIP's worker 0
// does: its strong dual reductions and symmetry handling keep at least one
// optimum of its domain, every other seat's reductions keep every optimum
// of its own (`confine_dual_reductions`), and cutoff-based ones keep every
// solution better than an incumbent the pool holds.  So every optimum the
// pool excludes, the dual worker's own reductions exclude too, and these
// keep one: by induction over the exports, an optimum in the dual worker's
// domain survives every pooled bound.  The argument needs exactly one seat
// with strong dual reductions or symmetry handling; two would each keep a
// different optimum.  `WorkerConfig::exports_bounds` off makes a worker
// import only, as the dual worker did before #44.  A worker below the
// race's feasibility tolerance never exports, since its propagation can cut
// off what is feasible at the race's.  Nor does a worker export once the
// pool has refused one of its solutions: its bounds rest on its own
// incumbent (the objective cutoff that derives them), which the race then
// does not hold.
//
// Thread confinement.  At one thread (`WorkerConfig::threads`) everything
// here runs on the worker's own thread, the MIP heuristics mip-heuristics
// injects included (HiGHS then runs their parallel `trySolution` inline).
// Above one (#118), in HiGHS v1.16.1 with this repository's patch:
// - The hook's calls (`pull`, `reject`, both bound calls) run on the
//   worker's thread alone.  HiGHS calls them from its main loop, its root
//   and the dives, and the patch skips every poll while HiGHS's parallel
//   lock is active (`parallelLockActive`), the one time its search workers
//   dive on other threads; outside it a single search runs inline.
// - `publish` (the improving-solution callback) runs on the worker's thread
//   or, during the root's mip-heuristics heuristics, on any thread of the
//   worker's pool.  HiGHS's parallel search workers never call it: they
//   buffer their solutions, which the main loop adds as incumbents on the
//   worker's thread.  The heuristics call `trySolution`, and so `publish`,
//   one at a time under mip-heuristics' incumbent lock, while the worker's
//   thread waits in their `parallel::for_each` (or runs one of them), so no
//   hook call overlaps a `publish`, and the for_each's join orders every
//   `publish` before the worker's thread reads `counts_` again.  `publish`
//   writes only its own counts, read on the worker's thread by
//   `export_bounds` and `finish`.
// - HiGHS skips its interrupt callback under the parallel lock as well, and
//   asks for user solutions only in its main loop and at the root.
// Nothing here is shared beyond that; the pool is.
class ExchangeSide {
public:
    ExchangeSide(ExchangePool& pool, int worker, ObjSense sense,
                 const ExchangeOptions& options = {});

    // kCallbackMipImprovingSolution: a new incumbent, postsolved to the
    // original space, with HiGHS's own objective for it.  That objective is
    // kept unchanged so the pooled value equals this worker's primal bound.
    void publish(const HighsCallbackOutput& out);

    // The hook to set on the worker's HiGHS: the pool's fast lane as the
    // cutoff, its version counter, and `pull`, which holds this side by
    // reference, so it must outlive the run.
    [[nodiscard]] HighsExternalExchange hook();

    // The hook's pull: copies into `x` the next pooled solution this worker
    // neither published nor refused whose objective beats `primal_key`, the
    // worker's incumbent in minimisation form (+inf without one), by
    // `kImportMargin`, and its objective (model sense) into `objective`.
    // The offers are taken from the pool, best first, when its version has
    // changed since the last pull; false once they run out.
    bool pull(double primal_key, std::vector<double>& x, double& objective);

    // The hook's `rejected`: HiGHS did not import the solution `pull` last
    // returned (it did not map into HiGHS's space, or no longer beat its
    // incumbent, which then never improves past it), so it is not offered
    // again.
    void reject();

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
    const std::size_t import_tries_;
    std::uint64_t seen_ = 0;
    // The current offers, the next one to hand out, and what HiGHS refused.
    // The offers share their solutions with the pool, so evicted ones, at
    // most the pool's capacity, stay alive until the next pull replaces them.
    std::vector<ExchangePool::PooledEntry> offers_;
    std::size_t next_offer_ = 0;
    std::vector<ExchangePool::RefusedEntry> refused_;
    ExchangeCounts counts_;
    BoundPool* const bounds_;
    const bool export_bounds_;
    const bool continuous_bounds_;
    const double bound_strengthening_;
    const bool reads_pool_;
    const bool repair_imports_;
    // This worker's reader state, and the one buffer both bound calls fill.
    BoundCursor cursor_;
    std::vector<BoundChange> changes_;
};

}  // namespace mip_concurrent
