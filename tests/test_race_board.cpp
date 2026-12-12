// When the race stops and what it reports, without an engine: the gap in
// both senses, which dual bounds count, which worker outcomes are proofs,
// the first stop reason winning, a race of fake workers in which one never
// returns on its own, many MIP workers ending at once, a worker's exception
// kept from the race, and `summarize`'s status rule, solution and bounds.

#include "exchange_pool.h"
#include "original_model.h"
#include "race.h"
#include "race_board.h"

#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <latch>
#include <limits>
#include <new>
#include <optional>
#include <random>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

using mip_concurrent::ExchangePool;
using mip_concurrent::GapLimits;
using mip_concurrent::OriginalModel;
using mip_concurrent::PublishResult;
using mip_concurrent::RaceBoard;
using mip_concurrent::RaceResult;
using mip_concurrent::RaceStatus;
using mip_concurrent::StopReason;
using mip_concurrent::WorkerKind;
using mip_concurrent::WorkerResult;
using mip_concurrent::WorkerStatus;

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr int kCapacity = 10;
using Sense = OriginalModel::Sense;

// One column x in [0, 1e6] with objective x in `sense`, and x >= 1.
OriginalModel line(Sense sense, double tolerance = 1e-6) {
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
            .feasibility_tolerance = tolerance};
}

std::vector<double> at(double x) {
    return {x};
}

WorkerResult worker(WorkerStatus status, double primal = kInf, double dual = -kInf,
                    std::vector<double> solution = {}, std::size_t imported = 0) {
    WorkerResult result;
    result.status = status;
    result.primal_bound = primal;
    result.dual_bound = dual;
    result.solution = std::move(solution);
    result.exchange.imported = imported;
    return result;
}

// A fixed seed, taken as a parameter so bugprone-random-generator-seed,
// armed against predictable seeds in production code, does not read the
// test's intended determinism as a finding.
std::mt19937_64 seeded(std::uint64_t seed) {
    return std::mt19937_64(seed);
}

}  // namespace

TEST_CASE("the gap is HiGHS's", "[board]") {
    using mip_concurrent::relative_gap;
    using mip_concurrent::within_gap;
    CHECK(relative_gap(10.0, 9.0) == 0.1);
    CHECK(relative_gap(-10.0, -11.0) == 0.1);
    CHECK(relative_gap(0.0, 0.0) == 0.0);
    CHECK(relative_gap(0.0, -1.0) == kInf);
    CHECK(relative_gap(kInf, 0.0) == kInf);
    const GapLimits gaps{.relative = 1e-4, .absolute = 1e-6};
    CHECK(within_gap(10.0, 10.0 - 5e-4, gaps));        // relative
    CHECK_FALSE(within_gap(10.0, 10.0 - 2e-3, gaps));  // neither
    CHECK(within_gap(0.0, -5e-7, gaps));               // absolute, where relative is inf
    CHECK_FALSE(within_gap(kInf, 0.0, gaps));
    CHECK_FALSE(within_gap(10.0, -kInf, gaps));
    // Bounds within 1e-9 of zero are zero, as in HiGHS.
    CHECK(relative_gap(1e-10, 5e-11) == 0.0);
    CHECK(relative_gap(1e-10, -1.0) == kInf);
    // A dual past the primal counts as the primal.
    CHECK(relative_gap(10.0, 11.0) == 0.0);
}

TEST_CASE("the board stops on the gap between the pool and the best dual", "[board]") {
    for (const Sense sense : {Sense::kMinimize, Sense::kMaximize}) {
        INFO((sense == Sense::kMinimize ? "min" : "max"));
        // Worse, in the sense: a dual bound lies on this side of the primal.
        const double below = sense == Sense::kMinimize ? -1.0 : 1.0;
        const OriginalModel model = line(sense);
        ExchangePool pool(model, kCapacity);
        std::stop_source stop;
        RaceBoard board(&pool, sense, stop, GapLimits{}, 1);

        // No primal yet: no gap however good the dual.
        board.report_dual(10.0 + (below * 5e-4));
        board.check_gap();
        CHECK_FALSE(stop.stop_requested());

        REQUIRE(pool.publish(0, at(10.0)) == PublishResult::kNewBest);
        board.check_gap();  // 5e-4 / 10 = 5e-5 relative: met
        CHECK(stop.stop_requested());
        CHECK(board.reason() == StopReason::kGapLimit);
    }
}

TEST_CASE("the board keeps only finite, consistent dual bounds, and only raises them", "[board]") {
    // The same story in both senses, mirrored about 8 for a maximisation:
    // `v(x)` is where a minimisation's bound x sits in the model's sense.
    for (const Sense sense : {Sense::kMinimize, Sense::kMaximize}) {
        INFO((sense == Sense::kMinimize ? "min" : "max"));
        const double s = sense == Sense::kMinimize ? 1.0 : -1.0;
        const auto v = [&](double x) { return sense == Sense::kMinimize ? x : 16.0 - x; };
        const OriginalModel model = line(sense);
        ExchangePool pool(model, kCapacity);
        std::stop_source stop;
        RaceBoard board(&pool, sense, stop, GapLimits{}, 1);
        CHECK(board.best_dual() == -s * kInf);

        board.report_dual(s * kInf);  // an emptied tree's
        board.report_dual(std::numeric_limits<double>::quiet_NaN());
        CHECK(board.best_dual() == -s * kInf);

        board.report_dual(v(5.0));
        board.report_dual(v(3.0));  // weaker: kept at 5
        CHECK(board.best_dual() == v(5.0));

        // Past the pool's best by more than the gap tolerance: inconsistent.
        REQUIRE(pool.publish(0, at(8.0)) == PublishResult::kNewBest);
        board.report_dual(v(9.0));
        CHECK(board.best_dual() == v(5.0));
        board.check_gap();
        CHECK_FALSE(stop.stop_requested());
    }
}

