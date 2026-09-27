// The exchange pool's mechanism: the publisher-side check, the version hint,
// the fast lane and the pull, single-threaded first and then under
// concurrent publishers.  The concurrent cases assert orderings and counts,
// never timings; Catch2's assertions are not thread-safe, so the threads
// only record and the main thread asserts after joining.

#include "exchange_pool.h"
#include "original_model.h"
#include "rng.h"

#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using mip_concurrent::ExchangePool;
using mip_concurrent::OriginalModel;
using mip_concurrent::PublishResult;

constexpr double kInf = std::numeric_limits<double>::infinity();

// One integer column x in [0, 10^6], objective x in `sense`, and a row
// x >= 1 so that 0 is infeasible.  With no integer mask the pool's diversity
// admission is off and admission is purely by objective.
OriginalModel line_model(OriginalModel::Sense sense = OriginalModel::Sense::kMinimize,
                         bool mask = false) {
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
            .is_integer = mask ? std::vector<bool>{true} : std::vector<bool>{},
            .feasibility_tolerance = 1e-6};
}

std::vector<double> at(double x) {
    return {x};
}

}  // namespace

TEST_CASE("the publisher-side check rejects infeasible vectors", "[pool]") {
    const OriginalModel model = line_model(OriginalModel::Sense::kMinimize, /*mask=*/true);
    ExchangePool pool(model, 4);

    REQUIRE(pool.publish(0, at(0.0)) == PublishResult::kInvalid);   // row x >= 1
    REQUIRE(pool.publish(0, at(-1.0)) == PublishResult::kInvalid);  // column bound
    REQUIRE(pool.publish(0, at(2.5)) == PublishResult::kInvalid);   // integrality
    REQUIRE(pool.publish(0, std::vector<double>{}) == PublishResult::kInvalid);
    // An engine-checked publish is still refused a wrong length or a
    // non-finite value.
    REQUIRE(pool.publish_checked(0, 1.0, std::vector<double>{1.0, 1.0}) == PublishResult::kInvalid);
    REQUIRE(pool.publish_checked(0, std::numeric_limits<double>::quiet_NaN(), at(1.0)) ==
            PublishResult::kInvalid);

    // None of them reached the pool.
    std::vector<double> out;
    REQUIRE(pool.version() == 0);
    REQUIRE(pool.best_objective() == kInf);
    REQUIRE_FALSE(pool.copy_best(out));

    REQUIRE(pool.publish(0, at(3.0)) == PublishResult::kNewBest);
    REQUIRE(pool.version() == 1);
    REQUIRE(pool.best_objective() == 3.0);
    REQUIRE(pool.copy_best(out));
    REQUIRE(out == at(3.0));
}

TEST_CASE("an inconsistent model or capacity is refused at construction", "[pool]") {
    OriginalModel model = line_model();
    REQUIRE_THROWS_AS(ExchangePool(model, 0), std::invalid_argument);
    model.value.clear();
    REQUIRE_THROWS_AS(ExchangePool(model, 4), std::invalid_argument);
}

TEST_CASE("the version counts admitted publishes only", "[pool]") {
    const OriginalModel model = line_model();
    ExchangePool pool(model, 1);
    REQUIRE(pool.publish(0, at(5.0)) == PublishResult::kNewBest);
    REQUIRE(pool.version() == 1);
    // Capacity 1 and no diversity: a worse solution is not admitted.
    REQUIRE(pool.publish(1, at(6.0)) == PublishResult::kNotAdmitted);
    REQUIRE(pool.publish(1, at(0.0)) == PublishResult::kInvalid);
    REQUIRE(pool.version() == 1);
    REQUIRE(pool.publish_checked(1, 4.0, at(4.0)) == PublishResult::kNewBest);
    REQUIRE(pool.version() == 2);
    REQUIRE(pool.best_objective() == 4.0);
}

TEST_CASE("a publish that is admitted but not best leaves the fast lane", "[pool]") {
    const OriginalModel model = line_model();
    ExchangePool pool(model, 4);
    REQUIRE(pool.publish(0, at(2.0)) == PublishResult::kNewBest);
    REQUIRE(pool.publish(0, at(7.0)) == PublishResult::kAccepted);
    REQUIRE(pool.publish(0, at(2.0)) == PublishResult::kAccepted);  // a tie is not new
    REQUIRE(pool.version() == 3);
    REQUIRE(pool.best_objective() == 2.0);
}

