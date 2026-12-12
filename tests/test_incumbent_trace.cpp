// The incumbent trace's mechanism: what it keeps, in which order, and how the
// exchange pool feeds it.  The concurrent cases assert orderings and set
// membership, never timings; Catch2's assertions are not thread-safe, so the
// threads only record and the main thread asserts after joining.

#include "exchange_pool.h"
#include "incumbent_trace.h"
#include "original_model.h"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cmath>
#include <cstddef>
#include <latch>
#include <limits>
#include <optional>
#include <set>
#include <thread>
#include <utility>
#include <vector>

namespace {

using mip_concurrent::ExchangePool;
using mip_concurrent::Incumbent;
using mip_concurrent::IncumbentTrace;
using mip_concurrent::OriginalModel;
using mip_concurrent::PublishResult;

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr std::size_t kThreads = 4;
constexpr std::size_t kPerThread = 200;

// Strictly improving in `sense` and non-decreasing in time.
void check_ordered(const std::vector<Incumbent>& trace, OriginalModel::Sense sense) {
    const auto s = static_cast<double>(sense);
    for (std::size_t i = 1; i < trace.size(); ++i) {
        INFO("entry " << i);
        CHECK(s * trace[i].objective < s * trace[i - 1].objective);
        CHECK(trace[i].time_s >= trace[i - 1].time_s);
    }
}

// One integer column x in [0, 10^6], objective x in `sense`, and a row x >= 1.
OriginalModel line_model(OriginalModel::Sense sense) {
    return {.num_col = 1,
            .num_row = 1,
            .sense = sense,
            .offset = 0.0,
            .col_cost = {1.0},
            .col_lower = {0.0},
            .col_upper = {1e6},
            .row_lower = {1.0},
            .row_upper = {kInf},
            .row_start = {0, 1},
            .col_index = {0},
            .value = {1.0},
            .is_integer = {},
            .feasibility_tolerance = 1e-6};
}

// Thread t's k-th value: distinct across threads, in an order that improves
// and worsens, so concurrent records interleave both ways.
double value(std::size_t t, std::size_t k) {
    const std::size_t scrambled = (k * 7919) % kPerThread;
    return static_cast<double>((scrambled * kThreads) + t + 1);
}

}  // namespace

TEST_CASE("the trace keeps strict improvements only", "[trace]") {
    IncumbentTrace trace(OriginalModel::Sense::kMinimize, IncumbentTrace::Clock::now());
    trace.record(0, 10.0);
    trace.record(1, 12.0);  // worse
    trace.record(2, 10.0);  // equal
    trace.record(3, 7.0);
    const std::vector<Incumbent> entries = trace.finish(7.0, 3);
    REQUIRE(entries.size() == 2);
    CHECK(entries[0].objective == 10.0);
    CHECK(entries[0].worker == 0);
    CHECK(entries[1].objective == 7.0);
    CHECK(entries[1].worker == 3);
    check_ordered(entries, OriginalModel::Sense::kMinimize);
}

TEST_CASE("a maximising trace keeps rising objectives", "[trace]") {
    IncumbentTrace trace(OriginalModel::Sense::kMaximize, IncumbentTrace::Clock::now());
    trace.record(0, 3.0);
    trace.record(1, 1.0);
    trace.record(1, 5.0);
    const std::vector<Incumbent> entries = trace.finish(5.0, 1);
    REQUIRE(entries.size() == 2);
    CHECK(entries.back().objective == 5.0);
    check_ordered(entries, OriginalModel::Sense::kMaximize);
}

TEST_CASE("finish closes the trace with a better reported objective", "[trace]") {
    IncumbentTrace trace(OriginalModel::Sense::kMinimize, IncumbentTrace::Clock::now());
    trace.record(0, 4.0, 'T');
    const std::vector<Incumbent> entries = trace.finish(2.0, 5);
    CHECK(entries.front().source == 'T');
    CHECK(entries.back().source == mip_concurrent::kUnknownSource);
    REQUIRE(entries.size() == 2);
    CHECK(entries.back().objective == 2.0);
    CHECK(entries.back().worker == 5);
    check_ordered(entries, OriginalModel::Sense::kMinimize);
}

TEST_CASE("a re-find within the margin keeps the finder and its time", "[trace]") {
    const OriginalModel::Sense sense =
        GENERATE(OriginalModel::Sense::kMinimize, OriginalModel::Sense::kMaximize);
    const double better = sense == OriginalModel::Sense::kMinimize ? -kInf : kInf;
    IncumbentTrace trace(sense, IncumbentTrace::Clock::now());
    trace.record(0, 1e5);
    // Another worker's copy, an ulp better in its arithmetic, and the race
    // reporting that copy at the end: neither is an improvement.
    const double copy = std::nextafter(1e5, better);
    trace.record(1, copy);
    const std::vector<Incumbent> entries = trace.finish(copy, 1);
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].objective == 1e5);
    CHECK(entries[0].worker == 0);
}

TEST_CASE("finish appends nothing without a winner", "[trace]") {
    IncumbentTrace trace(OriginalModel::Sense::kMinimize, IncumbentTrace::Clock::now());
    CHECK(trace.finish(kInf, std::nullopt).empty());
}