TEST_CASE("a dual bound taken before any solution cannot stop past one", "[board]") {
    // 5 was consistent with nothing; the first solution, 3, shows it is not a
    // bound.  Without the check the gap would read 3 - 5 < 0: "met".
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    std::stop_source stop;
    RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 1);
    board.report_dual(5.0);
    REQUIRE(pool.publish(0, at(3.0)) == PublishResult::kNewBest);
    board.check_gap();
    CHECK_FALSE(stop.stop_requested());
}

TEST_CASE("a board without a pool never stops on the gap", "[board]") {
    std::stop_source stop;
    RaceBoard board(nullptr, Sense::kMinimize, stop, GapLimits{.relative = 1.0}, 1);
    board.report_dual(5.0);
    board.check_gap();
    CHECK_FALSE(stop.stop_requested());
}

TEST_CASE("only a worker's proof stops the race, until the last returns", "[board]") {
    struct Case {
        WorkerStatus status;
        bool imported;
        std::optional<StopReason> stops;  // on the first of two workers
    };
    for (const Case c :
         {Case{WorkerStatus::kOptimal, false, StopReason::kOptimal},
          Case{WorkerStatus::kInfeasible, false, StopReason::kInfeasible},
          // Without a solution in the pool, an import can only have been
          // bounds that hold for every feasible solution: still a proof of
          // infeasibility.  With one, the emptied tree proves the pool's
          // best instead (see the summary test below).
          Case{WorkerStatus::kInfeasible, true, StopReason::kInfeasible},
          Case{WorkerStatus::kUnbounded, false, StopReason::kUnbounded},
          Case{WorkerStatus::kUnboundedOrInfeasible, false, StopReason::kUnboundedOrInfeasible},
          Case{WorkerStatus::kUnbounded, true, std::nullopt},
          Case{WorkerStatus::kStopped, false, std::nullopt},
          Case{WorkerStatus::kOtherLimit, false, std::nullopt},
          Case{WorkerStatus::kError, false, std::nullopt}}) {
        INFO(mip_concurrent::to_string(c.status) << (c.imported ? " after an import" : ""));
        std::stop_source stop;
        RaceBoard board(nullptr, Sense::kMinimize, stop, GapLimits{}, 2);
        board.worker_done(c.status, c.imported);
        CHECK(stop.stop_requested() == c.stops.has_value());
        CHECK(board.reason() == c.stops.value_or(StopReason::kNone));
        // The last MIP worker stops the race whatever it ended with, and
        // does not overwrite an earlier reason.
        board.worker_done(WorkerStatus::kError, false);
        CHECK(stop.stop_requested());
        CHECK(board.reason() == c.stops.value_or(StopReason::kWorkersDone));
    }
}

TEST_CASE("infeasibility is no proof from a tighter worker or beside a solution", "[board]") {
    for (const WorkerStatus status :
         {WorkerStatus::kInfeasible, WorkerStatus::kUnboundedOrInfeasible}) {
        INFO(mip_concurrent::to_string(status));
        std::stop_source stop;
        RaceBoard board(nullptr, Sense::kMinimize, stop, GapLimits{}, 2);
        board.worker_done(status, false, /*at_race_tolerance=*/false);
        CHECK_FALSE(stop.stop_requested());
        // Nor after an import: the cutoff it emptied its tree under was
        // judged at the tighter tolerance.
        board.worker_done(status, true, false);
        CHECK(board.reason() == StopReason::kWorkersDone);
    }
    // Infeasible, at the race's tolerance, while the pool holds a solution.
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, at(3.0)) == PublishResult::kNewBest);
    std::stop_source stop;
    RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 2);
    board.worker_done(WorkerStatus::kInfeasible, false);
    CHECK_FALSE(stop.stop_requested());
}

TEST_CASE("a worker below the race's tolerance proves no optimum and bounds nothing", "[board]") {
    std::stop_source stop;
    RaceBoard board(nullptr, Sense::kMinimize, stop, GapLimits{}, 2);
    board.report_dual(5.0, /*at_race_tolerance=*/false);
    CHECK(board.best_dual() == -kInf);
    board.worker_done(WorkerStatus::kOptimal, false, /*at_race_tolerance=*/false);
    CHECK_FALSE(stop.stop_requested());
    board.report_dual(5.0);
    CHECK(board.best_dual() == 5.0);
}

TEST_CASE("the first stop reason wins", "[board]") {
    std::stop_source stop;
    RaceBoard board(nullptr, Sense::kMinimize, stop, GapLimits{}, 1);
    board.stop(StopReason::kGapLimit);
    board.worker_done(WorkerStatus::kOptimal, false);
    CHECK(board.reason() == StopReason::kGapLimit);
}

TEST_CASE("a MIP worker's end stops a worker that never returns on its own", "[board][race]") {
    // Worker 1 stands in for a heuristic worker: it loops until the race's
    // stop.  Worker 0 is the one MIP worker the board counts.
    for (const WorkerStatus mip_status : {WorkerStatus::kOptimal, WorkerStatus::kStopped}) {
        INFO(mip_concurrent::to_string(mip_status));
        std::stop_source stop;
        RaceBoard board(nullptr, Sense::kMinimize, stop, GapLimits{}, 1);
        const std::vector<WorkerResult> results =
            mip_concurrent::race(2, mip_concurrent::kNoTimeLimit, stop,
                                 [&](std::size_t i, const std::stop_token& token) {
                                     WorkerResult result;
                                     if (i == 0) {
                                         result.status = mip_status;
                                         board.worker_done(result.status, false);
                                         return result;
                                     }
                                     while (!token.stop_requested()) {
                                         std::this_thread::yield();
                                     }
                                     result.status = WorkerStatus::kStopped;
                                     return result;
                                 })
                .workers;
        REQUIRE(results.size() == 2);
        CHECK(results[1].status == WorkerStatus::kStopped);
        CHECK(board.reason() == (mip_status == WorkerStatus::kOptimal ? StopReason::kOptimal
                                                                      : StopReason::kWorkersDone));
    }
}

