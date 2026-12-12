// The race's mechanism with stand-in workers, no engine: results land by
// index, one stop signal reaches every worker whoever requests it, the time
// limit requests it and is reported only when it, not an earlier stop, ended
// the race, a finished worker does not, and an escaping exception
// stops the rest and reaches the caller.  No wall-clock outcome is asserted.

#include "race.h"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <latch>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

using mip_concurrent::race;
using mip_concurrent::RaceRun;
using mip_concurrent::WorkerResult;
using mip_concurrent::WorkerStatus;

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kWorkers = 4;
constexpr double kUnlimited = mip_concurrent::kNoTimeLimit;

// Blocks until `stop` is requested, then reports it.
WorkerResult wait_for_stop(const std::stop_token& stop) {
    std::mutex mutex;
    std::condition_variable_any woken;
    std::unique_lock lock(mutex);
    woken.wait(lock, stop, [] { return false; });
    return {.status = WorkerStatus::kStopped};
}

}  // namespace

TEST_CASE("race returns each worker's result at its index", "[race]") {
    const std::vector<WorkerResult> results =
        race(kWorkers, kUnlimited, {}, [](std::size_t worker, const std::stop_token&) {
            return WorkerResult{.status = WorkerStatus::kOptimal, .detail = std::to_string(worker)};
        }).workers;
    REQUIRE(results.size() == kWorkers);
    for (std::size_t i = 0; i < kWorkers; ++i) {
        CHECK(results[i].status == WorkerStatus::kOptimal);
        CHECK(results[i].detail == std::to_string(i));
    }
}

TEST_CASE("one stop request ends every worker", "[race]") {
    std::stop_source stop;
    std::latch started(kWorkers);
    // Requests the stop once every worker is inside its body, so each one
    // must see it while running rather than at its start.
    const std::jthread requester([&] {
        started.wait();
        stop.request_stop();
    });
    const std::vector<WorkerResult> results =
        race(kWorkers, kUnlimited, stop, [&](std::size_t, const std::stop_token& token) {
            started.count_down();
            return wait_for_stop(token);
        }).workers;
    for (const WorkerResult& result : results) {
        CHECK(result.status == WorkerStatus::kStopped);
    }
}

TEST_CASE("the time limit requests the stop", "[race]") {
    const std::stop_source stop;
    const RaceRun run = race(kWorkers, 0.0, stop, [](std::size_t, const std::stop_token& token) {
        return wait_for_stop(token);
    });
    CHECK(stop.stop_requested());
    // Nothing else could request it: the race timed out.
    CHECK(run.timed_out);
    for (const WorkerResult& result : run.workers) {
        CHECK(result.status == WorkerStatus::kStopped);
    }
}

TEST_CASE("a stop before the deadline is no time limit, however late the joins", "[race]") {
    // The stop is requested before the race begins, so before any deadline;
    // the limit of zero puts every join after it.  The race reports no time
    // limit, which a check of the clock after the join would.
    std::stop_source stop;
    stop.request_stop();
    const RaceRun run = race(kWorkers, 0.0, stop, [](std::size_t, const std::stop_token& token) {
        return wait_for_stop(token);
    });
    CHECK_FALSE(run.timed_out);
    CHECK(run.workers.size() == kWorkers);
}

TEST_CASE("a stop requested mid-race under a limit is no time limit", "[race]") {
    // A limit far beyond the test: worker 0 requests the stop once every
    // worker is inside its body, the others wait for it.  Neither the race
    // nor its deadline requested the stop, so it did not time out; a race
    // that read a limited run as timed out unless the stop came before it
    // began would report one.
    constexpr double kFarLimit = 1e6;
    std::stop_source stop;
    std::latch started(kWorkers);
    const RaceRun run =
        race(kWorkers, kFarLimit, stop, [&](std::size_t worker, const std::stop_token& token) {
            started.arrive_and_wait();
            if (worker == 0) {
                stop.request_stop();
                return WorkerResult{.status = WorkerStatus::kStopped};
            }
            return wait_for_stop(token);
        });
    CHECK(stop.stop_requested());
    CHECK_FALSE(run.timed_out);
    for (const WorkerResult& result : run.workers) {
        CHECK(result.status == WorkerStatus::kStopped);
    }
}

TEST_CASE("a stop before the deadline is no time limit when the joins come after it", "[race]") {
    // Worker 0 requests the stop before the deadline; every other worker
    // returns only once the deadline has passed, so the race's wait times
    // out with workers still running.  Only the stop's own stamp tells that
    // the stop came first: neither the wait's outcome nor the clock after
    // the join does.  The deadline is near, so the test is short; a machine
    // too slow to reach worker 0 before it skips rather than fails.
    using Clock = std::chrono::steady_clock;
    constexpr auto kAhead = std::chrono::milliseconds(200);
    const Clock::time_point deadline = Clock::now() + kAhead;
    std::stop_source stop;
    std::atomic<bool> requested_in_time{false};
    const RaceRun run =
        race(kWorkers, deadline, stop, [&](std::size_t worker, const std::stop_token&) {
            if (worker == 0 && Clock::now() < deadline) {
                requested_in_time.store(true, std::memory_order_relaxed);
                stop.request_stop();
            }
            std::this_thread::sleep_until(deadline);
            while (Clock::now() < deadline) {
                std::this_thread::yield();
            }
            return WorkerResult{.status = WorkerStatus::kStopped};
        });
    if (!requested_in_time.load(std::memory_order_relaxed)) {
        SKIP("worker 0 started after the deadline");
    }
    CHECK_FALSE(run.timed_out);
}

