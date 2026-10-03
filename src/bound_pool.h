#pragma once

// The bound pool: globally valid variable bounds every worker publishes to
// and imports from, over the original model's columns (CLAUDE.md,
// Boundaries).  The layout is Race, Exchange, Improve's (Mexi & Rehfeldt,
// arXiv:2609.05954, §3.2).  Engine-free, like the race.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

namespace mip_concurrent {

// One column's bounds, by original-space column index.
struct BoundChange {
    int col = 0;
    double lower = 0.0;
    double upper = 0.0;
};

// One reader's position in the pool, owned by that reader and never shared.
// A default-constructed cursor sees everything: a full recovery pull, e.g.
// for a worker that restarts.
struct BoundCursor {
    std::uint64_t global_seen = 0;
    std::vector<std::uint64_t> shard_seen;  // sized by the pool on first pull
};

// Locks `mutex`.  When it is already held, adds one to `waits` and the
// nanoseconds spent waiting for it to `blocked_ns`, both relaxed: they are
// statistics, read once the writers are done or as a snapshot.  `waits` is
// counted before the wait begins, so a thread that observes it has seen the
// caller find the lock held.  An uncontended lock costs one `try_lock` and
// no clock read.
void lock_counted(std::mutex& mutex, std::atomic<std::uint64_t>& waits,
                  std::atomic<std::uint64_t>& blocked_ns);

// The bound pool.  No coordinator thread: each operation runs on the
// calling worker's thread.  The pool is owned by the driver and outlives
// every worker thread.
//
// Bounds only ever tighten: a publish merges each column's lower bound by
// max and its upper bound by min, in place.  The original model's bounds are
// the starting point and are never handed out as changes.  The pool does
// not judge a merge: a column whose lower bound passes its upper bound is
// stored and handed out as is, for the importer to treat as infeasibility.
//
// Shared state:
//
// - `lower_`, `upper_`, `col_version_`: three contiguous arrays over the
//   columns.  The columns are cut into `kShards` contiguous ranges; each
//   range's slots are written and read only under its shard's mutex.
//   `col_version_[c]` is the shard version at which column c last got
//   tighter, 0 if never.
// - `shards_[s].version`: the number of publishes that tightened a column of
//   shard s.  Written under the shard's mutex (release) by publishers, read
//   by pullers without the lock (acquire) to skip a shard they have seen and
//   again under it to stamp their cursor.
// - `version_`, the global counter and the lock-free fast path: bumped
//   (fetch_add, release) once per publish that tightened anything, after
//   every shard it touched is unlocked; loaded (acquire) by every puller.  A
//   puller that loads version g sees every shard write counted in g, so
//   finding its last-seen value means nothing it has not pulled is visible,
//   and skipping the shards is safe.  A publish already in a shard but not
//   yet counted is picked up by the next pull, or by this one if it reaches
//   that shard after the write, and then not again, because the shard stamp
//   in the cursor already covers it.
// - `stats_`: relaxed counters, bumped by publishers and by pulls past the
//   fast path, never by the fast path itself.  On cache lines of their own,
//   away from `version_`, so counting does not slow the poll.
class BoundPool {
public:
    static constexpr int kShards = 32;

    // The original model's bounds, one entry per column in each span.
    // Throws `std::invalid_argument` when the spans differ in length.
    BoundPool(std::span<const double> lower, std::span<const double> upper);

    BoundPool(const BoundPool&) = delete;
    BoundPool& operator=(const BoundPool&) = delete;
    BoundPool(BoundPool&&) = delete;
    BoundPool& operator=(BoundPool&&) = delete;

    // Monotone merge: per column, lower = max and upper = min.  Returns how
    // many distinct columns got strictly tighter.  Each shard is locked once
    // per call.  Any number of threads may publish at once.  Throws
    // `std::out_of_range`, with the pool untouched, when a column index is
    // outside [0, num_cols()).
    std::size_t publish(std::span<const BoundChange> changes);

    // Appends to `out` the current bounds of every column that got tighter
    // since `cursor`, each column at most once, and advances `cursor`.
    // Returns whether it appended anything.  Returns false without touching
    // a lock, a counter or `cursor` when the global version still equals
    // `cursor.global_seen`: one acquire load.  Only shards whose version
    // moved past the cursor's are locked, and only their newer columns read.
    bool pull(BoundCursor& cursor, std::vector<BoundChange>& out);

    // The global counter, for a poll that must be one acquire load (HiGHS's
    // exchange hook); 0 until the first tightening.
    [[nodiscard]] const std::atomic<std::uint64_t>& version_atomic() const { return version_; }

    [[nodiscard]] std::size_t num_cols() const { return lower_.size(); }

    // A snapshot of the counters, each read relaxed: exact once every
    // thread using the pool has stopped, approximate while they run.
    struct Stats {
        std::uint64_t publishes = 0;    // publish calls
        std::uint64_t tightenings = 0;  // columns made tighter, over all publishes
        std::uint64_t pulls = 0;        // pull calls past the fast path
        std::uint64_t pulled = 0;       // bound changes handed out by pulls
        std::uint64_t shard_locks = 0;  // shard mutex acquisitions, publish and pull
        std::uint64_t lock_waits = 0;   // of those, ones that found the mutex held
        double blocked_seconds = 0.0;   // time spent waiting in those
    };
    [[nodiscard]] Stats stats() const;

private:
    // Each shard, the counters and the global version on cache lines of
    // their own, so the fast path's load shares no line with a writer.
    // Writers on different shards still share the counters' line.
    static constexpr std::size_t kCacheLine = 64;

    struct alignas(kCacheLine) Shard {
        std::mutex mutex;
        std::atomic<std::uint64_t> version{0};
    };

    struct alignas(kCacheLine) Counters {
        std::atomic<std::uint64_t> publishes{0};
        std::atomic<std::uint64_t> tightenings{0};
        std::atomic<std::uint64_t> pulls{0};
        std::atomic<std::uint64_t> pulled{0};
        std::atomic<std::uint64_t> shard_locks{0};
        std::atomic<std::uint64_t> lock_waits{0};
        std::atomic<std::uint64_t> blocked_ns{0};
    };

    [[nodiscard]] int shard_of(int col) const { return col / shard_size_; }
    void lock(Shard& shard);
    // Merges `run`, every change of one shard, under that shard's lock;
    // returns how many distinct columns got tighter.
    std::size_t merge_run(std::span<const BoundChange> run);

    // `version_` first: its line holds otherwise only the members below
    // that never change after construction, and the counters and shards,
    // aligned, start lines of their own.
    alignas(kCacheLine) std::atomic<std::uint64_t> version_{0};
    std::vector<double> lower_;
    std::vector<double> upper_;
    std::vector<std::uint64_t> col_version_;
    int shard_size_;
    Counters stats_;
    std::array<Shard, kShards> shards_;

    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
};

}  // namespace mip_concurrent