TEST_CASE("a worker that throws leaves the pool's best and the race's result", "[board][race]") {
    // Worker 0, the one MIP worker, publishes and then throws; worker 1, a
    // heuristic, runs until the race's stop and then throws too.  Neither
    // exception reaches the race: each becomes its worker's error, and the
    // MIP worker's still counts down the board, whose stop ends worker 1.
    // Maximising, so the error results' infinities show their sign.
    const OriginalModel model = line(Sense::kMaximize);
    ExchangePool pool(model, kCapacity);
    std::stop_source stop;
    RaceBoard board(&pool, Sense::kMaximize, stop, GapLimits{}, 1);
    mip_concurrent::RaceRun run = mip_concurrent::race(
        2, mip_concurrent::kNoTimeLimit, stop, [&](std::size_t i, const std::stop_token& token) {
            if (i == 0) {
                return board.run_worker(WorkerKind::kMip, [&]() -> WorkerResult {
                    static_cast<void>(pool.publish(0, at(4.0)));
                    throw std::runtime_error("worker 0 ran out of memory");
                });
            }
            return board.run_worker(WorkerKind::kLocalMip, [&]() -> WorkerResult {
                while (!token.stop_requested()) {
                    std::this_thread::yield();
                }
                throw std::bad_alloc();
            });
        });
    CHECK_FALSE(run.timed_out);
    REQUIRE(run.workers.size() == 2);
    for (const WorkerResult& w : run.workers) {
        CHECK(w.status == WorkerStatus::kError);
        CHECK(w.primal_bound == -kInf);
        CHECK(w.dual_bound == kInf);
    }
    CHECK(run.workers[0].kind == WorkerKind::kMip);
    CHECK(run.workers[0].detail.contains("worker 0 ran out of memory"));
    CHECK(run.workers[1].kind == WorkerKind::kLocalMip);
    CHECK(board.reason() == StopReason::kWorkersDone);

    const RaceResult result =
        mip_concurrent::summarize(std::move(run.workers), &pool, model, board, run.timed_out);
    // Every MIP worker failed, so the race did; what the pool holds stays
    // its result.
    CHECK(result.status == RaceStatus::kError);
    CHECK(result.objective == 4.0);
    CHECK(result.solution == at(4.0));
    CHECK(result.winner == std::optional<std::size_t>(0));
}

TEST_CASE("workers ending at once give one workers-done, keep a proof and raise the dual",
          "[board][race]") {
    // kWorkers MIP workers end at once, each first reporting seeded dual
    // bounds and checking the gap, while an observer watches the best dual.
    // Three properties of the board's atomics, whatever the interleaving:
    // - Without a proof, the count of running workers crosses zero exactly
    //   once, at the last: a board counting one more worker than end at once
    //   is not stopped, and the held-back worker's end stops it with
    //   kWorkersDone.  A lost decrement leaves it running; a doubled one
    //   stops it early.  A load-then-store decrement in place of the
    //   `fetch_sub` failed this test in 20 of 20 runs on a 12-thread
    //   machine.
    // - With one worker's proof among them, the reason is that proof: the
    //   prover records it before its own decrement, so the last decrement,
    //   which records kWorkersDone only when no reason is, comes after it.
    // - The best dual never falls and ends at the highest bound reported.
    // The pool's best, 1000, is far above every bound (at most 500), so no
    // gap check stops the race.
    constexpr int kWorkers = 8;
    constexpr int kReportsEach = 2000;
    constexpr int kRounds = 50;
    constexpr double kPrimal = 1000.0;
    constexpr double kDualMax = 500.0;
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(0, at(kPrimal)) == PublishResult::kNewBest);
    std::mt19937_64 seeds = seeded(38);

    for (int round = 0; round < kRounds; ++round) {
        // Even rounds: no proof, one worker held back.  Odd rounds: every
        // worker ends at once, one of them with a proof of optimality.
        const bool with_proof = round % 2 == 1;
        const auto prover = static_cast<int>(seeds() % kWorkers);
        std::stop_source stop;
        RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{},
                        with_proof ? kWorkers : kWorkers + 1);

        std::vector<double> highest(kWorkers, -kInf);
        std::vector<std::uint64_t> worker_seeds(kWorkers);
        for (std::uint64_t& seed : worker_seeds) {
            seed = seeds();
        }
        int falls = 0;
        std::atomic<int> running{kWorkers};
        std::latch start(kWorkers + 1);
        // Every worker ends at once, so the decrements collide every round.
        std::latch end(kWorkers);
        {
            std::vector<std::jthread> threads;
            threads.reserve(kWorkers + 1);
            for (int w = 0; w < kWorkers; ++w) {
                threads.emplace_back([&, w] {
                    std::mt19937_64 random = seeded(worker_seeds[w]);
                    std::uniform_real_distribution<double> dual(0.0, kDualMax);
                    start.arrive_and_wait();
                    for (int n = 0; n < kReportsEach; ++n) {
                        const double bound = dual(random);
                        highest[w] = std::max(highest[w], bound);
                        board.report_dual(bound);
                        board.check_gap();
                    }
                    const bool proves = with_proof && w == prover;
                    end.arrive_and_wait();
                    board.worker_done(proves ? WorkerStatus::kOptimal : WorkerStatus::kStopped,
                                      /*imported=*/proves);
                    running.fetch_sub(1, std::memory_order_release);
                });
            }
            // A do-while, so the observer looks at least once however the
            // threads are scheduled.
            threads.emplace_back([&] {
                double last = -kInf;
                start.arrive_and_wait();
                do {
                    const double now = board.best_dual();
                    falls += static_cast<int>(now < last);
                    last = now;
                } while (running.load(std::memory_order_acquire) > 0);
            });
        }  // join

        INFO("round " << round);
        REQUIRE(falls == 0);
        REQUIRE(board.best_dual() == *std::ranges::max_element(highest));
        if (with_proof) {
            REQUIRE(stop.stop_requested());
            REQUIRE(board.reason() == StopReason::kOptimal);
        } else {
            REQUIRE_FALSE(stop.stop_requested());
            REQUIRE(board.reason() == StopReason::kNone);
            board.worker_done(WorkerStatus::kStopped, false);
            REQUIRE(stop.stop_requested());
            REQUIRE(board.reason() == StopReason::kWorkersDone);
        }
    }
}

