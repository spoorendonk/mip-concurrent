#include "race.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <ctime>
#include <exception>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace mip_concurrent {

std::string_view to_string(WorkerStatus status) {
    switch (status) {
        case WorkerStatus::kOptimal:
            return "optimal";
        case WorkerStatus::kInfeasible:
            return "infeasible";
        case WorkerStatus::kUnbounded:
            return "unbounded";
        case WorkerStatus::kUnboundedOrInfeasible:
            return "unbounded or infeasible";
        case WorkerStatus::kStopped:
            return "stopped";
        case WorkerStatus::kOtherLimit:
            return "other limit";
        case WorkerStatus::kError:
            return "error";
    }
    return "error";
}

bool all_mip_workers_failed(std::span<const WorkerConfig> configs,
                            std::span<const WorkerResult> results) {
    for (std::size_t i = 0; i < configs.size(); ++i) {
        if (configs[i].kind == WorkerKind::kMip && results[i].status != WorkerStatus::kError) {
            return false;
        }
    }
    return true;
}

WorkerResult error_result(WorkerKind kind, double sense, std::string detail) {
    constexpr double kInf = std::numeric_limits<double>::infinity();
    return {.kind = kind,
            .status = WorkerStatus::kError,
            .detail = std::move(detail),
            .primal_bound = sense * kInf,
            .dual_bound = -sense * kInf};
}

namespace {

double cpu_seconds(clockid_t clock) {
    timespec now{};
    if (clock_gettime(clock, &now) != 0) {
        return 0.0;
    }
    return static_cast<double>(now.tv_sec) + (1e-9 * static_cast<double>(now.tv_nsec));
}

}  // namespace

double thread_cpu_seconds() {
    return cpu_seconds(CLOCK_THREAD_CPUTIME_ID);
}

double process_cpu_seconds() {
    return cpu_seconds(CLOCK_PROCESS_CPUTIME_ID);
}

namespace {

// When the race's stop was first requested, relative to its deadline (see
// `race`).
enum class StopStamp { kNone, kEarly, kLate };

// The bodies that have not returned.  Each worker takes itself off once, under
// `mutex_`, and notifies; the race's thread waits for the last, so it wakes
// when that worker is done rather than at the deadline.
class RunningBodies {
public:
    explicit RunningBodies(std::size_t count) : running_(count) {}

    void one_returned() {
        {
            const std::scoped_lock lock(mutex_);
            --running_;
        }
        done_.notify_one();
    }

    // Waits for every body to return, until `until` at the latest; whether
    // they all did.  Calls `tick`, when set, every `kTickPeriod` meanwhile,
    // with `mutex_` released, and passes its exception on.
    bool wait(std::chrono::steady_clock::time_point until, const std::function<void()>& tick) {
        using Clock = std::chrono::steady_clock;
        const auto all_returned = [this] { return running_ == 0; };
        std::unique_lock lock(mutex_);
        while (tick) {
            const Clock::time_point wake = std::min(until, Clock::now() + kTickPeriod);
            if (done_.wait_until(lock, wake, all_returned)) {
                return true;
            }
            if (wake == until) {
                return false;
            }
            lock.unlock();
            tick();
            lock.lock();
        }
        if (until == Clock::time_point::max()) {
            done_.wait(lock, all_returned);
            return true;
        }
        return done_.wait_until(lock, until, all_returned);
    }

private:
    std::mutex mutex_;
    std::condition_variable done_;
    std::size_t running_;
};

}  // namespace

RaceRun race(std::size_t num_workers, double time_limit_s, std::stop_source stop,
             const WorkerBody& body) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline =
        time_limit_s < kNoTimeLimit
            ? Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                 std::chrono::duration<double>(time_limit_s))
            : Clock::time_point::max();
    return race(num_workers, deadline, std::move(stop), body);
}