TEST_CASE("a worker that returns does not stop the others", "[race]") {
    std::latch first_returned(1);
    const std::stop_source stop;
    const RaceRun run =
        race(kWorkers, kUnlimited, stop, [&](std::size_t worker, const std::stop_token& token) {
            if (worker == 0) {
                first_returned.count_down();
                return WorkerResult{.status = WorkerStatus::kOptimal};
            }
            first_returned.wait();
            return WorkerResult{.status = token.stop_requested() ? WorkerStatus::kStopped
                                                                 : WorkerStatus::kOptimal};
        });
    for (const WorkerResult& result : run.workers) {
        CHECK(result.status == WorkerStatus::kOptimal);
    }
    // Requested only once every worker had returned; no limit, no time out.
    CHECK(stop.stop_requested());
    CHECK_FALSE(run.timed_out);
}

TEST_CASE("each worker's result carries its own thread's CPU and wall time", "[race]") {
    // Worker 0 burns a fixed amount of its own CPU, then stops the race;
    // worker 1 sleeps until then.  Bounded by CPU, not by the clock, so the
    // outcome is the same under any load.
    constexpr double kBurn = 0.02;
    std::stop_source stop;
    const RaceRun run =
        race(2, kUnlimited, stop, [&](std::size_t worker, const std::stop_token& token) {
            if (worker == 1) {
                return wait_for_stop(token);
            }
            const double started = mip_concurrent::thread_cpu_seconds();
            while (mip_concurrent::thread_cpu_seconds() - started < kBurn) {
            }
            stop.request_stop();
            return WorkerResult{.status = WorkerStatus::kOptimal};
        });
    const WorkerResult& burner = run.workers[0];
    const WorkerResult& sleeper = run.workers[1];
    CHECK(burner.cpu_time_s >= kBurn);
    // The sleeper's own clock, not the process's: it used almost none.
    CHECK(sleeper.cpu_time_s < burner.cpu_time_s);
}

TEST_CASE("an exception in one worker stops the others and is rethrown", "[race]") {
    const auto body = [](std::size_t worker, const std::stop_token& token) {
        if (worker == 1) {
            throw std::runtime_error("worker 1 failed");
        }
        return wait_for_stop(token);
    };
    REQUIRE_THROWS_AS(race(kWorkers, kUnlimited, {}, body), std::runtime_error);
}

TEST_CASE("the tick runs on the caller's thread while the workers run", "[race]") {
    // The workers return only once the tick has run twice, so a race that
    // does not tick hangs; the tick writes a plain counter, the caller's own.
    const std::thread::id caller = std::this_thread::get_id();
    bool on_caller = true;
    int ticks = 0;
    std::latch ticked(2);
    const RaceRun run = race(
        kWorkers, Clock::time_point::max(), {},
        [&](std::size_t, const std::stop_token&) {
            ticked.wait();
            return WorkerResult{.status = WorkerStatus::kOptimal};
        },
        [&] {
            on_caller = on_caller && std::this_thread::get_id() == caller;
            if (++ticks <= 2) {
                ticked.count_down();
            }
        });
    CHECK(on_caller);
    CHECK(ticks >= 2);
    CHECK_FALSE(run.timed_out);
    CHECK(run.workers.size() == kWorkers);
}

TEST_CASE("the tick goes on past the deadline until the last worker returns", "[race]") {
    // The deadline has passed at the start, so the stop is requested at
    // once; worker 0 returns late, after two ticks that saw the stop.
    const std::stop_source stop;
    std::latch ticked(2);
    int after_stop = 0;
    const RaceRun run = race(
        kWorkers, Clock::now(), stop,
        [&](std::size_t worker, const std::stop_token& token) {
            if (worker == 0) {
                ticked.wait();
            }
            return wait_for_stop(token);
        },
        [&] {
            if (stop.stop_requested() && ++after_stop <= 2) {
                ticked.count_down();
            }
        });
    CHECK(after_stop >= 2);
    CHECK(run.timed_out);
}

TEST_CASE("an exception in the tick stops the workers and is rethrown", "[race]") {
    const std::stop_source stop;
    int ticks = 0;
    const auto tick = [&ticks] {
        ++ticks;
        throw std::runtime_error("tick failed");
    };
    REQUIRE_THROWS_AS(
        race(
            kWorkers, Clock::time_point::max(), stop,
            [](std::size_t, const std::stop_token& token) { return wait_for_stop(token); }, tick),
        std::runtime_error);
    CHECK(stop.stop_requested());
    CHECK(ticks == 1);
}

TEST_CASE("a race has failed when every MIP worker has, whatever the heuristics did", "[race]") {
    using mip_concurrent::WorkerConfig;
    using mip_concurrent::WorkerKind;
    std::vector<WorkerConfig> configs(3);
    configs[2].kind = WorkerKind::kFj;
    std::vector<WorkerResult> results(3);
    results[0].status = WorkerStatus::kError;
    results[1].status = WorkerStatus::kError;
    results[2].status = WorkerStatus::kStopped;  // a heuristic's usual status
    CHECK(mip_concurrent::all_mip_workers_failed(configs, results));

    results[1].status = WorkerStatus::kOptimal;
    CHECK_FALSE(mip_concurrent::all_mip_workers_failed(configs, results));

    // A heuristic's error does not fail a race whose MIP worker succeeded.
    results[2].status = WorkerStatus::kError;
    CHECK_FALSE(mip_concurrent::all_mip_workers_failed(configs, results));
}