TEST_CASE("an optimal proof under a refused incumbent does not end the race", "[board]") {
    // The pool refused one of the worker's incumbents: what it proved
    // optimal, under that incumbent as its cutoff, is not what the race
    // holds.  Neither its optimal nor its infeasible under an import counts;
    // the other worker still runs.
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, at(7.0)) == PublishResult::kNewBest);
    for (const WorkerStatus status : {WorkerStatus::kOptimal, WorkerStatus::kInfeasible}) {
        INFO(mip_concurrent::to_string(status));
        std::stop_source stop;
        RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 2);
        board.worker_done(status, /*imported=*/true, /*at_race_tolerance=*/true,
                          /*incumbent_refused=*/true);
        CHECK_FALSE(stop.stop_requested());
        CHECK(board.reason() == StopReason::kNone);
    }
    // Through `run_worker`, the refusal read off the worker's counts.
    std::stop_source stop;
    RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 2);
    WorkerResult refused = worker(WorkerStatus::kOptimal, 5.0, 5.0, at(5.0));
    refused.exchange.publish_refused = 1;
    static_cast<void>(board.run_worker(WorkerKind::kMip, [&] { return refused; }));
    CHECK_FALSE(stop.stop_requested());
    // The same proof with every incumbent taken ends it.
    refused.exchange.publish_refused = 0;
    static_cast<void>(board.run_worker(WorkerKind::kMip, [&] { return refused; }));
    CHECK(board.reason() == StopReason::kOptimal);
}

TEST_CASE("a worker objective that disagrees with its solution is not reported", "[summary]") {
    // Worker 0 holds x = 5, objective 5, but reports 3: better than the
    // pool's 7 by its own number, not by its point's.  The pool would refuse
    // such a publish, and the summary passes it over likewise.
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, at(7.0)) == PublishResult::kNewBest);
    REQUIRE(pool.publish(0, at(5.0), 3.0) == PublishResult::kInvalid);
    std::stop_source stop;
    const RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 2);
    std::vector<WorkerResult> workers;
    workers.push_back(worker(WorkerStatus::kStopped, 3.0, 1.0, at(5.0)));
    workers.push_back(worker(WorkerStatus::kStopped, 7.0, 1.0, at(7.0)));
    const RaceResult result =
        mip_concurrent::summarize(std::move(workers), &pool, model, board, false);
    CHECK(result.objective == 7.0);
    CHECK(result.solution == at(7.0));
    CHECK(result.winner == std::optional<std::size_t>(1));

    // Without a pool, and with the agreeing worker gone, nothing is left.
    std::vector<WorkerResult> alone;
    alone.push_back(worker(WorkerStatus::kStopped, 3.0, 1.0, at(5.0)));
    const RaceResult none =
        mip_concurrent::summarize(std::move(alone), nullptr, model, board, false);
    CHECK(none.objective == kInf);
    CHECK(none.solution.empty());
    CHECK_FALSE(none.winner);
}

TEST_CASE("a worker infeasible under an imported cutoff makes the pool's best optimal",
          "[board][summary]") {
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, at(7.0)) == PublishResult::kNewBest);
    std::stop_source stop;
    RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 2);
    std::vector<WorkerResult> workers;
    // Worker 0's tree emptied under the cutoff 7 it imported: +inf dual.
    workers.push_back(worker(WorkerStatus::kInfeasible, kInf, kInf, {}, /*imported=*/1));
    workers.push_back(worker(WorkerStatus::kStopped, 7.0, 6.0, at(7.0)));
    for (const WorkerResult& w : workers) {
        board.worker_done(w.status, w.exchange.imported > 0);
    }
    const RaceResult result = mip_concurrent::summarize(std::move(workers), &pool, model, board,
                                                        /*time_limit_reached=*/false);
    CHECK(result.status == RaceStatus::kOptimal);
    CHECK(result.reason == StopReason::kOptimal);
    CHECK(result.objective == 7.0);
    CHECK(result.solution == at(7.0));
    CHECK(result.winner == std::optional<std::size_t>(1));
    // The +inf of the emptied tree is not a bound, and worker 1's 6 is weaker
    // than the proof: the dual bound is the proved objective, as in SCIP.
    CHECK(result.dual_bound == 7.0);
    CHECK(result.gap == 0.0);
}

TEST_CASE("a worker optimal under the pool's cutoff proves the pool's best", "[board][summary]") {
    // Worker 0 kept its own incumbent 9 but searched under the pool's 7 as a
    // cutoff, so its "optimal" 9 proves that nothing beats 7.  HiGHS reports
    // the incumbent as both its bounds, 9 > 7, which is no bound by itself;
    // the proof is read as the better of its objective and the reported one.
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, at(7.0)) == PublishResult::kNewBest);
    std::stop_source stop;
    RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 2);
    std::vector<WorkerResult> workers;
    workers.push_back(worker(WorkerStatus::kOptimal, 9.0, 9.0, at(9.0)));
    workers.back().exchange.cutoffs = 1;
    workers.push_back(worker(WorkerStatus::kStopped, 7.0, 6.0, at(7.0)));
    for (const WorkerResult& w : workers) {
        board.worker_done(w.status, w.exchange.imported > 0 || w.exchange.cutoffs > 0);
    }
    const RaceResult result = mip_concurrent::summarize(std::move(workers), &pool, model, board,
                                                        /*time_limit_reached=*/false);
    CHECK(result.status == RaceStatus::kOptimal);
    CHECK(result.objective == 7.0);
    CHECK(result.dual_bound == 7.0);
    CHECK(result.gap == 0.0);
}

TEST_CASE("a proved optimum whose solution fails the check is not claimed", "[board][summary]") {
    // Worker 0 proved 5 optimal, but its solution fails the final check;
    // what is left to report is the pool's 7, which the proof does not cover.
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, at(7.0)) == PublishResult::kNewBest);
    std::stop_source stop;
    RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 2);
    std::vector<WorkerResult> workers;
    workers.push_back(worker(WorkerStatus::kOptimal, 5.0, 5.0, at(0.0)));  // x >= 1 fails
    workers.push_back(worker(WorkerStatus::kStopped, 7.0, 4.0, at(7.0)));
    for (const WorkerResult& w : workers) {
        board.worker_done(w.status, false);
    }
    const RaceResult result =
        mip_concurrent::summarize(std::move(workers), &pool, model, board, false);
    CHECK(result.reason == StopReason::kOptimal);
    CHECK(result.objective == 7.0);
    CHECK(result.status == RaceStatus::kInterrupted);
    CHECK(result.dual_bound == 5.0);
}

