// The exchange pool's mechanism: the publisher-side check, the version hint,
// the fast lane and the pull, single-threaded first and then under
// concurrent publishers.  The concurrent cases assert orderings and counts,
// never timings; Catch2's assertions are not thread-safe, so the threads
// only record and the main thread asserts after joining.

#include "exchange_pool.h"
#include "incumbent_trace.h"
#include "original_model.h"
#include "rng.h"

#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <latch>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace {

using mip_concurrent::ExchangePool;
using mip_concurrent::IncumbentTrace;
using mip_concurrent::OriginalModel;
using mip_concurrent::PublishResult;
using mip_concurrent::SharedSolution;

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

// A fixed seed, taken as a parameter so bugprone-random-generator-seed,
// armed against predictable seeds in production code, does not read the
// test's intended determinism as a finding.
std::mt19937_64 seeded(std::uint64_t seed) {
    return std::mt19937_64(seed);
}

std::vector<double> at(double x) {
    return {x};
}

// A pull of the best entry alone, with nothing refused: its objective, with
// its solution in `out`, or nullopt, `out` untouched, when the version is
// unchanged or nothing beats the bound.
std::optional<double> pull_best(ExchangePool& pool, int worker, std::uint64_t& seen,
                                double primal_bound, std::vector<double>& out) {
    std::vector<ExchangePool::RefusedEntry> refused;
    std::vector<ExchangePool::PooledEntry> offers;
    if (!pool.pull(worker, seen, primal_bound, refused, 1, offers) || offers.empty()) {
        return std::nullopt;
    }
    out = *offers.front().solution;
    return offers.front().objective;
}

std::vector<double> objectives_of(const std::vector<ExchangePool::PooledEntry>& offers) {
    std::vector<double> objectives;
    objectives.reserve(offers.size());
    for (const ExchangePool::PooledEntry& offer : offers) {
        objectives.push_back(offer.objective);
    }
    return objectives;
}

}  // namespace

