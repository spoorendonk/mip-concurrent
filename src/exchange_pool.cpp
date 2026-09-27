#include "exchange_pool.h"

#include "original_model.h"
#include "rng.h"
#include "solution_pool.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mip_concurrent {

namespace {

std::unique_ptr<SolutionPool> make_pool(const OriginalModel& model, int capacity) {
    if (!model.is_consistent()) {
        throw std::invalid_argument("ExchangePool: inconsistent OriginalModel");
    }
    if (capacity < 1) {
        throw std::invalid_argument("ExchangePool: capacity must be at least 1");
    }
    auto pool = std::make_unique<SolutionPool>(capacity);
    // Diversity-aware admission measures Hamming distance on these columns;
    // an empty mask turns it off, as for a pure LP.
    pool->set_integer_mask(model.is_integer);
    return pool;
}

}  // namespace

ExchangePool::ExchangePool(const OriginalModel& model, int capacity)
    : model_(model),
      sense_(static_cast<double>(model.sense)),
      pool_(make_pool(model, capacity)),
      best_key_(std::numeric_limits<double>::infinity()) {}

ExchangePool::~ExchangePool() = default;

PublishResult ExchangePool::publish(int worker, const std::vector<double>& x) {
    const std::optional<double> objective = model_.checked_objective(x);
    if (!objective) {
        return PublishResult::kInvalid;
    }
    return insert(worker, *objective, x);
}

PublishResult ExchangePool::publish_checked(int worker, double objective,
                                            const std::vector<double>& x) {
    if (std::cmp_not_equal(x.size(), model_.num_col) || !std::isfinite(objective) ||
        !std::ranges::all_of(x, [](double v) { return std::isfinite(v); })) {
        return PublishResult::kInvalid;
    }
    return insert(worker, objective, x);
}

PublishResult ExchangePool::insert(int worker, double objective, const std::vector<double>& x) {
    const double k = key(objective);
    // `try_add` holds the pool lock for the insertion alone, which copies `x`
    // into the new entry; `x` was built and checked before, unlocked.
    if (!pool_->try_add(k, x, worker).accepted) {
        return PublishResult::kNotAdmitted;
    }
    // Lower the fast lane to `k` unless someone got it lower first.  The
    // pool's own `improved_best` is not used: it applies a 1e-9 margin, and
    // the fast lane must equal the pool's best entry exactly.
    bool lowered = false;
    double current = best_key_.load(std::memory_order_relaxed);
    while (k < current && !lowered) {
        lowered = best_key_.compare_exchange_weak(current, k, std::memory_order_release,
                                                  std::memory_order_relaxed);
    }
    // After the insertion and the fast lane, so a consumer that sees this
    // version sees both.
    version_.fetch_add(1, std::memory_order_release);
    return lowered ? PublishResult::kNewBest : PublishResult::kAccepted;
}

std::optional<double> ExchangePool::pull(int worker, std::uint64_t& seen, double primal_bound,
                                         std::vector<double>& out) {
    const std::uint64_t now = version();
    if (now == seen) {
        return std::nullopt;
    }
    seen = now;
    const double bound = key(primal_bound);
    if (!(best_key_.load(std::memory_order_acquire) < bound)) {
        return std::nullopt;
    }
    // `SolutionPool` has no accessor for one entry together with its
    // source, so this copies every entry; it runs only when the fast lane
    // says an importable solution exists.  Entries are sorted best first,
    // so the first one not beating the bound ends the search.
    for (SolutionPool::Entry& entry : pool_->sorted_entries()) {
        if (!(entry.objective < bound)) {
            break;
        }
        if (entry.source != worker) {
            out = std::move(entry.solution);
            return from_key(entry.objective);
        }
    }
    return std::nullopt;
}

bool ExchangePool::copy_best(std::vector<double>& out) {
    return pool_->copy_best(out);
}

bool ExchangePool::get_restart(Xoshiro256PlusPlus& rng, std::vector<double>& out) {
    return pool_->get_restart(rng, out);
}

}  // namespace mip_concurrent