TEST_CASE("the proof raises the dual only when the reported solution is the proved one",
          "[board][summary]") {
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, at(7.0)) == PublishResult::kNewBest);

    SECTION("a worse solution keeps the worker's own bound") {
        // Worker 0 proved 5 within the gap (its bound 4.9996) with a solution
        // that fails the check; 7 is not covered, so the dual stays 4.9996
        // rather than the 5 the proof would claim for its own solution.
        std::stop_source stop;
        RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 2);
        std::vector<WorkerResult> workers;
        workers.push_back(worker(WorkerStatus::kOptimal, 5.0, 4.9996, at(0.0)));
        workers.push_back(worker(WorkerStatus::kStopped, 7.0, 4.0, at(7.0)));
        for (const WorkerResult& w : workers) {
            board.worker_done(w.status, false);
        }
        const RaceResult result =
            mip_concurrent::summarize(std::move(workers), &pool, model, board, false);
        CHECK(result.status == RaceStatus::kInterrupted);
        CHECK(result.dual_bound == 4.9996);
    }
    SECTION("of two proofs, the lower bounds") {
        // Worker 0 proved 6.9997 (solution failing the check), worker 1 proved
        // 7 with the reported solution; both within the gap of 7.  The dual is
        // raised to the lower of the two proofs.
        std::stop_source stop;
        RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 2);
        std::vector<WorkerResult> workers;
        workers.push_back(worker(WorkerStatus::kOptimal, 6.9997, 6.9, at(0.0)));
        workers.push_back(worker(WorkerStatus::kOptimal, 7.0, 6.9, at(7.0)));
        for (const WorkerResult& w : workers) {
            board.worker_done(w.status, false);
        }
        const RaceResult result =
            mip_concurrent::summarize(std::move(workers), &pool, model, board, false);
        CHECK(result.status == RaceStatus::kOptimal);
        CHECK(result.objective == 7.0);
        CHECK(result.dual_bound == 6.9997);
    }
}

namespace {

// What a race reports that stopped on the gap at x = `stopped_on`, its bound
// and the pool's best both that solution's objective, and whose worker 1,
// not yet stopped, then found x = `later`, better, with its own bound `open`
// far off.  Worker 1 publishes `later` (`pooled`) or only returns it.
RaceResult after_gap_stop(const OriginalModel& model, double stopped_on, double later, double open,
                          bool pooled = true) {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double stop_objective = model.checked_objective(at(stopped_on)).value_or(nan);
    const double later_objective = model.checked_objective(at(later)).value_or(nan);
    REQUIRE(std::isfinite(stop_objective));
    REQUIRE(std::isfinite(later_objective));
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(0, at(stopped_on)) == PublishResult::kNewBest);
    std::stop_source stop;
    RaceBoard board(&pool, model.sense, stop, GapLimits{.relative = 0.0}, 2);
    board.report_dual(stop_objective);
    board.check_gap();
    REQUIRE(board.reason() == StopReason::kGapLimit);
    if (pooled) {
        REQUIRE(pool.publish(1, at(later)) != PublishResult::kInvalid);
    }
    std::vector<WorkerResult> workers;
    workers.push_back(
        worker(WorkerStatus::kStopped, stop_objective, stop_objective, at(stopped_on)));
    workers.push_back(worker(WorkerStatus::kStopped, later_objective, open, at(later)));
    const RaceResult result =
        mip_concurrent::summarize(std::move(workers), &pool, model, board, false);
    CHECK(result.objective == later_objective);
    CHECK(result.solution == at(later));
    return result;
}

// `line` with objective `cost` x + `offset`.
OriginalModel scaled_line(Sense sense, double cost, double offset, double tolerance = 1e-6) {
    OriginalModel model = line(sense, tolerance);
    model.col_cost = {cost};
    model.offset = offset;
    return model;
}

}  // namespace

TEST_CASE("a gap stop stands when a solution better by tolerance follows it", "[board][summary]") {
    // #128: one worker's bound meets the pool's best and stops the race; a
    // worker not yet stopped then finds a solution that only the feasibility
    // tolerance lets lie past the bound, here by 5e-5, more than the gaps'
    // slack of 1e-6.
    struct Case {
        Sense sense;
        double offset, stopped_on, later, open;
    };
    for (const Case& c : {Case{Sense::kMinimize, 1e6, 1.0, 1.0 - 5e-7, 9e5},
                          Case{Sense::kMaximize, 0.0, 1e6, 1e6 + 5e-7, 1.1e8}}) {
        const OriginalModel exact = scaled_line(c.sense, 100.0, c.offset, 0.0);
        REQUIRE(exact.checked_objective(at(c.stopped_on)));
        REQUIRE_FALSE(exact.checked_objective(at(c.later)));
        for (const bool pooled : {true, false}) {
            INFO((c.sense == Sense::kMinimize ? "min" : "max") << (pooled ? ", pooled" : ""));
            const RaceResult result = after_gap_stop(scaled_line(c.sense, 100.0, c.offset),
                                                     c.stopped_on, c.later, c.open, pooled);
            CHECK(result.status == RaceStatus::kOptimal);
            CHECK(result.dual_bound == result.objective);
            CHECK(result.gap == 0.0);
        }
    }
}

