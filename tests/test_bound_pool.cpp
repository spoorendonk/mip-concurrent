// The bound pool's mechanism: the monotone merge, the versions a pull skips
// on, the fast path and recovery, single-threaded first and then under
// concurrent writers and readers.  The concurrent cases bound their work by
// counts and assert orderings and counts, never timings; Catch2's
// assertions are not thread-safe, so the threads only record and the main
// thread asserts after joining.

#include "bound_pool.h"

#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <latch>
#include <limits>
#include <mutex>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using mip_concurrent::BoundChange;
using mip_concurrent::BoundCursor;
using mip_concurrent::BoundPool;

constexpr double kInf = std::numeric_limits<double>::infinity();

// A fixed seed, taken as a parameter so bugprone-random-generator-seed,
// armed against predictable seeds in production code, does not read the
// test's intended determinism as a finding.
std::mt19937_64 seeded(std::uint64_t seed) {
    return std::mt19937_64(seed);
}

// `n` columns in [0, 1000].
BoundPool box(std::size_t n) {
    const std::vector<double> lower(n, 0.0);
    const std::vector<double> upper(n, 1000.0);
    return {lower, upper};
}

std::vector<BoundChange> pull_all(BoundPool& pool, BoundCursor& cursor) {
    std::vector<BoundChange> out;
    static_cast<void>(pool.pull(cursor, out));
    return out;
}

std::vector<int> cols_of(const std::vector<BoundChange>& changes) {
    std::vector<int> cols;
    cols.reserve(changes.size());
    for (const BoundChange& c : changes) {
        cols.push_back(c.col);
    }
    std::ranges::sort(cols);
    return cols;
}

}  // namespace

TEST_CASE("bound pool merges monotonically", "[bound_pool]") {
    BoundPool pool = box(100);
    CHECK(pool.num_cols() == 100);
    CHECK(pool.version_atomic().load() == 0);

    // Lower by max, upper by min; a change looser on both sides is ignored.
    CHECK(pool.publish(std::vector<BoundChange>{{.col = 3, .lower = 2.0, .upper = 9.0}}) == 1);
    CHECK(pool.publish(std::vector<BoundChange>{{.col = 3, .lower = 1.0, .upper = 10.0}}) == 0);
    CHECK(pool.version_atomic().load() == 1);
    CHECK(pool.publish(std::vector<BoundChange>{{.col = 3, .lower = 1.0, .upper = 8.0}}) == 1);
    CHECK(pool.version_atomic().load() == 2);

    BoundCursor cursor;
    const std::vector<BoundChange> got = pull_all(pool, cursor);
    REQUIRE(got.size() == 1);
    CHECK(got[0].col == 3);
    CHECK(got[0].lower == 2.0);
    CHECK(got[0].upper == 8.0);

    // The original bounds are the starting point: equal is not tighter.
    CHECK(pool.publish(std::vector<BoundChange>{{.col = 4, .lower = 0.0, .upper = 1000.0}}) == 0);

    // A column listed twice in one publish counts once, and keeps the
    // tightest of both; an unsorted batch merges like a sorted one.
    CHECK(pool.publish(std::vector<BoundChange>{{.col = 90, .lower = 5.0, .upper = kInf},
                                                {.col = 7, .lower = 1.0, .upper = 999.0},
                                                {.col = 90, .lower = 4.0, .upper = 50.0}}) == 2);
    const std::vector<BoundChange> next = pull_all(pool, cursor);
    REQUIRE(cols_of(next) == std::vector<int>{7, 90});
    for (const BoundChange& c : next) {
        if (c.col == 90) {
            CHECK(c.lower == 5.0);
            CHECK(c.upper == 50.0);
        }
    }

    const BoundPool::Stats stats = pool.stats();
    CHECK(stats.publishes == 5);
    CHECK(stats.tightenings == 4);
    CHECK(stats.pulled == 3);
    CHECK(stats.lock_waits == 0);
    CHECK(stats.blocked_seconds == 0.0);
}

TEST_CASE("bound pool refuses a bad publish untouched", "[bound_pool]") {
    const std::vector<double> lower(3, 0.0);
    const std::vector<double> upper(2, 1.0);
    CHECK_THROWS_AS(BoundPool(lower, upper), std::invalid_argument);

    BoundPool pool = box(5);
    CHECK_THROWS_AS(pool.publish(std::vector<BoundChange>{{.col = 1, .lower = 1.0, .upper = 2.0},
                                                          {.col = 5, .lower = 1.0, .upper = 2.0}}),
                    std::out_of_range);
    CHECK_THROWS_AS(pool.publish(std::vector<BoundChange>{{.col = -1, .lower = 1.0, .upper = 2.0}}),
                    std::out_of_range);
    CHECK(pool.version_atomic().load() == 0);
    BoundCursor cursor;
    CHECK(pull_all(pool, cursor).empty());
}

