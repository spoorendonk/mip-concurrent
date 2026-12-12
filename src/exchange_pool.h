#pragma once

#include "api.h"
#include "original_model.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <vector>

// mip-heuristics' core types, held behind a pointer so this header, and
// every target including it, stays free of the HiGHS headers they include.
class SolutionPool;
class Xoshiro256PlusPlus;

namespace mip_concurrent {

class IncumbentTrace;

// How much an objective must beat another by, relative to max(1, |other|),
// to count as better rather than the same solution's objective computed in
// another arithmetic.  A worker recomputes a solution's objective in its own
// arithmetic (HiGHS in its presolved space, a heuristic incrementally), so
// the same solution comes back an ulp or so off.  Every comparison of a new
// objective with a shared one takes it: a worker importing a pooled
// solution, a heuristic or LNS worker publishing, the pool counting a new
// best, the board checking a dual bound against one and the incumbent trace.
// 1e-9 is the margin
// mip-heuristics' `SolutionPool` itself counts an improvement by
// (`kImprovementObjMargin`), far below any usual relative gap.  Relative, so
// it hides an improvement smaller than 1e-9 of the objective, offset
// included: at an objective of 1e10, one of 10.  That can exceed an absolute
// gap (9e-3 against 1e-6 on bell5), so the board's check of a dual bound
// needs the margin beside the gaps' slack.
inline constexpr double kImportMargin = 1e-9;

// `key`, an objective in minimisation form, less the margin: what another
// objective must lie below to beat `key` rather than be `key` found again.
// +inf stays +inf, which any finite objective beats; the margin would make
// it inf - inf, a NaN no objective compares below.
inline double tightened(double key) {
    return std::isfinite(key) ? key - (kImportMargin * std::max(1.0, std::abs(key))) : key;
}

// A pooled solution: immutable once published, shared by the pool and
// every reader holding it, so a reader copies a pointer under the pool lock
// and reads the vector outside it, and an evicted entry stays valid for as
// long as a reader holds it.
using SharedSolution = std::shared_ptr<const std::vector<double>>;

// What one publish did.
enum class PublishResult {
    kInvalid,      // failed the publisher-side check; the pool is untouched
    kNotAdmitted,  // feasible, but the pool's admission policy refused it
    kAccepted,     // admitted, without improving the best objective
    kNewBest,      // admitted, and improved the best by more than `kImportMargin`
};

// Lowers `target` to `value` unless it already holds a value at most as
// large, and says whether this call lowered it.  A compare-exchange loop, so
// `target` only ever decreases however many threads call this at once: a
// plain load-compare-store could store a stale, larger value over a smaller
// one another thread stored in between.  Release on success, so a reader
// that acquires the new value sees what the caller wrote before the call.
inline bool lower_to(std::atomic<double>& target, double value) {
    double current = target.load(std::memory_order_relaxed);
    while (value < current) {
        if (target.compare_exchange_weak(current, value, std::memory_order_release,
                                         std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

// The solution pool every worker publishes to and imports from, in the
// original model's space (CLAUDE.md, Boundaries).  No coordinator thread:
// each operation runs on the calling worker's thread.
//
// Three pieces of shared state; the pool object is owned by the driver and
// outlives every worker thread.
//
// - `pool_`, mip-heuristics' `SolutionPool`: top-K entries, diversity-aware
//   admission and the `get_restart` crossovers.  Its own spin lock covers
//   its entries, taken here only for a pointer insert or a pointer
//   snapshot; nothing here holds it across the feasibility check, the
//   vector's construction or a read of a pooled vector.
//   It ranks lower as better, so it is keyed on `key()`, the minimisation
//   form of the objective, and each entry's `source` is the publishing
//   worker's id rather than a HiGHS solution-source tag.  Its entries are
//   `SharedSolution`s: the publisher builds one outside the lock and the
//   lock covers a pointer insert; a reader copies pointers under the lock
//   (`entry_refs`) and reads the vectors outside it.
// - `best_key_`, the fast lane: the lowest key ever admitted, +inf until
//   the first.  Written by every publisher through `lower_to`, which only
//   ever lowers it, so it is monotone whatever order concurrent publishes
//   land in; read by anyone.  Release on a successful exchange,
//   acquire on load: a reader that sees a key and then locks the pool finds
//   an entry at least that good, since the entry was inserted before the
//   exchange and the pool never evicts its best entry for a worse one.
// - `version_`, the change hint: bumped once per admitted publish, after
//   the insertion and the fast-lane update.  Written by every publisher
//   (fetch_add, release), read by every consumer (acquire).  A consumer
//   that sees version v sees every insertion and fast-lane update counted
//   in v, so comparing it with a last-seen value is enough to skip the
//   pool when nothing changed.  It is a hint, not a snapshot: the pool may
//   already hold later publishes by the time the consumer takes its lock.
//
// Both atomics are lock-free (asserted below), so the fast lane and the
// version check never block on a publisher holding the pool lock.
//
// With a trace, the publisher whose publish the pool counts a new best
// records it there (see `IncumbentTrace` for its synchronisation), so the
// trace holds every improvement of the pool's best by more than
// `kImportMargin`, each a checked solution.
class ExchangePool {
public:
    // `model` must outlive the pool; it is read concurrently by every
    // publisher and never written.  `capacity` is the number of entries
    // kept (mip-heuristics' own heuristics use its `kPoolCapacity`, 10).
    // Throws `std::invalid_argument` on an inconsistent model or a capacity
    // below 1.  `trace`, when given, must outlive the pool.
    ExchangePool(const OriginalModel& model, int capacity, IncumbentTrace* trace = nullptr);
    ~ExchangePool();

    ExchangePool(const ExchangePool&) = delete;
    ExchangePool& operator=(const ExchangePool&) = delete;
    ExchangePool(ExchangePool&&) = delete;
    ExchangePool& operator=(ExchangePool&&) = delete;

    // Publish a solution.  No vector enters the pool unchecked: `x` is
    // checked against the original model on the calling thread, outside the
    // pool lock, and refused as `kInvalid` when it fails.  `worker` is the
    // publisher's id, which `pull` skips for that worker.
    //
    // The first form computes the objective from the model: heuristic
    // workers.  The second keeps the caller's `objective`, in the model's
    // sense with its offset: HiGHS's `kCallbackMipImprovingSolution` hands
    // over a postsolved solution and its original-space objective, and
    // keeping that number makes the pooled objective identical to the
    // primal bound the worker reports, which `pull` compares against.  The
    // solution is still checked, because HiGHS reports one path unchecked:
    // when presolve solves the model, `HighsMipSolver::run` reports the
    // postsolved point through that callback without a feasibility guard.
    // The caller's objective must also agree with the one the check
    // computes, within 1e-6 relative to max(1, |objective|): one given in
    // the wrong sense or without the offset would mis-rank the pool, so it
    // is refused as `kInvalid` rather than pooled.
    //
    // `source` is what found it (`Incumbent::source`), for the trace alone.
    [[nodiscard]] PublishResult publish(int worker, const std::vector<double>& x,
                                        char source = kUnknownSource);
    [[nodiscard]] PublishResult publish(int worker, const std::vector<double>& x, double objective,
                                        char source = kUnknownSource);

    // The model every solution is checked against; read-only, so any thread
    // may read it.
    [[nodiscard]] const OriginalModel& model() const { return model_; }

    // The number of entries kept, fixed at construction.
    [[nodiscard]] int capacity() const { return capacity_; }

    // The change hint, 0 before the first admitted publish.
    [[nodiscard]] std::uint64_t version() const { return version_.load(std::memory_order_acquire); }

    // The best objective admitted so far, in the model's sense with its
    // offset: +inf when minimising and -inf when maximising while the pool
    // is empty, as HiGHS reports a primal bound with no incumbent.
    [[nodiscard]] double best_objective() const {
        return from_key(best_key_.load(std::memory_order_acquire));
    }

    // The fast lane and the change hint themselves, read-only, for a
    // consumer that polls them where even a call is too much: HiGHS's
    // external exchange hook loads both, acquiring, after every node.  The
    // fast lane is in minimisation form, sense * objective, offset
    // included, +inf while the pool is empty.
    [[nodiscard]] const std::atomic<double>& best_key_atomic() const { return best_key_; }
    [[nodiscard]] const std::atomic<std::uint64_t>& version_atomic() const { return version_; }

    // A pooled entry: its objective (model sense), the worker that published
    // it, and the solution, shared rather than copied.
    struct PooledEntry {
        double objective = 0.0;
        int worker = 0;
        SharedSolution solution;
    };
    // A pooled entry a consumer refused, by its publisher and objective (model
    // sense), which an entry keeps while pooled.  Entries of one worker with
    // the same objective are refused together.
    struct RefusedEntry {
        int worker = 0;
        double objective = 0.0;
    };

    // The pull a consumer runs when it can take a solution, e.g. from HiGHS's
    // external exchange hook.  `seen` is the version the caller last
    // pulled at.  Returns false, touching neither the pool lock nor `out`,
    // when the version still equals `seen`.  Otherwise advances `seen`,
    // replaces `out`'s contents with up to `max` entries, best first, that
    // `worker` did not publish, that are not in `refused` and whose objective
    // strictly beats `primal_bound` (model sense), and returns true.  The
    // pool lock is not taken when the fast lane does not beat
    // `primal_bound`; otherwise it covers a pointer snapshot of the
    // entries, and no solution is copied: the caller reads the one it takes.
    //
    // `refused` is the caller's: entries it took and could not use.  Those no
    // longer pooled are dropped from it, so it never outgrows the pool; all
    // of them when the fast lane does not beat `primal_bound`, since none can
    // beat it again.
    //
    // Advancing `seen` past entries that did not beat the bound, and dropping
    // refused ones that did not, assumes the caller's bound never gets worse,
    // which holds for a branch-and-bound worker.  A worker whose bound can
    // get worse, such as a heuristic that restarts from scratch, resets
    // `seen` to 0 and clears `refused` when it does.
    bool pull(int worker, std::uint64_t& seen, double primal_bound,
              std::vector<RefusedEntry>& refused, std::size_t max, std::vector<PooledEntry>& out);

    // The best entry's solution, by pointer; null while the pool is empty.
    [[nodiscard]] SharedSolution best_solution() const;

    // Restart material, as `SolutionPool`'s: a crossover of pooled entries,
    // or a copy of one drawn towards the better ones.  False, with `out`
    // untouched, while the pool is empty.
    bool get_restart(Xoshiro256PlusPlus& rng, std::vector<double>& out);

    // Crossover parents for the LNS worker: two pooled entries published by
    // different workers, `a` ranked better than `b`.  False, with both
    // untouched, when the pool holds no two entries from different workers.
    //
    // The draw is SCIP ALNS's (`varFixingsCrossover`, heur_alns.c, scipopt/
    // scip commit a01de2cf, line 3086), biased towards better entries: with
    // the entries ranked best first, `b` uniformly from ranks [1, n), then
    // `a` uniformly from the ranks above `b`.  Restricted here to pairs from
    // different workers: `b` is drawn from the ranks that have an entry of
    // another worker above them, `a` from those entries.
    //
    // It copies the entries' pointers under the pool lock, draws on their
    // ranks and sources, and copies no solution: the caller reads the two
    // it gets.
    bool crossover_pair(std::mt19937_64& rng, SharedSolution& a, SharedSolution& b) const;

    // The best entry with its objective (model sense) and the worker that
    // published it; nullopt while the pool is empty.
    [[nodiscard]] std::optional<PooledEntry> best_entry() const;

    // The root LP solution (#75; an extension beyond the paper, for the LNS
    // worker's LP-informed neighbourhoods): one HiGHS seat's root LP
    // relaxation solution after root separation, in the original model's
    // columns, written once per race.  `publish_root_lp` stores `x` and the
    // time unless a solution is already stored or `x` does not have one
    // value per column, and says whether it stored them.  `root_lp` is null
    // until then and never changes after; `root_lp_time` is when it was
    // stored.  Neither blocks.
    bool publish_root_lp(std::vector<double> x);
    [[nodiscard]] const std::vector<double>* root_lp() const;
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> root_lp_time() const;

private:
    // Minimisation form of an original-space objective, and back.
    [[nodiscard]] double key(double objective) const { return sense_ * objective; }
    [[nodiscard]] double from_key(double key) const { return sense_ * key; }

    PublishResult insert(int worker, double objective, const std::vector<double>& x, char source);

    const OriginalModel& model_;
    const double sense_;
    const int capacity_;
    const std::unique_ptr<SolutionPool> pool_;
    IncumbentTrace* const trace_;
    std::atomic<double> best_key_;
    std::atomic<std::uint64_t> version_{0};
    // The root LP slot: `root_lp_state_` is kEmpty until a publisher's
    // compare-exchange (relaxed) claims it as kWriting; that publisher alone
    // writes `root_lp_` and `root_lp_at_`, then stores kReady, releasing.  A
    // reader that loads kReady, acquiring, sees both, which nobody writes
    // again; any other state reads as empty.
    enum class RootLpState : std::uint8_t { kEmpty, kWriting, kReady };
    std::atomic<RootLpState> root_lp_state_{RootLpState::kEmpty};
    std::vector<double> root_lp_;
    std::chrono::steady_clock::time_point root_lp_at_;

    static_assert(std::atomic<double>::is_always_lock_free);
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
};

}  // namespace mip_concurrent