TEST_CASE("since returns the entries from an index on", "[trace]") {
    IncumbentTrace trace(OriginalModel::Sense::kMinimize, IncumbentTrace::Clock::now());
    CHECK(trace.since(0).empty());
    trace.record(0, 10.0);
    trace.record(1, 7.0);
    CHECK(trace.since(0).size() == 2);
    const std::vector<Incumbent> last = trace.since(1);
    REQUIRE(last.size() == 1);
    CHECK(last[0].objective == 7.0);
    CHECK(trace.since(2).empty());
    CHECK(trace.since(3).empty());
}

TEST_CASE("a reader following a running trace sees each entry once", "[trace][race]") {
    IncumbentTrace trace(OriginalModel::Sense::kMinimize, IncumbentTrace::Clock::now());
    std::atomic<std::size_t> writing{kThreads};
    std::latch go(kThreads);
    std::vector<Incumbent> read;
    {
        std::vector<std::jthread> threads;
        threads.reserve(kThreads);
        for (std::size_t t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t] {
                go.arrive_and_wait();
                for (std::size_t k = 0; k < kPerThread; ++k) {
                    trace.record(t, value(t, k));
                }
                writing.fetch_sub(1, std::memory_order_release);
            });
        }
        // The last pass starts after every record, so it reads them all.
        for (bool last = false; !last;) {
            last = writing.load(std::memory_order_acquire) == 0;
            const std::vector<Incumbent> more = trace.since(read.size());
            read.insert(read.end(), more.begin(), more.end());
        }
    }
    const std::vector<Incumbent> entries = trace.finish(1.0, 0);
    REQUIRE(read.size() == entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        CHECK(read[i].objective == entries[i].objective);
        CHECK(read[i].worker == entries[i].worker);
        CHECK(read[i].time_s == entries[i].time_s);
    }
}

TEST_CASE("concurrent records leave an ordered trace of real records", "[trace][race]") {
    IncumbentTrace trace(OriginalModel::Sense::kMinimize, IncumbentTrace::Clock::now());
    std::latch go(kThreads);
    {
        std::vector<std::jthread> threads;
        threads.reserve(kThreads);
        for (std::size_t t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t] {
                go.arrive_and_wait();
                for (std::size_t k = 0; k < kPerThread; ++k) {
                    trace.record(t, value(t, k));
                }
            });
        }
    }
    const std::vector<Incumbent> entries = trace.finish(1.0, 0);
    REQUIRE(!entries.empty());
    check_ordered(entries, OriginalModel::Sense::kMinimize);
    // Value 1 is thread 0's best and the global minimum: every trace ends
    // there, and every entry is a value its worker recorded.
    CHECK(entries.back().objective == 1.0);
    for (const Incumbent& entry : entries) {
        const auto v = static_cast<std::size_t>(entry.objective);
        CHECK((v - 1) % kThreads == entry.worker);
    }
}

TEST_CASE("the pool records each publish that lowered its best", "[trace][pool][race]") {
    const OriginalModel model = line_model(OriginalModel::Sense::kMinimize);
    IncumbentTrace trace(model.sense, IncumbentTrace::Clock::now());
    ExchangePool pool(model, 4, &trace);

    // Each thread keeps its publishes that lowered the pool's best.
    std::vector<std::vector<std::pair<std::size_t, double>>> new_best(kThreads);
    std::latch go(kThreads);
    {
        std::vector<std::jthread> threads;
        threads.reserve(kThreads);
        for (std::size_t t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t] {
                go.arrive_and_wait();
                for (std::size_t k = 0; k < kPerThread; ++k) {
                    const double x = value(t, k);
                    if (pool.publish(static_cast<int>(t), {x}) == PublishResult::kNewBest) {
                        new_best[t].emplace_back(t, x);
                    }
                }
            });
        }
    }
    const std::vector<Incumbent> entries = trace.finish(pool.best_objective(), 0);
    std::set<std::pair<std::size_t, double>> lowered;
    for (const auto& per_thread : new_best) {
        lowered.insert(per_thread.begin(), per_thread.end());
    }
    REQUIRE(!entries.empty());
    check_ordered(entries, model.sense);
    CHECK(entries.back().objective == pool.best_objective());
    // Only publishes that lowered the best, and the last of them always.
    CHECK(entries.size() <= lowered.size());
    for (const Incumbent& entry : entries) {
        CHECK(lowered.contains({entry.worker, entry.objective}));
    }
}

TEST_CASE("a refused or non-improving publish records nothing", "[trace][pool]") {
    const OriginalModel model = line_model(OriginalModel::Sense::kMaximize);
    IncumbentTrace trace(model.sense, IncumbentTrace::Clock::now());
    ExchangePool pool(model, 4, &trace);
    CHECK(pool.publish(0, {0.0}) == PublishResult::kInvalid);  // x >= 1 violated
    CHECK(pool.publish(0, {5.0}, 'M') == PublishResult::kNewBest);
    CHECK(pool.publish(1, {3.0}, 'J') != PublishResult::kNewBest);
    CHECK(pool.publish(1, {8.0}, 8.0, 'T') == PublishResult::kNewBest);
    const std::vector<Incumbent> entries = trace.finish(pool.best_objective(), 1);
    REQUIRE(entries.size() == 2);
    CHECK(entries[0].objective == 5.0);
    CHECK(entries[0].worker == 0);
    CHECK(entries[0].source == 'M');
    CHECK(entries[1].objective == 8.0);
    CHECK(entries[1].worker == 1);
    CHECK(entries[1].source == 'T');
}