RaceRun race(std::size_t num_workers, std::chrono::steady_clock::time_point deadline,
             std::stop_source stop, const WorkerBody& body, const std::function<void()>& tick) {
    using Clock = std::chrono::steady_clock;
    const bool limited = deadline != Clock::time_point::max();

    // When the stop was first requested (see `RaceRun::timed_out`).  One
    // requested before the race began is early, with no clock read.
    // Otherwise `on_stop` stamps it, run by whichever thread requests the
    // stop first, inside its `request_stop`, after the token reads as
    // stopped; the first stamp wins (compare-exchange), so the run at
    // construction after a stop already requested changes nothing.  Release
    // there, acquire below, after `stamp`'s destructor, which waits for a
    // callback running on another thread.  What it does not guarantee: a
    // callback not yet started when `stamp` is destroyed never runs.  An
    // outside requester can still be running earlier callbacks (the
    // workers' bridges; libstdc++ runs them last registered first) when
    // every worker has seen the stop and returned.  Unstamped, the wait's
    // own outcome decides below: the workers all returned before the race
    // stopped waiting, or the deadline came first.
    std::atomic<StopStamp> stamped{stop.stop_requested() ? StopStamp::kEarly : StopStamp::kNone};
    const auto on_stop = [&stamped, deadline] {
        StopStamp none = StopStamp::kNone;
        stamped.compare_exchange_strong(
            none, Clock::now() < deadline ? StopStamp::kEarly : StopStamp::kLate,
            std::memory_order_release, std::memory_order_relaxed);
    };
    std::optional<std::stop_callback<decltype(on_stop)>> stamp;
    stamp.emplace(stop.get_token(), on_stop);

    // Element i of each vector is written by worker i's thread only and read
    // here after the join, which orders the two.
    std::vector<WorkerResult> results(num_workers);
    std::vector<std::exception_ptr> errors(num_workers);

    RunningBodies running(num_workers);

    std::vector<std::jthread> threads;
    threads.reserve(num_workers);
    try {
        for (std::size_t i = 0; i < num_workers; ++i) {
            threads.emplace_back([&, i, token = stop.get_token()] {
                // Wall first, so the CPU interval lies inside the wall one.
                const Clock::time_point started = Clock::now();
                const double cpu_started = thread_cpu_seconds();
                try {
                    results[i] = body(i, token);
                } catch (...) {
                    errors[i] = std::current_exception();
                    stop.request_stop();
                }
                results[i].cpu_time_s = thread_cpu_seconds() - cpu_started;
                results[i].thread_time_s =
                    std::chrono::duration<double>(Clock::now() - started).count();
                running.one_returned();
            });
        }
    } catch (...) {
        // A thread failed to start: stop the ones that did, which the
        // `jthread` destructors then join.
        stop.request_stop();
        throw;
    }

    // Whether every worker returned before the wait ended at the deadline.
    bool returned = false;
    std::exception_ptr tick_error;
    try {
        returned = running.wait(deadline, tick);
        if (returned) {
            // Every worker returned on its own: unless a stop was stamped
            // already, the race's own request below ends nothing, and a wake
            // just past the deadline must not stamp it late.
            StopStamp none = StopStamp::kNone;
            stamped.compare_exchange_strong(none, StopStamp::kEarly, std::memory_order_relaxed);
        }
        stop.request_stop();
        running.wait(Clock::time_point::max(), tick);
    } catch (...) {
        tick_error = std::current_exception();
        stop.request_stop();
    }
    threads.clear();  // joins
    stamp.reset();

    errors.push_back(tick_error);
    for (const std::exception_ptr& error : errors) {
        if (error) {
            std::rethrow_exception(error);
        }
    }
    const StopStamp when = stamped.load(std::memory_order_acquire);
    return {.workers = std::move(results),
            .timed_out =
                limited && (when == StopStamp::kLate || (when == StopStamp::kNone && !returned))};
}

}  // namespace mip_concurrent
