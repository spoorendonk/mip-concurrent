#include "race.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <mutex>
#include <span>
#include <stop_token>
#include <string_view>
#include <thread>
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

std::vector<WorkerResult> race(std::size_t num_workers, double time_limit_s, std::stop_source stop,
                               const WorkerBody& body) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start = Clock::now();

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
        if (time_limit_s < kNoTimeLimit) {
            const auto deadline = start + std::chrono::duration_cast<Clock::duration>(
                                              std::chrono::duration<double>(time_limit_s));
            done.wait_until(lock, deadline, all_returned);
        } else {
            done.wait(lock, all_returned);
        }
    }
    stop.request_stop();
    threads.clear();  // joins

    for (const std::exception_ptr& error : errors) {
        if (error) {
            std::rethrow_exception(error);
        }
    }
    return results;
}

}  // namespace mip_concurrent