TEST_CASE("a gap stop contradicted by a better solution is not claimed", "[board][summary]") {
    struct Case {
        const char* name;
        Sense sense;
        double cost, stopped_on, later, open;
    };
    for (const Case& c : {
             Case{"far, min", Sense::kMinimize, 1.0, 100.0, 95.0, 90.0},
             Case{"far, max", Sense::kMaximize, 1.0, 100.0, 105.0, 110.0},
             // Strictly feasible: no tolerance explains it, so 10 was no bound.
             Case{"near, min", Sense::kMinimize, 1.0, 10.0, 10.0 - 1e-5, 9.0},
             Case{"near, max", Sense::kMaximize, 1.0, 10.0, 10.0 + 1e-5, 11.0},
             // Feasible only at the tolerance, but 5 better on 1e7 (5e-7
             // relative): too far to be the same objective found again.
             Case{"scaled by the tolerance", Sense::kMinimize, 1e7, 1.0, 1.0 - 5e-7, 9e6},
         }) {
        INFO(c.name);
        const RaceResult result =
            after_gap_stop(scaled_line(c.sense, c.cost, 0.0), c.stopped_on, c.later, c.open);
        CHECK(result.status == RaceStatus::kInterrupted);
        CHECK(result.dual_bound == c.open);
    }
}

TEST_CASE("the margin of one objective is where a later solution contradicts a gap stop",
          "[board][summary]") {
    for (const Sense sense : {Sense::kMinimize, Sense::kMaximize}) {
        INFO((sense == Sense::kMinimize ? "min" : "max"));
        const double s = sense == Sense::kMinimize ? 1.0 : -1.0;
        const OriginalModel model = line(sense);
        const double bound = 1e5;
        const double open = sense == Sense::kMinimize ? 9e4 : 1.1e5;
        const double margin = s * mip_concurrent::tightened(s * bound);
        const double past = std::nextafter(margin, -s * kInf);
        const RaceResult on = after_gap_stop(model, bound, margin, open);
        CHECK(on.status == RaceStatus::kOptimal);
        CHECK(on.dual_bound == margin);
        const RaceResult beyond = after_gap_stop(model, bound, past, open);
        CHECK(beyond.status == RaceStatus::kInterrupted);
        CHECK(beyond.dual_bound == open);

        // The board judges a running race by the same rule: a bound taken
        // before the solution, and one reported after it.
        for (const double x : {margin, past}) {
            ExchangePool pool(model, kCapacity);
            std::stop_source stop;
            RaceBoard before(&pool, sense, stop, GapLimits{.relative = 0.0}, 1);
            before.report_dual(bound);
            REQUIRE(pool.publish(0, at(x)) == PublishResult::kNewBest);
            before.check_gap();
            CHECK(stop.stop_requested() == (x == margin));
            RaceBoard after(&pool, sense, stop, GapLimits{.relative = 0.0}, 1);
            after.report_dual(bound);
            CHECK(after.best_dual() == (x == margin ? bound : -s * kInf));
        }
    }
}

TEST_CASE("the dual bound of a seat with a refused incumbent holds after a gap stop",
          "[board][summary]") {
    // The race stopped on 100 and reports 95; the seat whose 90 the pool
    // refused still bounds it by 90, and nothing is claimed optimal.
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(0, at(100.0)) == PublishResult::kNewBest);
    std::stop_source stop;
    RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{.relative = 0.0}, 2);
    board.report_dual(100.0);
    board.check_gap();
    REQUIRE(board.reason() == StopReason::kGapLimit);
    REQUIRE(pool.publish(1, at(95.0)) == PublishResult::kNewBest);
    std::vector<WorkerResult> workers;
    workers.push_back(worker(WorkerStatus::kStopped, 90.0, 90.0));
    workers.back().exchange.publish_refused = 1;
    workers.push_back(worker(WorkerStatus::kStopped, 95.0, 80.0, at(95.0)));
    const RaceResult result =
        mip_concurrent::summarize(std::move(workers), &pool, model, board, false);
    CHECK(result.status == RaceStatus::kInterrupted);
    CHECK(result.objective == 95.0);
    CHECK(result.dual_bound == 90.0);
}

TEST_CASE("a gap stop on a solution failing the check is not claimed", "[board][summary]") {
    // The race stopped on 1 - 5e-5, admitted at a loose tolerance; the final
    // check refuses it and leaves 2, which the bound does not cover.  2 is
    // worse than the bound, so this guards the status's gap test, not what
    // counts as contradicting a bound.
    const OriginalModel loose = line(Sense::kMinimize, 1e-4);
    const OriginalModel strict = line(Sense::kMinimize, 1e-6);
    const double stopped_on = 1.0 - 5e-5;
    ExchangePool pool(loose, kCapacity);
    REQUIRE(pool.publish(0, at(stopped_on)) == PublishResult::kNewBest);
    std::stop_source stop;
    const GapLimits gaps{.relative = 0.0};
    RaceBoard board(&pool, Sense::kMinimize, stop, gaps, 2);
    board.report_dual(stopped_on);
    board.check_gap();
    REQUIRE(board.reason() == StopReason::kGapLimit);
    std::vector<WorkerResult> workers;
    workers.push_back(worker(WorkerStatus::kStopped, stopped_on, stopped_on, at(stopped_on)));
    workers.push_back(worker(WorkerStatus::kStopped, 2.0, 0.5, at(2.0)));
    const RaceResult result =
        mip_concurrent::summarize(std::move(workers), &pool, strict, board, false);
    CHECK(result.status == RaceStatus::kInterrupted);
    CHECK(result.objective == 2.0);
    CHECK(result.dual_bound == stopped_on);
}

