#include "incumbent_trace.h"

#include "exchange_pool.h"
#include "original_model.h"
#include "solution_files.h"

#include <chrono>
#include <cstddef>
#include <exception>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace mip_concurrent {

namespace {

// Entries reserved up front, so a race's improvements do not allocate under
// the lock; a race that improves more often than this grows the vector, still
// only on an improvement.
constexpr std::size_t kReservedEntries = 256;

}  // namespace

IncumbentTrace::IncumbentTrace(OriginalModel::Sense sense, Clock::time_point start,
                               OnRecord on_record, SolutionFiles* files)
    : sense_(static_cast<double>(sense)),
      start_(start),
      on_record_(std::move(on_record)),
      files_(files) {
    entries_.reserve(kReservedEntries);
}

void IncumbentTrace::append_locked(std::size_t worker, double objective, char source,
                                   std::shared_ptr<const std::vector<double>> solution) {
    if (!entries_.empty() && !(key(objective) < tightened(key(entries_.back().objective)))) {
        return;
    }
    const double time_s = std::chrono::duration<double>(Clock::now() - start_).count();
    entries_.push_back(
        {.time_s = time_s, .objective = objective, .worker = worker, .source = source});
    notify(entries_.back());
    if (files_ != nullptr && solution) {
        files_->post(entries_.size(), entries_.back(), std::move(solution));
    }
}

void IncumbentTrace::notify(const Incumbent& entry) const {
    if (!on_record_) {
        return;
    }
    try {
        on_record_(entry);
    } catch (...) {
        // Unwinding would leave a worker's publish half done, or lose the
        // trace in `finish`: a callback that throws breaks its contract.
        std::terminate();
    }
}

void IncumbentTrace::record(std::size_t worker, double objective, char source,
                            std::shared_ptr<const std::vector<double>> solution) {
    const std::scoped_lock lock(mutex_);
    append_locked(worker, objective, source, std::move(solution));
}

std::vector<Incumbent> IncumbentTrace::since(std::size_t first) const {
    const std::scoped_lock lock(mutex_);
    if (first >= entries_.size()) {
        return {};
    }
    return {std::next(entries_.begin(), static_cast<std::ptrdiff_t>(first)), entries_.end()};
}

std::vector<Incumbent> IncumbentTrace::finish(double objective, std::optional<std::size_t> winner,
                                              std::span<const double> solution) {
    // Copied for the files only.
    std::shared_ptr<const std::vector<double>> kept;
    if (keeps_solutions() && !solution.empty()) {
        kept = std::make_shared<const std::vector<double>>(solution.begin(), solution.end());
    }
    const std::scoped_lock lock(mutex_);
    if (winner) {
        append_locked(*winner, objective, kUnknownSource, std::move(kept));
    }
    return std::move(entries_);
}

}  // namespace mip_concurrent
