#include "race.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <exception>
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

RaceRun race(std::size_t num_workers, double time_limit_s, std::stop_source stop,
             const WorkerBody& body) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start = Clock::now();
    const bool limited = time_limit_s < kNoTimeLimit;
    const Clock::time_point deadline =
        limited ? start + std::chrono::duration_cast<Clock::duration>(
                              std::chrono::duration<double>(time_limit_s))
                : Clock::time_point::max();

    // Whether the stop was first requested before the deadline (see
    // `RaceRun::timed_out`).  A stop requested before the race began is, with
    // no clock read.  Otherwise `stamp` decides, run once by whichever thread
    // requests the stop, inside its `request_stop` (or here, at construction,
    // if that came first).  Release store there, acquire load below, after
    // `stamp`'s destructor, which waits for a callback still running on
    // another thread: a worker can return as soon as it sees the stop,
    // before an outside requester's callback has run.
    std::atomic<bool> stopped_early{stop.stop_requested()};
    const auto note_stop = [&stopped_early, deadline] {
        if (Clock::now() < deadline) {
            stopped_early.store(true, std::memory_order_release);
        }
    };
    std::optional<std::stop_callback<decltype(note_stop)>> stamp;
    stamp.emplace(stop.get_token(), note_stop);

    // Element i of each vector is written by worker i's thread only and read
    // here after the join, which orders the two.
    std::vector<WorkerResult> results(num_workers);
    std::vector<std::exception_ptr> errors(num_workers);

    // `running` counts the bodies that have not returned.  Each worker
    // decrements it once under `mutex` and notifies; this thread waits on it,
    // so it wakes when the last worker is done rather than at the deadline.
    std::mutex mutex;
    std::condition_variable done;
    std::size_t running = num_workers;

    std::vector<std::jthread> threads;
    threads.reserve(num_workers);
    try {
        for (std::size_t i = 0; i < num_workers; ++i) {
            threads.emplace_back([&, i, token = stop.get_token()] {
                try {
                    results[i] = body(i, token);
                } catch (...) {
                    errors[i] = std::current_exception();
                    stop.request_stop();
                }
                {
                    const std::scoped_lock lock(mutex);
                    --running;
                }
                done.notify_one();
            });
        }
    } catch (...) {
        // A thread failed to start: stop the ones that did, which the
        // `jthread` destructors then join.
        stop.request_stop();
        throw;
    }

    {
        std::unique_lock lock(mutex);
        const auto all_returned = [&running] { return running == 0; };
        if (limited) {
            done.wait_until(lock, deadline, all_returned);
        } else {
            done.wait(lock, all_returned);
        }
    }
    stop.request_stop();
    threads.clear();  // joins
    stamp.reset();

    for (const std::exception_ptr& error : errors) {
        if (error) {
            std::rethrow_exception(error);
        }
    }
    return {.workers = std::move(results),
            .timed_out = limited && !stopped_early.load(std::memory_order_acquire)};
}

}  // namespace mip_concurrent