TEST_CASE("a worker below the race's tolerance adds no bound and no proof to the result",
          "[board][summary]") {
    // Worker 0 runs tighter than the race: its bounds hold only at its own
    // tolerance.  Worker 1, at the race's, bounds the pool's 7 by 6.
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, at(7.0)) == PublishResult::kNewBest);
    const auto tight = [](WorkerResult result) {
        result.at_race_tolerance = false;
        return result;
    };

    SECTION("its dual bound") {
        // 6.9998 is consistent with 7 and would pass for a near-proof; the
        // race's own bound is 6.
        std::stop_source stop;
        RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 2);
        std::vector<WorkerResult> workers;
        workers.push_back(tight(worker(WorkerStatus::kOptimal, 7.0, 6.9998, at(7.0))));
        workers.push_back(worker(WorkerStatus::kStopped, 7.0, 6.0, at(7.0)));
        for (const WorkerResult& w : workers) {
            board.worker_done(w.status, false, w.at_race_tolerance);
        }
        const RaceResult result =
            mip_concurrent::summarize(std::move(workers), &pool, model, board, false);
        CHECK(result.reason == StopReason::kWorkersDone);
        CHECK(result.status == RaceStatus::kInterrupted);
        CHECK(result.dual_bound == 6.0);
    }
    SECTION("its optimum") {
        // Worker 1 proved 7; worker 0 "proved" 6.9996 with a solution the
        // check refuses.  The proved objective is worker 1's alone.
        std::stop_source stop;
        RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 2);
        std::vector<WorkerResult> workers;
        workers.push_back(tight(worker(WorkerStatus::kOptimal, 6.9996, 6.9, at(0.0))));
        workers.push_back(worker(WorkerStatus::kOptimal, 7.0, 6.9, at(7.0)));
        for (const WorkerResult& w : workers) {
            board.worker_done(w.status, false, w.at_race_tolerance);
        }
        const RaceResult result =
            mip_concurrent::summarize(std::move(workers), &pool, model, board, false);
        CHECK(result.reason == StopReason::kOptimal);
        CHECK(result.status == RaceStatus::kOptimal);
        CHECK(result.dual_bound == 7.0);
        CHECK(result.gap == 0.0);
    }
}

TEST_CASE("a dual bound just past the objective is capped at it", "[board][summary]") {
    // 10.0005 is within the slack of 10 (1e-4 relative), so it counts, and
    // is reported as 10: no bound lies past the solution it bounds.
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(0, at(10.0)) == PublishResult::kNewBest);
    std::stop_source stop;
    RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 1);
    std::vector<WorkerResult> workers;
    workers.push_back(worker(WorkerStatus::kStopped, 10.0, 10.0005, at(10.0)));
    const RaceResult result =
        mip_concurrent::summarize(std::move(workers), &pool, model, board, false);
    CHECK(result.dual_bound == 10.0);
    CHECK(result.gap == 0.0);
}

TEST_CASE("infeasible without an import is infeasible", "[board][summary]") {
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    std::stop_source stop;
    RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 1);
    board.worker_done(WorkerStatus::kInfeasible, false);
    std::vector<WorkerResult> workers;
    workers.push_back(worker(WorkerStatus::kInfeasible, kInf, kInf));
    const RaceResult result =
        mip_concurrent::summarize(std::move(workers), &pool, model, board, false);
    CHECK(result.status == RaceStatus::kInfeasible);
    CHECK(result.objective == kInf);
    CHECK(result.dual_bound == kInf);
    CHECK(result.gap == kInf);
    CHECK_FALSE(result.winner);
    CHECK(result.solution.empty());
}

TEST_CASE("a solution failing the final check is not reported", "[board][summary]") {
    // The pool admitted 1 - 5e-5 at a loose tolerance; the final check here
    // is at 1e-6, so the report falls back to the best worker solution that
    // passes it.
    const OriginalModel loose = line(Sense::kMinimize, 1e-4);
    const OriginalModel strict = line(Sense::kMinimize, 1e-6);
    ExchangePool pool(loose, kCapacity);
    REQUIRE(pool.publish(0, at(1.0 - 5e-5)) == PublishResult::kNewBest);
    std::stop_source stop;
    RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 3);
    std::vector<WorkerResult> workers;
    workers.push_back(worker(WorkerStatus::kStopped, 1.0 - 5e-5, 0.5, at(1.0 - 5e-5)));
    workers.push_back(worker(WorkerStatus::kStopped, 3.0, 0.5, at(3.0)));
    workers.push_back(worker(WorkerStatus::kStopped, 2.0, 0.5, at(2.0)));
    const RaceResult result =
        mip_concurrent::summarize(std::move(workers), &pool, strict, board, true);
    CHECK(result.status == RaceStatus::kTimeLimit);
    CHECK(result.winner == std::optional<std::size_t>(2));
    CHECK(result.solution == at(2.0));
    CHECK(result.objective == 2.0);
    CHECK(result.dual_bound == 0.5);
    CHECK(result.gap == 0.75);
}

TEST_CASE("a worker's own solution better than the pool's best is reported", "[board][summary]") {
    // The pool holds 5 from worker 0; worker 1's 4 never reached it (refused,
    // or never published) but passes the check.
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(0, at(5.0)) == PublishResult::kNewBest);
    std::stop_source stop;
    RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 2);
    std::vector<WorkerResult> workers;
    workers.push_back(worker(WorkerStatus::kStopped, 5.0, 1.0, at(5.0)));
    workers.push_back(worker(WorkerStatus::kStopped, 4.0, 1.0, at(4.0)));
    RaceResult result = mip_concurrent::summarize(std::move(workers), &pool, model, board, true);
    CHECK(result.objective == 4.0);
    CHECK(result.solution == at(4.0));
    CHECK(result.winner == std::optional<std::size_t>(1));

    // On a tie the pool's entry, and its publisher, are reported.
    workers.clear();
    workers.push_back(worker(WorkerStatus::kStopped, kInf, 1.0));
    workers.push_back(worker(WorkerStatus::kStopped, 5.0, 1.0, at(5.0)));
    result = mip_concurrent::summarize(std::move(workers), &pool, model, board, true);
    CHECK(result.objective == 5.0);
    CHECK(result.winner == std::optional<std::size_t>(0));
}