TEST_CASE("bound pool fast path and shard skipping", "[bound_pool]") {
    // 64 columns: two per shard.
    BoundPool pool = box(64);
    BoundCursor cursor;

    // Nothing published: a fresh cursor takes the fast path.
    std::vector<BoundChange> out;
    CHECK_FALSE(pool.pull(cursor, out));
    CHECK(pool.stats().pulls == 0);
    CHECK(cursor.shard_seen.empty());

    REQUIRE(pool.publish(std::vector<BoundChange>{{.col = 10, .lower = 1.0, .upper = 1000.0},
                                                  {.col = 40, .lower = 1.0, .upper = 1000.0}}) ==
            2);
    const std::uint64_t locks_after_publish = pool.stats().shard_locks;
    CHECK(locks_after_publish == 2);  // one per shard touched

    // A pull locks only the two shards that moved.
    CHECK(pool.pull(cursor, out));
    CHECK(cols_of(out) == std::vector<int>{10, 40});
    CHECK(pool.stats().shard_locks == locks_after_publish + 2);
    CHECK(cursor.global_seen == pool.version_atomic().load());

    // Caught up: no lock, no counter, no cursor change.
    const BoundPool::Stats before = pool.stats();
    const BoundCursor snapshot = cursor;
    out.clear();
    for (int i = 0; i < 100; ++i) {
        CHECK_FALSE(pool.pull(cursor, out));
    }
    CHECK(out.empty());
    CHECK(pool.stats().shard_locks == before.shard_locks);
    CHECK(pool.stats().pulls == before.pulls);
    CHECK(cursor.global_seen == snapshot.global_seen);
    CHECK(cursor.shard_seen == snapshot.shard_seen);

    // One more change in shard 5 (columns 10 and 11): one shard locked, and
    // only the newer column of it read.
    REQUIRE(pool.publish(std::vector<BoundChange>{{.col = 11, .lower = 2.0, .upper = 1000.0}}) ==
            1);
    const std::uint64_t locks = pool.stats().shard_locks;
    CHECK(pool.pull(cursor, out));
    CHECK(cols_of(out) == std::vector<int>{11});
    CHECK(pool.stats().shard_locks == locks + 1);
}

TEST_CASE("bound pool hands each column once per pull, latest value", "[bound_pool]") {
    BoundPool pool = box(10);
    BoundCursor cursor;
    for (int round = 1; round <= 5; ++round) {
        REQUIRE(pool.publish(std::vector<BoundChange>{
                    {.col = 2, .lower = static_cast<double>(round), .upper = 1000.0}}) == 1);
    }
    const std::vector<BoundChange> got = pull_all(pool, cursor);
    REQUIRE(got.size() == 1);
    CHECK(got[0].lower == 5.0);
    CHECK(pull_all(pool, cursor).empty());
}

TEST_CASE("bound pool pulls from the shard log, or its columns when fewer", "[bound_pool]") {
    // 3200 columns: 100 per shard, so a few entries are read from the log.
    BoundPool pool = box(3200);
    BoundCursor cursor;
    BoundCursor late;
    const auto tighten = [&pool](int col, double lower) {
        REQUIRE(pool.publish(
                    std::vector<BoundChange>{{.col = col, .lower = lower, .upper = 1000.0}}) == 1);
    };
    tighten(5, 1.0);
    tighten(7, 1.0);
    tighten(5, 2.0);
    tighten(250, 1.0);
    tighten(5, 3.0);
    std::vector<BoundChange> got = pull_all(pool, cursor);
    CHECK(cols_of(got) == std::vector<int>{5, 7, 250});
    for (const BoundChange& c : got) {
        CHECK(c.lower == (c.col == 5 ? 3.0 : 1.0));
    }

    // From the middle of a shard's log: only what came after.
    tighten(7, 2.0);
    tighten(5, 4.0);
    tighten(7, 3.0);
    got = pull_all(pool, cursor);
    CHECK(cols_of(got) == std::vector<int>{5, 7});
    for (const BoundChange& c : got) {
        CHECK(c.lower == (c.col == 5 ? 4.0 : 3.0));
    }

    // A log longer than its shard is read by column instead, with the same
    // result: every column once, at its latest bounds.
    for (int round = 1; round <= 150; ++round) {
        tighten(9, 10.0 + round);
    }
    got = pull_all(pool, cursor);
    REQUIRE(cols_of(got) == std::vector<int>{9});
    CHECK(got[0].lower == 160.0);
    got = pull_all(pool, late);
    CHECK(cols_of(got) == std::vector<int>{5, 7, 9, 250});
    CHECK(pull_all(pool, cursor).empty());
    CHECK(pull_all(pool, late).empty());
}

