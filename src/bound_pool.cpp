#include "bound_pool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <stdexcept>
#include <vector>

namespace mip_concurrent {

namespace {

int shard_size_for(std::size_t num_cols) {
    const auto shards = static_cast<std::size_t>(BoundPool::kShards);
    return static_cast<int>(std::max<std::size_t>(1, (num_cols + shards - 1) / shards));
}

}  // namespace

void lock_counted(std::mutex& mutex, std::atomic<std::uint64_t>& waits,
                  std::atomic<std::uint64_t>& blocked_ns) {
    if (mutex.try_lock()) {
        return;
    }
    waits.fetch_add(1, std::memory_order_relaxed);
    const auto start = std::chrono::steady_clock::now();
    mutex.lock();
    const auto waited = std::chrono::steady_clock::now() - start;
    blocked_ns.fetch_add(static_cast<std::uint64_t>(
                             std::chrono::duration_cast<std::chrono::nanoseconds>(waited).count()),
                         std::memory_order_relaxed);
}

BoundPool::BoundPool(std::span<const double> lower, std::span<const double> upper)
    : lower_(lower.begin(), lower.end()),
      upper_(upper.begin(), upper.end()),
      col_pos_(lower.size(), 0),
      shard_size_(shard_size_for(lower.size())) {
    if (lower.size() != upper.size()) {
        throw std::invalid_argument("BoundPool: lower and upper bounds differ in length");
    }
    for (Shard& shard : shards_) {
        shard.log.reserve(static_cast<std::size_t>(shard_size_));
    }
}

BoundPool::Counters& BoundPool::counters() {
    static std::atomic<std::size_t> next_thread{0};
    thread_local const std::size_t kThreadStripe =
        next_thread.fetch_add(1, std::memory_order_relaxed) % kStripes;
    return stats_[kThreadStripe];
}

void BoundPool::lock(Shard& shard, Counters& counters) {
    lock_counted(shard.mutex, counters.lock_waits, counters.blocked_ns);
    counters.shard_locks.fetch_add(1, std::memory_order_relaxed);
}

std::size_t BoundPool::publish(std::span<const BoundChange> changes) {
    const auto num_cols = static_cast<int>(lower_.size());
    if (std::ranges::any_of(
            changes, [num_cols](const BoundChange& c) { return c.col < 0 || c.col >= num_cols; })) {
        throw std::out_of_range("BoundPool::publish: column index out of range");
    }
    Counters& mine = counters();
    mine.publishes.fetch_add(1, std::memory_order_relaxed);

    // Sorted by column, so each shard's changes form one run and its lock is
    // taken once.  An unsorted batch is sorted in a per-thread scratch
    // vector, which keeps its capacity from one publish to the next.
    std::span<const BoundChange> sorted = changes;
    if (!std::ranges::is_sorted(changes, {}, &BoundChange::col)) {
        thread_local std::vector<BoundChange> scratch;
        scratch.assign(changes.begin(), changes.end());
        std::ranges::sort(scratch, {}, &BoundChange::col);
        sorted = scratch;
    }

    std::size_t tightened = 0;
    while (!sorted.empty()) {
        const int shard = shard_of(sorted.front().col);
        const auto run_end = std::ranges::find_if(
            sorted, [this, shard](const BoundChange& c) { return shard_of(c.col) != shard; });
        const auto run_length = static_cast<std::size_t>(run_end - sorted.begin());
        tightened += merge_run(sorted.first(run_length), mine);
        sorted = sorted.subspan(run_length);
    }
    if (tightened > 0) {
        mine.tightenings.fetch_add(tightened, std::memory_order_relaxed);
        // After every shard write of this publish, each under a lock now
        // released: a puller that acquires this count sees all of them.
        version_.value.fetch_add(1, std::memory_order_release);
    }
    return tightened;
}

std::size_t BoundPool::merge_run(std::span<const BoundChange> run, Counters& counters) {
    Shard& shard = shards_[static_cast<std::size_t>(shard_of(run.front().col))];
    lock(shard, counters);
    const std::scoped_lock guard(std::adopt_lock, shard.mutex);
    // A column listed twice is logged and counted once: its entry is then
    // already past the run's start.
    const std::uint64_t run_start = shard.log.size();
    std::size_t tightened = 0;
    for (const BoundChange& change : run) {
        const auto col = static_cast<std::size_t>(change.col);
        bool tighter = false;
        if (change.lower > lower_[col]) {
            lower_[col] = change.lower;
            tighter = true;
        }
        if (change.upper < upper_[col]) {
            upper_[col] = change.upper;
            tighter = true;
        }
        if (tighter && col_pos_[col] <= run_start) {
            shard.log.push_back(change.col);
            col_pos_[col] = shard.log.size();
            ++tightened;
        }
    }
    if (tightened > 0) {
        shard.version.store(shard.log.size(), std::memory_order_release);
    }
    return tightened;
}

bool BoundPool::pull(BoundCursor& cursor, std::vector<BoundChange>& out) {
    const std::uint64_t global = version_.value.load(std::memory_order_acquire);
    if (global == cursor.global_seen) {
        return false;
    }
    Counters& mine = counters();
    mine.pulls.fetch_add(1, std::memory_order_relaxed);
    cursor.shard_seen.resize(kShards, 0);

    const std::size_t before = out.size();
    const auto num_cols = static_cast<int>(lower_.size());
    for (std::size_t s = 0; s < shards_.size(); ++s) {
        Shard& shard = shards_[s];
        std::uint64_t& seen = cursor.shard_seen[s];
        if (shard.version.load(std::memory_order_acquire) <= seen) {
            continue;
        }
        lock(shard, mine);
        const std::scoped_lock guard(std::adopt_lock, shard.mutex);
        const std::uint64_t logged = shard.log.size();
        const int begin = static_cast<int>(s) * shard_size_;
        const int end = std::min(num_cols, begin + shard_size_);
        const auto emit = [&](int c) {
            const auto col = static_cast<std::size_t>(c);
            out.push_back({.col = c, .lower = lower_[col], .upper = upper_[col]});
        };
        if (logged - seen <= static_cast<std::uint64_t>(end - begin)) {
            for (std::uint64_t i = seen; i < logged; ++i) {
                const int c = shard.log[i];
                if (col_pos_[static_cast<std::size_t>(c)] == i + 1) {
                    emit(c);
                }
            }
        } else {
            for (int c = begin; c < end; ++c) {
                if (col_pos_[static_cast<std::size_t>(c)] > seen) {
                    emit(c);
                }
            }
        }
        seen = logged;
    }
    // The global version loaded at the start, not the current one: a publish
    // counted later is either already in a shard stamp above, and so not
    // handed out again, or picked up by the next pull.
    cursor.global_seen = global;
    const std::size_t appended = out.size() - before;
    mine.pulled.fetch_add(appended, std::memory_order_relaxed);
    return appended > 0;
}

BoundPool::Stats BoundPool::stats() const {
    constexpr auto kRelaxed = std::memory_order_relaxed;
    Stats total;
    std::uint64_t blocked_ns = 0;
    for (const Counters& c : stats_) {
        total.publishes += c.publishes.load(kRelaxed);
        total.tightenings += c.tightenings.load(kRelaxed);
        total.pulls += c.pulls.load(kRelaxed);
        total.pulled += c.pulled.load(kRelaxed);
        total.shard_locks += c.shard_locks.load(kRelaxed);
        total.lock_waits += c.lock_waits.load(kRelaxed);
        blocked_ns += c.blocked_ns.load(kRelaxed);
    }
    total.blocked_seconds = static_cast<double>(blocked_ns) * 1e-9;
    return total;
}

}  // namespace mip_concurrent