TEST_CASE("the reported dual bound is the best consistent one", "[board][summary]") {
    // Mirrored about 10 for a maximisation, as above.
    for (const Sense sense : {Sense::kMinimize, Sense::kMaximize}) {
        INFO((sense == Sense::kMinimize ? "min" : "max"));
        const double s = sense == Sense::kMinimize ? 1.0 : -1.0;
        const auto v = [&](double x) { return sense == Sense::kMinimize ? x : 20.0 - x; };
        const OriginalModel model = line(sense);
        ExchangePool pool(model, kCapacity);
        REQUIRE(pool.publish(0, at(10.0)) == PublishResult::kNewBest);
        std::stop_source stop;
        RaceBoard board(&pool, sense, stop, GapLimits{}, 4);
        board.report_dual(v(8.0));
        std::vector<WorkerResult> workers;
        workers.push_back(worker(WorkerStatus::kStopped, 10.0, v(9.0), at(10.0)));
        workers.push_back(worker(WorkerStatus::kStopped, v(12.0), v(11.0)));  // past 10: ignored
        workers.push_back(worker(WorkerStatus::kError, s * kInf, v(9.5)));    // an error: ignored
        workers.push_back(worker(WorkerStatus::kStopped, s * kInf, -s * kInf));
        const RaceResult result =
            mip_concurrent::summarize(std::move(workers), &pool, model, board, false);
        CHECK(result.status == RaceStatus::kInterrupted);
        CHECK(result.objective == 10.0);
        CHECK(result.winner == std::optional<std::size_t>(0));
        CHECK(result.dual_bound == v(9.0));
    }
}

TEST_CASE("the status follows the board's reason", "[board][summary]") {
    // Each case as the race builds it: the workers report to the board, which
    // records the proofs, and `summarize` reads them off its reason.
    const OriginalModel model = line(Sense::kMinimize);
    const auto status_of = [&](std::vector<WorkerResult> workers, bool time_limit_reached,
                               bool pooled, StopReason gap_stop = StopReason::kNone) {
        ExchangePool pool(model, kCapacity);
        if (pooled) {
            REQUIRE(pool.publish(0, at(4.0)) == PublishResult::kNewBest);
        }
        std::stop_source stop;
        RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, workers.size() + 1);
        if (gap_stop == StopReason::kGapLimit) {
            board.report_dual(4.0);
            board.stop(gap_stop);
        }
        for (const WorkerResult& w : workers) {
            board.worker_done(w.status, w.exchange.imported > 0);
        }
        return mip_concurrent::summarize(std::move(workers), &pool, model, board,
                                         time_limit_reached)
            .status;
    };
    using W = std::vector<WorkerResult>;
    CHECK(status_of(W{worker(WorkerStatus::kOptimal, 4.0, 4.0, at(4.0))}, false, true) ==
          RaceStatus::kOptimal);
    CHECK(status_of(W{worker(WorkerStatus::kStopped)}, true, true, StopReason::kGapLimit) ==
          RaceStatus::kOptimal);
    CHECK(status_of(W{worker(WorkerStatus::kUnbounded)}, false, false) == RaceStatus::kUnbounded);
    CHECK(status_of(W{worker(WorkerStatus::kUnboundedOrInfeasible)}, false, false) ==
          RaceStatus::kUnboundedOrInfeasible);
    // With a solution, unbounded-or-infeasible can only be unbounded.
    CHECK(status_of(W{worker(WorkerStatus::kUnboundedOrInfeasible)}, true, true) ==
          RaceStatus::kUnbounded);
    CHECK(status_of(W{worker(WorkerStatus::kInfeasible)}, false, false) == RaceStatus::kInfeasible);
    CHECK(status_of(W{worker(WorkerStatus::kStopped)}, true, true) == RaceStatus::kTimeLimit);
    CHECK(status_of(W{worker(WorkerStatus::kError), worker(WorkerStatus::kError)}, false, false) ==
          RaceStatus::kError);
    CHECK(status_of(W{worker(WorkerStatus::kOtherLimit)}, false, true) == RaceStatus::kInterrupted);
    // Defensive: the board never records infeasible beside a pooled solution
    // (see `worker_done`), but a reason set so is not reported as infeasible.
    {
        ExchangePool pool(model, kCapacity);
        REQUIRE(pool.publish(0, at(4.0)) == PublishResult::kNewBest);
        std::stop_source stop;
        RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 2);
        board.stop(StopReason::kInfeasible);
        CHECK(mip_concurrent::summarize({worker(WorkerStatus::kStopped)}, &pool, model, board, true)
                  .status == RaceStatus::kTimeLimit);
    }
    // A gap stop without a solution is not optimal.
    CHECK(status_of(W{worker(WorkerStatus::kStopped)}, false, false, StopReason::kGapLimit) ==
          RaceStatus::kInterrupted);
}

TEST_CASE("a heuristic worker's result is neither a proof nor a bound", "[board][summary]") {
    const OriginalModel model = line(Sense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, at(10.0)) == PublishResult::kNewBest);
    std::stop_source stop;
    RaceBoard board(&pool, Sense::kMinimize, stop, GapLimits{}, 1);
    std::vector<WorkerResult> workers;
    workers.push_back(worker(WorkerStatus::kError));
    // A heuristic worker holding the pool's best, and a dual bound it could
    // never prove: at the objective, which would close the gap if taken.
    WorkerResult heuristic = worker(WorkerStatus::kStopped, 10.0, 10.0, at(10.0));
    heuristic.kind = mip_concurrent::WorkerKind::kLocalMip;
    workers.push_back(std::move(heuristic));
    const RaceResult result =
        mip_concurrent::summarize(std::move(workers), &pool, model, board, false);
    // Its only MIP worker failed, so the race did, with the solution kept.
    CHECK(result.status == RaceStatus::kError);
    CHECK(result.objective == 10.0);
    CHECK(result.dual_bound == -kInf);
}

TEST_CASE("the board adds up the nodes of concurrent workers", "[board][race]") {
    constexpr std::size_t kCounters = 4;
    constexpr std::int64_t kCalls = 1000;
    RaceBoard board(nullptr, Sense::kMinimize, {}, {}, kCounters);
    CHECK(board.nodes() == 0);
    std::latch go(kCounters);
    {
        std::vector<std::jthread> threads;
        threads.reserve(kCounters);
        for (std::size_t t = 0; t < kCounters; ++t) {
            threads.emplace_back([&] {
                go.arrive_and_wait();
                for (std::int64_t i = 0; i < kCalls; ++i) {
                    board.count_nodes(3);
                }
            });
        }
    }
    CHECK(board.nodes() == 3 * kCalls * static_cast<std::int64_t>(kCounters));
}