TEST_CASE("bound pool recovers everything with a fresh cursor", "[bound_pool]") {
    BoundPool pool = box(200);
    BoundCursor old_cursor;
    std::vector<int> expected;
    for (int c = 0; c < 200; c += 7) {
        REQUIRE(pool.publish(
                    std::vector<BoundChange>{{.col = c, .lower = 1.0, .upper = 1000.0 - c}}) == 1);
        expected.push_back(c);
        static_cast<void>(pull_all(pool, old_cursor));
    }
    CHECK(pull_all(pool, old_cursor).empty());

    // A worker that restarts drops its cursor: one pull returns every
    // changed column at its current bounds, and nothing unchanged.
    BoundCursor fresh;
    const std::vector<BoundChange> all = pull_all(pool, fresh);
    CHECK(cols_of(all) == expected);
    for (const BoundChange& c : all) {
        CHECK(c.lower == 1.0);
        CHECK(c.upper == 1000.0 - c.col);
    }
    CHECK(pull_all(pool, fresh).empty());
}

TEST_CASE("lock_counted counts a wait on a held mutex", "[bound_pool][race]") {
    std::mutex mutex;
    std::atomic<std::uint64_t> waits{0};
    std::atomic<std::uint64_t> blocked_ns{0};

    // Uncontended: nothing counted.
    mip_concurrent::lock_counted(mutex, waits, blocked_ns);
    mutex.unlock();
    CHECK(waits.load() == 0);
    CHECK(blocked_ns.load() == 0);

    // Held by this thread until the other one has counted its wait, so the
    // wait is certain, not a matter of scheduling.
    mutex.lock();
    std::thread waiter([&] {
        mip_concurrent::lock_counted(mutex, waits, blocked_ns);
        mutex.unlock();
    });
    while (waits.load() == 0) {
        std::this_thread::yield();
    }
    mutex.unlock();
    waiter.join();
    CHECK(waits.load() == 1);
    CHECK(blocked_ns.load() > 0);
}

TEST_CASE("bound pool merges monotonically under concurrent writers", "[bound_pool][race]") {
    constexpr int kCols = 300;
    constexpr int kWriters = 8;
    constexpr int kPublishes = 400;
    constexpr int kBatch = 12;
    BoundPool pool = box(kCols);

    // Each writer draws random tightenings; the expected end state is the
    // max of every lower and the min of every upper per column.
    std::vector<std::vector<double>> best_lower(kWriters, std::vector<double>(kCols, 0.0));
    std::vector<std::vector<double>> best_upper(kWriters, std::vector<double>(kCols, 1000.0));
    std::vector<std::size_t> tightened(kWriters, 0);
    std::latch start(kWriters);
    std::vector<std::thread> writers;
    writers.reserve(kWriters);
    for (int w = 0; w < kWriters; ++w) {
        writers.emplace_back([&, w] {
            auto rng = seeded(static_cast<std::uint64_t>(w) + 1);
            std::uniform_int_distribution<int> col(0, kCols - 1);
            std::uniform_int_distribution<int> value(0, 499);
            std::vector<BoundChange> batch(kBatch);
            start.arrive_and_wait();
            for (int p = 0; p < kPublishes; ++p) {
                for (BoundChange& change : batch) {
                    change = {.col = col(rng),
                              .lower = static_cast<double>(value(rng)),
                              .upper = 500.0 + value(rng)};
                    const auto c = static_cast<std::size_t>(change.col);
                    auto& lower = best_lower[static_cast<std::size_t>(w)][c];
                    auto& upper = best_upper[static_cast<std::size_t>(w)][c];
                    lower = std::max(lower, change.lower);
                    upper = std::min(upper, change.upper);
                }
                tightened[static_cast<std::size_t>(w)] += pool.publish(batch);
            }
        });
    }
    for (std::thread& t : writers) {
        t.join();
    }

    BoundCursor cursor;
    const std::vector<BoundChange> all = pull_all(pool, cursor);
    std::vector<double> lower(kCols, 0.0);
    std::vector<double> upper(kCols, 1000.0);
    for (std::size_t w = 0; w < kWriters; ++w) {
        for (std::size_t c = 0; c < kCols; ++c) {
            lower[c] = std::max(lower[c], best_lower[w][c]);
            upper[c] = std::min(upper[c], best_upper[w][c]);
        }
    }
    std::size_t changed = 0;
    for (std::size_t c = 0; c < kCols; ++c) {
        changed += (lower[c] > 0.0 || upper[c] < 1000.0) ? 1 : 0;
    }
    REQUIRE(all.size() == changed);
    for (const BoundChange& c : all) {
        CHECK(c.lower == lower[static_cast<std::size_t>(c.col)]);
        CHECK(c.upper == upper[static_cast<std::size_t>(c.col)]);
    }

    std::size_t total = 0;
    for (const std::size_t t : tightened) {
        total += t;
    }
    const BoundPool::Stats stats = pool.stats();
    CHECK(stats.publishes == static_cast<std::uint64_t>(kWriters) * kPublishes);
    CHECK(stats.tightenings == total);
    // Every tightening bumped the global counter once per publish at most.
    CHECK(pool.version_atomic().load() <= stats.publishes);
    // A wait is what blocked time is made of: no time without a wait.
    CHECK((stats.lock_waits > 0 || stats.blocked_seconds == 0.0));
    CHECK(stats.lock_waits <= stats.shard_locks);
}