TEST_CASE("the publisher-side check rejects infeasible vectors", "[pool]") {
    const OriginalModel model = line_model(OriginalModel::Sense::kMinimize, /*mask=*/true);
    ExchangePool pool(model, 4);

    REQUIRE(pool.publish(0, at(0.0)) == PublishResult::kInvalid);   // row x >= 1
    REQUIRE(pool.publish(0, at(-1.0)) == PublishResult::kInvalid);  // column bound
    REQUIRE(pool.publish(0, at(2.5)) == PublishResult::kInvalid);   // integrality
    REQUIRE(pool.publish(0, std::vector<double>{}) == PublishResult::kInvalid);
    // A publish carrying the engine's objective is refused the same way,
    // and also on a non-finite objective.
    REQUIRE(pool.publish(0, std::vector<double>{1.0, 1.0}, 1.0) == PublishResult::kInvalid);
    REQUIRE(pool.publish(0, at(1.0), std::numeric_limits<double>::quiet_NaN()) ==
            PublishResult::kInvalid);
    // The engine's objective does not exempt the vector from the check,
    // and must agree with the objective the check computes: 3 is feasible
    // with objective 3, so a wrong offset or sense is refused.
    REQUIRE(pool.publish(0, at(0.0), 0.0) == PublishResult::kInvalid);
    REQUIRE(pool.publish(0, at(3.0), 3.0 + 1.0) == PublishResult::kInvalid);
    REQUIRE(pool.publish(0, at(3.0), -3.0) == PublishResult::kInvalid);

    // None of them reached the pool.
    REQUIRE(pool.version() == 0);
    REQUIRE(pool.best_objective() == kInf);
    REQUIRE(pool.best_solution() == nullptr);

    REQUIRE(pool.publish(0, at(3.0)) == PublishResult::kNewBest);
    REQUIRE(pool.version() == 1);
    REQUIRE(pool.best_objective() == 3.0);
    REQUIRE(pool.best_solution() != nullptr);
    REQUIRE(*pool.best_solution() == at(3.0));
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
    REQUIRE(pool.publish(1, at(4.0), 4.0) == PublishResult::kNewBest);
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

TEST_CASE("a publish an ulp below the best is no new best", "[pool]") {
    const OriginalModel::Sense sense =
        GENERATE(OriginalModel::Sense::kMinimize, OriginalModel::Sense::kMaximize);
    const bool mask = GENERATE(false, true);
    const bool minimise = sense == OriginalModel::Sense::kMinimize;
    const OriginalModel model = line_model(sense, mask);
    IncumbentTrace trace(sense, IncumbentTrace::Clock::now());
    ExchangePool pool(model, 4, &trace);
    REQUIRE(pool.publish(0, at(1e5)) == PublishResult::kNewBest);
    // The same vector, its objective an ulp better in another arithmetic:
    // a seat re-finding the pool's best.
    const double ulp_better = std::nextafter(1e5, minimise ? 0.0 : kInf);
    if (mask) {
        // Its integer part matches the best's and it is not better by the
        // pool's margin, so the pool refuses the copy: no slot, no version.
        REQUIRE(pool.publish(1, at(1e5), ulp_better) == PublishResult::kNotAdmitted);
        REQUIRE(pool.version() == 1);
        REQUIRE(pool.best_objective() == 1e5);
    } else {
        // Without a mask (a pure LP) the pool cannot tell a copy: admitted
        // and in the fast lane, exactly, but not credited.
        REQUIRE(pool.publish(1, at(1e5), ulp_better) == PublishResult::kAccepted);
        REQUIRE(pool.version() == 2);
        REQUIRE(pool.best_objective() == ulp_better);
    }
    REQUIRE(trace.finish(pool.best_objective(), std::nullopt).size() == 1);
    // A real gain past the ulp step is one, against the first best.
    const double better = minimise ? 1e5 - 1 : 1e5 + 1;
    REQUIRE(pool.publish(1, at(better)) == PublishResult::kNewBest);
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
    REQUIRE(pull_best(pool, 1, seen, 6.0, out) == std::optional<double>(9.0));
    REQUIRE(out == at(9.0));
    seen = 0;
    REQUIRE_FALSE(pull_best(pool, 1, seen, 9.0, out));
}

TEST_CASE("pull skips on an unchanged version, own solutions and the bound", "[pool]") {
    const OriginalModel model = line_model();
    ExchangePool pool(model, 4);
    std::vector<double> out = at(-1.0);  // a marker the pool never writes
    std::uint64_t seen = 0;

    SECTION("an empty pool is an unchanged version") {
        REQUIRE_FALSE(pull_best(pool, 0, seen, kInf, out));
        REQUIRE(seen == 0);
        REQUIRE(out == at(-1.0));
    }

    SECTION("the version gate leaves the pool alone") {
        REQUIRE(pool.publish(1, at(4.0)) == PublishResult::kNewBest);
        REQUIRE(pull_best(pool, 0, seen, kInf, out) == std::optional<double>(4.0));
        REQUIRE(seen == 1);
        out = at(-1.0);
        // Unchanged since the last pull: nothing, and `out` is untouched
        // although the pool still holds a solution beating the bound.
        REQUIRE_FALSE(pull_best(pool, 0, seen, kInf, out));
        REQUIRE(out == at(-1.0));
    }

    SECTION("a worker's own solutions are skipped for the best foreign one") {
        REQUIRE(pool.publish(1, at(6.0)) == PublishResult::kNewBest);
        REQUIRE(pool.publish(0, at(3.0)) == PublishResult::kNewBest);
        REQUIRE(pool.publish(2, at(8.0)) == PublishResult::kAccepted);
        REQUIRE(pull_best(pool, 0, seen, kInf, out) == std::optional<double>(6.0));
        REQUIRE(out == at(6.0));
        REQUIRE(seen == 3);
        // Worker 1 takes worker 0's better solution.
        seen = 0;
        REQUIRE(pull_best(pool, 1, seen, 6.0, out) == std::optional<double>(3.0));
    }

    SECTION("only solutions strictly beating the bound are pulled") {
        REQUIRE(pool.publish(1, at(5.0)) == PublishResult::kNewBest);
        REQUIRE(pool.publish(2, at(7.0)) == PublishResult::kAccepted);
        REQUIRE_FALSE(pull_best(pool, 0, seen, 5.0, out));  // fast lane: 5 does not beat 5
        REQUIRE(seen == 2);                                 // but the version was seen
        REQUIRE(out == at(-1.0));
        seen = 0;
        // Worker 1's own 5 beats 6; worker 2's 7 does not, so nothing.
        REQUIRE_FALSE(pull_best(pool, 1, seen, 6.0, out));
        REQUIRE(out == at(-1.0));
        // A foreign solution equal to the bound does not beat it either.
        REQUIRE(pool.publish(2, at(6.0)) == PublishResult::kAccepted);
        seen = 0;
        REQUIRE_FALSE(pull_best(pool, 1, seen, 6.0, out));
        REQUIRE(out == at(-1.0));
    }
}

TEST_CASE("pull offers several entries best first, skipping refused ones", "[pool]") {
    const OriginalModel model = line_model();
    ExchangePool pool(model, 4);
    REQUIRE(pool.publish(1, at(2.0)) == PublishResult::kNewBest);
    REQUIRE(pool.publish(0, at(3.0)) == PublishResult::kAccepted);
    REQUIRE(pool.publish(2, at(4.0)) == PublishResult::kAccepted);
    REQUIRE(pool.publish(1, at(5.0)) == PublishResult::kAccepted);
    std::vector<ExchangePool::RefusedEntry> refused;
    std::vector<ExchangePool::PooledEntry> offers;
    std::uint64_t seen = 0;

    // Worker 0's own 3 is skipped, and `max` caps the offers.
    REQUIRE(pool.pull(0, seen, kInf, refused, 2, offers));
    REQUIRE(objectives_of(offers) == std::vector<double>{2.0, 4.0});
    REQUIRE(offers[0].worker == 1);
    REQUIRE(*offers[0].solution == at(2.0));
    REQUIRE(offers[1].worker == 2);
    // Unchanged version: false, the offers untouched.
    REQUIRE_FALSE(pool.pull(0, seen, kInf, refused, 2, offers));
    REQUIRE(offers.size() == 2);

    // Refused entries are skipped at the next version; one no longer pooled
    // is dropped from `refused`.
    refused = {{.worker = 1, .objective = 2.0}, {.worker = 2, .objective = 9.0}};
    REQUIRE(pool.publish(0, at(6.0)) == PublishResult::kNotAdmitted);  // full, and worst
    REQUIRE(pool.publish(0, at(1.0)) == PublishResult::kNewBest);      // evicts 5
    REQUIRE(pool.pull(0, seen, kInf, refused, 3, offers));
    REQUIRE(objectives_of(offers) == std::vector<double>{4.0});
    REQUIRE(refused.size() == 1);
    REQUIRE(refused[0].worker == 1);

    // A bound the fast lane does not beat drops every refused entry: none
    // can beat it again.
    REQUIRE(pool.publish(2, at(1.5)) == PublishResult::kAccepted);
    REQUIRE(pool.pull(0, seen, 1.0, refused, 3, offers));
    REQUIRE(offers.empty());
    REQUIRE(refused.empty());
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

TEST_CASE("crossover parents come from two different workers", "[pool]") {
    // No integer mask: admission is by objective alone, so every publish
    // below is admitted while the pool has room.
    const OriginalModel model = line_model();
    ExchangePool pool(model, 8);
    std::mt19937_64 rng = seeded(11);
    const SharedSolution untouched = std::make_shared<const std::vector<double>>(at(-1.0));
    SharedSolution a = untouched;
    SharedSolution b = untouched;

    // Empty, then one worker's entries only: no pair, outputs untouched.
    REQUIRE_FALSE(pool.crossover_pair(rng, a, b));
    REQUIRE(pool.publish(0, at(2.0)) == PublishResult::kNewBest);
    REQUIRE(pool.publish(0, at(3.0)) == PublishResult::kAccepted);
    REQUIRE(pool.publish(0, at(5.0)) == PublishResult::kAccepted);
    REQUIRE_FALSE(pool.crossover_pair(rng, a, b));
    REQUIRE(a == untouched);
    REQUIRE(b == untouched);

    // A second worker's entries, below the first's and in between: every
    // pair drawn spans the two workers, `a` ranked better, and each of them
    // turns up.  Objective x identifies the worker: 4 and 6 are worker 1's.
    REQUIRE(pool.publish(1, at(4.0)) == PublishResult::kAccepted);
    REQUIRE(pool.publish(1, at(6.0)) == PublishResult::kAccepted);
    const auto worker_of = [](double x) { return (x == 4.0 || x == 6.0) ? 1 : 0; };
    std::vector<bool> seen_a(7, false);
    std::vector<bool> seen_b(7, false);
    for (int draw = 0; draw < 256; ++draw) {
        REQUIRE(pool.crossover_pair(rng, a, b));
        REQUIRE(a->size() == 1);
        REQUIRE(b->size() == 1);
        REQUIRE(worker_of((*a)[0]) != worker_of((*b)[0]));
        REQUIRE((*a)[0] < (*b)[0]);
        seen_a[static_cast<std::size_t>((*a)[0])] = true;
        seen_b[static_cast<std::size_t>((*b)[0])] = true;
    }
    // Ranks 2, 3, 4, 5, 6.  `b` is any rank with another worker's entry
    // above it: 4, 5, 6 (3 has only worker 0's 2 above).  `a` is any entry
    // of the other worker above `b`: 2 or 3 above 4, 4 above 5, and 2, 3 or
    // 5 above 6.
    REQUIRE(seen_b == std::vector<bool>{false, false, false, false, true, true, true});
    REQUIRE(seen_a == std::vector<bool>{false, false, true, true, true, true, false});
}

TEST_CASE("lower_to keeps a contended atomic monotone", "[pool][race]") {
    // The fast lane's update on its own, without the pool lock in front of
    // it that spaces publishers out.  Writer w's n-th value is
    // kStart - (n * kWriters + w): every writer's sequence strictly
    // decreases and the writers leapfrog one another, so nearly every call
    // races another to lower the same atomic.  A load-compare-store in place
    // of the compare-exchange loses that race, storing a stale, larger value
    // over a smaller one; an observer then sees the value rise, or the final
    // value is above the minimum.  Measured on a 32-thread machine under
    // load: that mutant failed this test in 398 of 400 runs.
    constexpr int kWriters = 16;
    constexpr int kObservers = 2;
    constexpr int kWritesEach = 500000;
    constexpr double kStart = (kWritesEach + 1.0) * kWriters;
    std::atomic<double> target{kInf};

    std::vector<int> lowered(kWriters, 0);
    std::vector<int> rises(kObservers, 0);
    std::atomic<int> running{kWriters};
    std::latch start(kWriters + kObservers);
    {
        std::vector<std::jthread> threads;
        threads.reserve(kWriters + kObservers);
        for (int w = 0; w < kWriters; ++w) {
            threads.emplace_back([&, w] {
                start.arrive_and_wait();
                for (int n = 0; n < kWritesEach; ++n) {
                    const double value = kStart - static_cast<double>((n * kWriters) + w);
                    lowered[w] += static_cast<int>(mip_concurrent::lower_to(target, value));
                }
                running.fetch_sub(1, std::memory_order_release);
            });
        }
        for (int o = 0; o < kObservers; ++o) {
            threads.emplace_back([&, o] {
                double last = kInf;
                start.arrive_and_wait();
                do {
                    const double now = target.load(std::memory_order_acquire);
                    rises[o] += static_cast<int>(now > last);
                    last = now;
                } while (running.load(std::memory_order_acquire) > 0);
            });
        }
    }  // join

    REQUIRE(rises == std::vector<int>(kObservers, 0));
    REQUIRE(target.load() == kStart - static_cast<double>((kWritesEach * kWriters) - 1));
    // The last value of all was lowered by its writer, and nothing else
    // can report more successes than it made calls.
    REQUIRE(lowered[kWriters - 1] >= 1);
    for (const int count : lowered) {
        REQUIRE(count <= kWritesEach);
    }
}

TEST_CASE("concurrent publishers give a monotone best objective", "[pool][race]") {
    // The whole publish path under contention: publisher w's n-th solution
    // has objective kStart - (n * kPublishers + w), so every publisher's
    // sequence strictly improves and the publishers leapfrog one another all
    // the way down.  The pool lock in front of the fast lane spaces the
    // publishers out, so a racy fast-lane update is only caught here
    // sometimes (about one run in four); "lower_to keeps a contended atomic
    // monotone" is the test with teeth for that update.  This one checks
    // that the pieces compose: monotone best, final best and version count.
    constexpr int kPublishers = 8;
    constexpr int kObservers = 2;
    constexpr int kPublishesEach = 20000;
    constexpr double kStart = (kPublishesEach + 1.0) * kPublishers;
    const OriginalModel model = line_model();
    ExchangePool pool(model, 8);

    struct Tally {
        int admitted = 0;
        int new_best = 0;
    };
    std::vector<Tally> tallies(kPublishers);
    std::vector<int> rises(kObservers, 0);
    std::atomic<int> running{kPublishers};
    std::latch start(kPublishers + kObservers);
    {
        std::vector<std::jthread> threads;
        threads.reserve(kPublishers + kObservers);
        for (int w = 0; w < kPublishers; ++w) {
            threads.emplace_back([&, w] {
                Tally& tally = tallies[w];
                std::vector<double> x(1);
                start.arrive_and_wait();
                for (int n = 0; n < kPublishesEach; ++n) {
                    x[0] = kStart - static_cast<double>((n * kPublishers) + w);
                    // Both forms, so both reach the fast lane under contention.
                    const PublishResult result =
                        w % 2 == 0 ? pool.publish(w, x) : pool.publish(w, x, x[0]);
                    tally.admitted += static_cast<int>(result == PublishResult::kAccepted ||
                                                       result == PublishResult::kNewBest);
                    tally.new_best += static_cast<int>(result == PublishResult::kNewBest);
                }
                running.fetch_sub(1, std::memory_order_release);
            });
        }
        // Neither the fast lane nor the version may ever move backwards.  A
        // do-while, so each observer looks at least once however the threads
        // are scheduled.
        for (int o = 0; o < kObservers; ++o) {
            threads.emplace_back([&, o] {
                double last_best = kInf;
                std::uint64_t last_version = 0;
                start.arrive_and_wait();
                do {
                    const std::uint64_t version = pool.version();
                    const double best = pool.best_objective();
                    rises[o] += static_cast<int>(best > last_best || version < last_version);
                    last_best = best;
                    last_version = version;
                } while (running.load(std::memory_order_acquire) > 0);
            });
        }
    }  // join

    int admitted = 0;
    int new_best = 0;
    for (const Tally& tally : tallies) {
        admitted += tally.admitted;
        new_best += tally.new_best;
    }
    const double lowest = kStart - static_cast<double>((kPublishesEach * kPublishers) - 1);
    REQUIRE(rises == std::vector<int>(kObservers, 0));
    REQUIRE(pool.best_objective() == lowest);
    REQUIRE(pool.version() == static_cast<std::uint64_t>(admitted));
    // Each kNewBest lowered the fast lane once on its way from +inf down.
    REQUIRE(new_best >= 1);
    REQUIRE(new_best <= admitted);
    REQUIRE(*pool.best_solution() == at(lowest));
    REQUIRE(pool.best_entry().transform([](const ExchangePool::PooledEntry& best) {
        return *best.solution;
    }) == at(lowest));
}

TEST_CASE("a version seen makes the publishes it counts visible", "[pool][race]") {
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
            const std::optional<double> pulled = pull_best(pool, /*worker=*/1, seen, kInf, out);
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

TEST_CASE("pull and crossover read pooled solutions while publishers evict them", "[pool][race]") {
    // Publishers keep a small pool churning, so the entries a reader holds
    // are evicted under it; pullers and crossover readers read them outside
    // the pool lock throughout.  Publisher w's n-th value is kStart -
    // n * kPublishers + w, so a value names its publisher (value mod
    // kPublishers, as kStart is a multiple of it) and is its own objective.
    // Every solution read must be one some publisher wrote, whole: its
    // objective as reported, from the publisher the call promises.  Under
    // ThreadSanitizer a read of a vector freed or written while read fails
    // the run.
    constexpr int kPublishers = 4;
    constexpr int kReaders = 4;
    constexpr int kPublishesEach = 20000;
    constexpr double kStart = (kPublishesEach + 1.0) * kPublishers;
    const OriginalModel model = line_model();
    ExchangePool pool(model, 4);
    const auto publisher_of = [](double x) { return static_cast<int>(std::fmod(x, kPublishers)); };

    struct Tally {
        int reads = 0;
        int wrong = 0;
    };
    std::vector<Tally> tallies(kReaders);
    std::atomic<int> running{kPublishers};
    std::latch start(kPublishers + kReaders);
    {
        std::vector<std::jthread> threads;
        threads.reserve(kPublishers + kReaders);
        for (int w = 0; w < kPublishers; ++w) {
            threads.emplace_back([&, w] {
                std::vector<double> x(1);
                start.arrive_and_wait();
                for (int n = 0; n < kPublishesEach; ++n) {
                    x[0] = kStart - static_cast<double>((n * kPublishers) - w);
                    static_cast<void>(pool.publish(w, x));
                }
                running.fetch_sub(1, std::memory_order_release);
            });
        }
        // Even readers pull as worker r % kPublishers, so the best entry is
        // sometimes their own and is skipped; odd ones draw crossover pairs
        // and keep the last pair across evictions.
        for (int r = 0; r < kReaders; ++r) {
            threads.emplace_back([&, r] {
                Tally& tally = tallies[r];
                std::mt19937_64 rng = seeded(static_cast<std::uint64_t>(r));
                std::vector<double> out;
                SharedSolution a;
                SharedSolution b;
                double held_a = 0.0;
                start.arrive_and_wait();
                do {
                    if (r % 2 == 0) {
                        std::uint64_t seen = 0;
                        const int worker = r % kPublishers;
                        const std::optional<double> pulled =
                            pull_best(pool, worker, seen, kInf, out);
                        if (pulled) {
                            ++tally.reads;
                            tally.wrong += static_cast<int>(out.size() != 1 || out[0] != *pulled ||
                                                            publisher_of(out[0]) == worker);
                        }
                    } else {
                        tally.wrong += static_cast<int>(a != nullptr && (*a)[0] != held_a);
                        if (pool.crossover_pair(rng, a, b)) {
                            ++tally.reads;
                            held_a = (*a)[0];
                            tally.wrong += static_cast<int>(
                                a->size() != 1 || b->size() != 1 || !((*a)[0] < (*b)[0]) ||
                                publisher_of((*a)[0]) == publisher_of((*b)[0]));
                        }
                    }
                } while (running.load(std::memory_order_acquire) > 0);
            });
        }
    }  // join

    int reads = 0;
    for (const Tally& tally : tallies) {
        REQUIRE(tally.wrong == 0);
        reads += tally.reads;
    }
    REQUIRE(reads > 0);
    REQUIRE(pool.best_objective() ==
            kStart - static_cast<double>((kPublishesEach - 1) * kPublishers));
}

TEST_CASE("the root LP slot is written once, with one value per column", "[pool]") {
    const OriginalModel model = line_model();
    ExchangePool pool(model, 4);
    CHECK(pool.root_lp() == nullptr);
    CHECK_FALSE(pool.root_lp_time().has_value());
    CHECK_FALSE(pool.publish_root_lp({1.0, 2.0}));
    CHECK(pool.root_lp() == nullptr);
    CHECK(pool.publish_root_lp(at(1.5)));
    CHECK_FALSE(pool.publish_root_lp(at(2.5)));
    REQUIRE(pool.root_lp() != nullptr);
    CHECK(*pool.root_lp() == at(1.5));
    CHECK(pool.root_lp_time().has_value());
}

TEST_CASE("concurrent root LP publishers: one wins, readers see it whole", "[pool][race]") {
    const OriginalModel model = line_model();
    ExchangePool pool(model, 4);
    constexpr int kPublishers = 4;
    constexpr int kReads = 10000;
    std::latch go(kPublishers + 1);
    std::vector<int> won(kPublishers, 0);
    // A reader that sees the slot must see one publisher's value, never a
    // partial or changing one.
    std::vector<double> seen;
    seen.reserve(kReads);
    {
        std::vector<std::jthread> threads;
        threads.reserve(kPublishers + 1);
        for (int t = 0; t < kPublishers; ++t) {
            threads.emplace_back([&, t] {
                go.arrive_and_wait();
                won[static_cast<std::size_t>(t)] = pool.publish_root_lp(at(t + 1.0)) ? 1 : 0;
            });
        }
        threads.emplace_back([&] {
            go.arrive_and_wait();
            for (int i = 0; i < kReads; ++i) {
                if (const std::vector<double>* x = pool.root_lp()) {
                    seen.push_back(x->front());
                }
            }
        });
    }
    REQUIRE(std::ranges::count(won, 1) == 1);
    const double winner = static_cast<double>(std::ranges::find(won, 1) - won.begin()) + 1.0;
    REQUIRE(pool.root_lp() != nullptr);
    CHECK(pool.root_lp()->front() == winner);
    CHECK(std::ranges::all_of(seen, [winner](double x) { return x == winner; }));
}
