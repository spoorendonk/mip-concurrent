#include "incumbent_trace.h"

#include "exchange_pool.h"
#include "original_model.h"

#include <chrono>
#include <cstddef>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace mip_concurrent {

namespace {

// Entries reserved up front, so a race's improvements do not allocate under
// the lock; a race that improves more often than this grows the vector, still
// only on an improvement.
constexpr std::size_t kReservedEntries = 256;

}  // namespace

IncumbentTrace::IncumbentTrace(OriginalModel::Sense sense, Clock::time_point start)
    : sense_(static_cast<double>(sense)), start_(start) {
    entries_.reserve(kReservedEntries);
}

void IncumbentTrace::append_locked(std::size_t worker, double objective) {
    if (!entries_.empty() && !(key(objective) < tightened(key(entries_.back().objective)))) {
        return;
    }
    const double time_s = std::chrono::duration<double>(Clock::now() - start_).count();
    entries_.push_back({.time_s = time_s, .objective = objective, .worker = worker});
}

void IncumbentTrace::record(std::size_t worker, double objective) {
    const std::scoped_lock lock(mutex_);
    append_locked(worker, objective);
}

std::vector<Incumbent> IncumbentTrace::finish(double objective, std::optional<std::size_t> winner) {
    const std::scoped_lock lock(mutex_);
    if (winner) {
        append_locked(*winner, objective);
    }
    return std::move(entries_);
}

}  // namespace mip_concurrent