TEST_CASE("bound pool readers see every tightening exactly once", "[bound_pool][race]") {
    constexpr int kCols = 256;
    constexpr int kWriters = 4;
    constexpr int kReaders = 4;
    constexpr int kPublishes = 1500;
    BoundPool pool = box(kCols);

    // Writer w owns the columns c with c % kWriters == w and raises their
    // lower bounds 1, 2, 3, ... in turn, so every published value is a
    // tightening and each column's history is strictly increasing.
    std::atomic<int> writers_left{kWriters};
    std::latch start(kWriters + kReaders);
    std::vector<std::thread> threads;
    threads.reserve(kWriters + kReaders);
    for (int w = 0; w < kWriters; ++w) {
        threads.emplace_back([&, w] {
            std::vector<double> lower(kCols, 0.0);
            std::vector<BoundChange> batch;
            batch.reserve(3);
            start.arrive_and_wait();
            for (int p = 0; p < kPublishes; ++p) {
                batch.clear();
                // Three columns of this writer's, spread over the shards.
                for (int k = 0; k < 3; ++k) {
                    const int col = ((((p * 3) + k) * 37) % (kCols / kWriters) * kWriters) + w;
                    lower[static_cast<std::size_t>(col)] += 1.0;
                    batch.push_back({.col = col,
                                     .lower = lower[static_cast<std::size_t>(col)],
                                     .upper = 1000.0});
                }
                static_cast<void>(pool.publish(batch));
            }
            writers_left.fetch_sub(1, std::memory_order_release);
        });
    }

    // Each reader records, per column, every value it was handed and
    // whether any pull handed a column twice.
    std::vector<std::vector<std::vector<double>>> seen(kReaders,
                                                       std::vector<std::vector<double>>(kCols));
    std::vector<int> duplicates_in_pull(kReaders, 0);
    for (int r = 0; r < kReaders; ++r) {
        threads.emplace_back([&, r] {
            auto& mine = seen[static_cast<std::size_t>(r)];
            BoundCursor cursor;
            std::vector<BoundChange> out;
            std::vector<int> stamp(kCols, -1);
            start.arrive_and_wait();
            int pulls = 0;
            bool last = false;
            while (!last) {
                // One final pull after every writer is done catches up.
                last = writers_left.load(std::memory_order_acquire) == 0;
                out.clear();
                static_cast<void>(pool.pull(cursor, out));
                for (const BoundChange& c : out) {
                    auto& s = stamp[static_cast<std::size_t>(c.col)];
                    duplicates_in_pull[static_cast<std::size_t>(r)] += (s == pulls) ? 1 : 0;
                    s = pulls;
                    mine[static_cast<std::size_t>(c.col)].push_back(c.lower);
                }
                ++pulls;
            }
        });
    }
    for (std::thread& t : threads) {
        t.join();
    }

    // The final value of every column, as the writers left it.
    std::vector<double> final_lower(kCols, 0.0);
    BoundCursor fresh;
    for (const BoundChange& c : pull_all(pool, fresh)) {
        final_lower[static_cast<std::size_t>(c.col)] = c.lower;
    }
    for (int r = 0; r < kReaders; ++r) {
        CHECK(duplicates_in_pull[static_cast<std::size_t>(r)] == 0);
        int not_increasing = 0;
        int missing_final = 0;
        for (std::size_t c = 0; c < kCols; ++c) {
            const std::vector<double>& history = seen[static_cast<std::size_t>(r)][c];
            // Strictly increasing: no change handed out twice across pulls.
            not_increasing +=
                std::ranges::adjacent_find(history, std::greater_equal<>()) != history.end() ? 1
                                                                                             : 0;
            // Every tightening reached the reader: it ends at the final value.
            const double last_seen = history.empty() ? 0.0 : history.back();
            missing_final += last_seen == final_lower[c] ? 0 : 1;
        }
        CHECK(not_increasing == 0);
        CHECK(missing_final == 0);
    }
}