TEST_CASE("objectives stay in the model's sense when maximising", "[pool]") {
    const OriginalModel model = line_model(OriginalModel::Sense::kMaximize);
    ExchangePool pool(model, 4);
    REQUIRE(pool.best_objective() == -kInf);
    REQUIRE(pool.publish(0, at(3.0)) == PublishResult::kNewBest);
    REQUIRE(pool.publish(0, at(9.0)) == PublishResult::kNewBest);
    REQUIRE(pool.publish(0, at(5.0)) == PublishResult::kAccepted);
    REQUIRE(pool.best_objective() == 9.0);

    // A worker at primal bound 6 imports 9, not 5; one at 9 imports nothing.
    std::uint64_t seen = 0;
    std::vector<double> out;
    REQUIRE(pool.pull(1, seen, 6.0, out) == std::optional<double>(9.0));
    REQUIRE(out == at(9.0));
    seen = 0;
    REQUIRE_FALSE(pool.pull(1, seen, 9.0, out));
}

TEST_CASE("pull skips on an unchanged version, own solutions and the bound", "[pool]") {
    const OriginalModel model = line_model();
    ExchangePool pool(model, 4);
    std::vector<double> out = at(-1.0);  // a marker the pool never writes
    std::uint64_t seen = 0;

    SECTION("an empty pool is an unchanged version") {
        REQUIRE_FALSE(pool.pull(0, seen, kInf, out));
        REQUIRE(seen == 0);
        REQUIRE(out == at(-1.0));
    }

    SECTION("the version gate leaves the pool alone") {
        REQUIRE(pool.publish(1, at(4.0)) == PublishResult::kNewBest);
        REQUIRE(pool.pull(0, seen, kInf, out) == std::optional<double>(4.0));
        REQUIRE(seen == 1);
        out = at(-1.0);
        // Unchanged since the last pull: nothing, and `out` is untouched
        // although the pool still holds a solution beating the bound.
        REQUIRE_FALSE(pool.pull(0, seen, kInf, out));
        REQUIRE(out == at(-1.0));
    }

    SECTION("a worker's own solutions are skipped for the best foreign one") {
        REQUIRE(pool.publish(1, at(6.0)) == PublishResult::kNewBest);
        REQUIRE(pool.publish(0, at(3.0)) == PublishResult::kNewBest);
        REQUIRE(pool.publish(2, at(8.0)) == PublishResult::kAccepted);
        REQUIRE(pool.pull(0, seen, kInf, out) == std::optional<double>(6.0));
        REQUIRE(out == at(6.0));
        REQUIRE(seen == 3);
        // Worker 1 takes worker 0's better solution.
        seen = 0;
        REQUIRE(pool.pull(1, seen, 6.0, out) == std::optional<double>(3.0));
    }

    SECTION("only solutions strictly beating the bound are pulled") {
        REQUIRE(pool.publish(1, at(5.0)) == PublishResult::kNewBest);
        REQUIRE(pool.publish(2, at(7.0)) == PublishResult::kAccepted);
        REQUIRE_FALSE(pool.pull(0, seen, 5.0, out));  // fast lane: 5 does not beat 5
        REQUIRE(seen == 2);                           // but the version was seen
        REQUIRE(out == at(-1.0));
        seen = 0;
        // Worker 1's own 5 beats 6; worker 2's 7 does not, so nothing.
        REQUIRE_FALSE(pool.pull(1, seen, 6.0, out));
        REQUIRE(out == at(-1.0));
    }
}

TEST_CASE("restart material comes from the pool", "[pool]") {
    const OriginalModel model = line_model(OriginalModel::Sense::kMinimize, /*mask=*/true);
    ExchangePool pool(model, 4);
    Rng rng(7);
    std::vector<double> out;
    REQUIRE_FALSE(pool.get_restart(rng, out));
    REQUIRE(pool.publish(0, at(2.0)) == PublishResult::kNewBest);
    REQUIRE(pool.publish(1, at(4.0)) == PublishResult::kAccepted);
    for (int draw = 0; draw < 32; ++draw) {
        REQUIRE(pool.get_restart(rng, out));
        REQUIRE(out.size() == 1);
        REQUIRE((out[0] == 2.0 || out[0] == 4.0));
    }
}

