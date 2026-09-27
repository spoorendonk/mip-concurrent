#pragma once

// The race: K workers solve the same model, each on a thread of its own, until
// each finishes or the one shared stop signal is requested.  Nothing here
// knows the engine; a worker is a callable returning a `WorkerResult`, and the
// worker adapter supplies it.

#include <cstddef>
#include <functional>
#include <limits>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace mip_concurrent {

// One engine option as a name and its textual value, the form an options file
// holds.  The worker adapter parses the value for the engine.
struct OptionSetting {
    std::string name;
    std::string value;
};

// The race's optimality tolerances, as HiGHS's `mip_rel_gap` and
// `mip_abs_gap`, whose defaults these are.  Held race-wide: each MIP worker
// runs with them too, and a config may not set its own.
struct GapLimits {
    double relative = 1e-4;
    double absolute = 1e-6;
};

// What sets one worker apart from the others.  A settings portfolio fills one
// per worker (see portfolio.h).
struct WorkerConfig {
    // The portfolio seat the worker takes, for reports; may be empty.
    std::string name;
    // The engine's random seed, non-negative.
    int seed = 0;
    // Applied on top of the engine's defaults, in order.
    std::vector<OptionSetting> options;
    // The worker's own log file; empty turns its output off.
    std::string log_file;
};

enum class WorkerStatus {
    kOptimal,
    kInfeasible,
    kUnbounded,
    kUnboundedOrInfeasible,
    // The race's stop signal or its time limit ended the solve.
    kStopped,
    // A limit among the worker's own options ended it (nodes, solutions,
    // iterations, objective bound or target, memory).
    kOtherLimit,
    kError,
};

std::string_view to_string(WorkerStatus status);

// One worker's traffic through the race's solution exchange; all zero when
// the race has none.  Publishes count what the pool admitted, imports what
// the worker supplied to its engine, split by whether the engine adopted it.
struct ExchangeCounts {
    std::size_t published = 0;
    // Of `published`, those that improved the pool's best objective.
    std::size_t new_best = 0;
    // Solutions the pool refused as failing its check.
    std::size_t publish_refused = 0;
    std::size_t imported = 0;
    std::size_t import_rejected = 0;
};

// What one worker leaves behind.  Written by that worker's thread only, read
// by the caller of `race` after every thread has joined.
struct WorkerResult {
    WorkerStatus status = WorkerStatus::kError;
    // The engine's own status text, or what went wrong.
    std::string detail;
    // Objective values in the model's own sense, offset included.  Without a
    // solution the primal bound is +inf when minimizing and -inf when
    // maximizing; without a proven bound the dual bound is the opposite
    // infinity.
    double primal_bound = std::numeric_limits<double>::infinity();
    double dual_bound = -std::numeric_limits<double>::infinity();
    // The best solution in the original model's space; empty without one.
    std::vector<double> solution;
    double run_time_s = 0.0;
    ExchangeCounts exchange;
};

// Runs on worker `worker`'s own thread.  It must return soon after `stop` is
// requested.
using WorkerBody = std::function<WorkerResult(std::size_t worker, std::stop_token stop)>;

// About 31 years, and still well inside the steady clock's range, so a
// deadline built from a smaller limit cannot overflow.
inline constexpr double kNoTimeLimit = 1e9;

// Runs `body(i, stop)` for every i in [0, num_workers), each on a thread of
// its own, and returns the results by index once every call has returned.
// `stop` is the race's one stop signal: it is requested once `time_limit_s`
// has passed, and whoever else holds it may request it earlier.  A limit of
// `kNoTimeLimit` or more is no limit.  An exception escaping a body requests
// the stop, and the first such exception by worker index is rethrown here
// after every thread has joined.
std::vector<WorkerResult> race(std::size_t num_workers, double time_limit_s, std::stop_source stop,
                               const WorkerBody& body);

}  // namespace mip_concurrent