TEST_CASE("concurrent publishers give a monotone best objective", "[pool][concurrency]") {
    constexpr int kPublishers = 4;
    constexpr int kPublishesEach = 4000;
    const OriginalModel model = line_model();
    ExchangePool pool(model, 8);

    struct Tally {
        int admitted = 0;
        int new_best = 0;
        double lowest = kInf;
    };
    std::vector<Tally> tallies(kPublishers);
    std::atomic<int> running{kPublishers};
    std::vector<std::jthread> publishers;
    publishers.reserve(kPublishers);
    for (int w = 0; w < kPublishers; ++w) {
        publishers.emplace_back([&pool, &tallies, &running, w] {
            std::mt19937 gen(static_cast<std::uint32_t>(w) + 1);
            std::uniform_int_distribution<int> value(1, 1000000);
            Tally& tally = tallies[w];
            std::vector<double> x(1);
            for (int n = 0; n < kPublishesEach; ++n) {
                x[0] = value(gen);
                const PublishResult result =
                    w % 2 == 0 ? pool.publish(w, x) : pool.publish_checked(w, x[0], x);
                tally.admitted += static_cast<int>(result == PublishResult::kAccepted ||
                                                   result == PublishResult::kNewBest);
                tally.new_best += static_cast<int>(result == PublishResult::kNewBest);
                tally.lowest = std::min(tally.lowest, x[0]);
            }
            running.fetch_sub(1, std::memory_order_release);
        });
    }

    // Observe while they publish: neither the fast lane nor the version may
    // ever move backwards.
    int backwards = 0;
    int observations = 0;
    double last_best = kInf;
    std::uint64_t last_version = 0;
    while (running.load(std::memory_order_acquire) > 0) {
        const std::uint64_t version = pool.version();
        const double best = pool.best_objective();
        backwards += static_cast<int>(best > last_best || version < last_version);
        last_best = best;
        last_version = version;
        ++observations;
    }
    publishers.clear();  // join

    int admitted = 0;
    int new_best = 0;
    double lowest = kInf;
    for (const Tally& tally : tallies) {
        admitted += tally.admitted;
        new_best += tally.new_best;
        lowest = std::min(lowest, tally.lowest);
    }
    REQUIRE(observations > 0);
    REQUIRE(backwards == 0);
    REQUIRE(pool.best_objective() == lowest);
    REQUIRE(pool.version() == static_cast<std::uint64_t>(admitted));
    // Each kNewBest lowered the fast lane once on its way from +inf down.
    REQUIRE(new_best >= 1);
    REQUIRE(new_best <= admitted);
    std::vector<double> out;
    REQUIRE(pool.copy_best(out));
    REQUIRE(out == at(lowest));
}

TEST_CASE("a version seen makes the publishes it counts visible", "[pool][concurrency]") {
    // One publisher, strictly improving: publish n has objective kStart - n
    // and is the n-th admitted, so version n promises the fast lane and the
    // pool's best at kStart - n or better.  A consumer pulling at each new
    // version must find that, however the threads interleave.
    constexpr int kPublishes = 20000;
    constexpr double kStart = kPublishes + 1.0;
    const OriginalModel model = line_model();
    ExchangePool pool(model, 4);

    std::atomic<bool> done{false};
    int stale_fast_lane = 0;
    int stale_pull = 0;
    int pulls = 0;
    std::jthread consumer([&] {
        std::uint64_t seen = 0;
        std::vector<double> out;
        bool last_round = false;
        while (!last_round) {
            last_round = done.load(std::memory_order_acquire);
            const std::uint64_t version = pool.version();
            if (version == seen) {
                continue;
            }
            const double promised = kStart - static_cast<double>(version);
            stale_fast_lane += static_cast<int>(pool.best_objective() > promised);
            const std::optional<double> pulled = pool.pull(/*worker=*/1, seen, kInf, out);
            stale_pull += static_cast<int>(!pulled || *pulled > promised || out[0] != *pulled);
            ++pulls;  // `pull` advanced `seen`; a bound of +inf re-pulls at the next version
        }
    });
    int admitted = 0;
    for (int n = 1; n <= kPublishes; ++n) {
        admitted += static_cast<int>(pool.publish(0, at(kStart - n)) == PublishResult::kNewBest);
    }
    done.store(true, std::memory_order_release);
    consumer.join();

    REQUIRE(admitted == kPublishes);
    REQUIRE(pulls > 0);
    REQUIRE(stale_fast_lane == 0);
    REQUIRE(stale_pull == 0);
    REQUIRE(pool.version() == static_cast<std::uint64_t>(kPublishes));
}
