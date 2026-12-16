#include "exchange_pool.h"

#include "incumbent_trace.h"
#include "original_model.h"
#include "rng.h"
#include "solution_pool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <random>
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

// `f` applied to a pointer snapshot of `pool`'s entries, sorted best first:
// the pool lock covers the pointer copies alone, and `f` reads the vectors
// outside it.  The buffer is per thread and per caller (one per `F`), so a
// worker's reads allocate once each, and cleared when `f` returns, so it
// holds no entry alive between reads.
template <typename F>
decltype(auto) read_entries(SolutionPool& pool, F&& f) {
    thread_local std::vector<SolutionPool::EntryRef> entries;
    struct ClearOnExit {
        std::vector<SolutionPool::EntryRef>& entries;
        ~ClearOnExit() { entries.clear(); }
    };
    pool.entry_refs(entries);
    const ClearOnExit clear{entries};
    return std::forward<F>(f)(std::as_const(entries));
}

// `crossover_pair`'s draw, on `entries`, sorted best first.
bool draw_pair(const std::vector<SolutionPool::EntryRef>& entries, std::mt19937_64& rng,
               SharedSolution& a, SharedSolution& b) {
    const std::size_t n = entries.size();
    // The first rank whose worker differs from the best entry's.  Every rank
    // from there on has an entry of another worker above it: rank 0 if its
    // own worker is not the best entry's, this one otherwise.  No rank
    // before it has.
    std::size_t first_other = 1;
    while (first_other < n && entries[first_other].source == entries[0].source) {
        ++first_other;
    }
    if (first_other >= n) {
        return false;
    }
    std::uniform_int_distribution<std::size_t> pick_b(first_other, n - 1);
    const std::size_t j = pick_b(rng);
    const int other = entries[j].source;
    std::size_t candidates = 0;
    for (std::size_t i = 0; i < j; ++i) {
        candidates += entries[i].source != other ? 1 : 0;
    }
    std::uniform_int_distribution<std::size_t> pick_a(0, candidates - 1);
    std::size_t skip = pick_a(rng);
    for (std::size_t i = 0; i < j; ++i) {
        if (entries[i].source == other) {
            continue;
        }
        if (skip == 0) {
            a = entries[i].solution;
            b = entries[j].solution;
            return true;
        }
        --skip;
    }
    return false;  // unreachable: `candidates` counted at least one
}

}  // namespace

ExchangePool::ExchangePool(const OriginalModel& model, int capacity, IncumbentTrace* trace)
    : model_(model),
      sense_(static_cast<double>(model.sense)),
      capacity_(capacity),
      pool_(make_pool(model, capacity)),
      trace_(trace),
      best_key_(std::numeric_limits<double>::infinity()) {}

ExchangePool::~ExchangePool() = default;

PublishResult ExchangePool::publish(int worker, const std::vector<double>& x, char source) {
    const std::optional<double> objective = model_.checked_objective(x);
    if (!objective) {
        return PublishResult::kInvalid;
    }
    return insert(worker, *objective, x, source);
}

PublishResult ExchangePool::publish(int worker, const std::vector<double>& x, double objective,
                                    char source) {
    if (!model_.checked_objective(x, objective)) {
        return PublishResult::kInvalid;
    }
    return insert(worker, objective, x, source);
}

PublishResult ExchangePool::insert(int worker, double objective, const std::vector<double>& x,
                                   char source) {
    const double k = key(objective);
    // The entry is built here, unlocked, so `try_add` holds the pool lock
    // for a pointer insert; `x` was checked before, unlocked too.  The
    // trace's solution files share the vector the pool admitted.
    auto solution = std::make_shared<const std::vector<double>>(x);
    const SolutionPool::AddResult added = pool_->try_add(k, solution, worker);
    if (!added.accepted) {
        return PublishResult::kNotAdmitted;
    }
    // Lower the fast lane to `k` unless someone got it lower first: exactly,
    // since it must equal the pool's best entry.  A new best is one the pool
    // itself counts as one, by more than its 1e-9 relative margin over the
    // last best it counted (`improved_best`, decided under its lock): an
    // objective an ulp below the best is the best found again in another
    // worker's arithmetic, and must not credit a publisher, enter the trace
    // or wake the race's gap check.  With an integer mask the pool refuses
    // such a copy outright (same integer part, not better by the margin);
    // one with another integer part is admitted uncredited.  Against the
    // last counted, not the lowest admitted, a run of ulp steps adds up
    // until one is reported.
    // Not gated on lowering the fast lane: a
    // publish ulps below this one that took the lock after it but lowered the
    // lane first is no new best, so this one is.
    lower_to(best_key_, k);
    const bool new_best = added.improved_best;
    if (new_best && trace_ != nullptr) {
        trace_->record(static_cast<std::size_t>(worker), objective, source, std::move(solution));
    }
    // After the insertion and the fast lane, so a consumer that sees this
    // version sees both.
    version_.fetch_add(1, std::memory_order_release);
    return new_best ? PublishResult::kNewBest : PublishResult::kAccepted;
}

bool ExchangePool::pull(int worker, std::uint64_t& seen, double primal_bound,
                        std::vector<RefusedEntry>& refused, std::size_t max,
                        std::vector<PooledEntry>& out) {
    const std::uint64_t now = version();
    if (now == seen) {
        return false;
    }
    seen = now;
    out.clear();
    const double bound = key(primal_bound);
    if (!(best_key_.load(std::memory_order_acquire) < bound)) {
        refused.clear();
        return true;
    }
    read_entries(*pool_, [&](const std::vector<SolutionPool::EntryRef>& entries) {
        const auto is = [this](const RefusedEntry& r, const SolutionPool::EntryRef& entry) {
            return r.worker == entry.source && key(r.objective) == entry.objective;
        };
        std::erase_if(refused, [&](const RefusedEntry& r) {
            return std::ranges::none_of(
                entries, [&](const SolutionPool::EntryRef& entry) { return is(r, entry); });
        });
        // Entries are sorted best first, so the first one not beating the
        // bound ends the search.
        for (const SolutionPool::EntryRef& entry : entries) {
            if (out.size() == max || !(entry.objective < bound)) {
                break;
            }
            if (entry.source != worker && std::ranges::none_of(refused, [&](const RefusedEntry& r) {
                    return is(r, entry);
                })) {
                out.push_back({.objective = from_key(entry.objective),
                               .worker = entry.source,
                               .solution = entry.solution});
            }
        }
    });
    return true;
}

bool ExchangePool::publish_root_lp(std::vector<double> x) {
    if (std::cmp_not_equal(x.size(), model_.num_col)) {
        return false;
    }
    RootLpState expected = RootLpState::kEmpty;
    if (!root_lp_state_.compare_exchange_strong(expected, RootLpState::kWriting,
                                                std::memory_order_relaxed)) {
        return false;
    }
    root_lp_ = std::move(x);
    root_lp_at_ = std::chrono::steady_clock::now();
    root_lp_state_.store(RootLpState::kReady, std::memory_order_release);
    return true;
}

const std::vector<double>* ExchangePool::root_lp() const {
    return root_lp_state_.load(std::memory_order_acquire) == RootLpState::kReady ? &root_lp_
                                                                                 : nullptr;
}

std::optional<std::chrono::steady_clock::time_point> ExchangePool::root_lp_time() const {
    if (root_lp_state_.load(std::memory_order_acquire) != RootLpState::kReady) {
        return std::nullopt;
    }
    return root_lp_at_;
}

SharedSolution ExchangePool::best_solution() const {
    return read_entries(*pool_, [](const std::vector<SolutionPool::EntryRef>& entries) {
        return entries.empty() ? nullptr : entries.front().solution;
    });
}

std::optional<ExchangePool::PooledEntry> ExchangePool::best_entry() const {
    return read_entries(*pool_, [this](const std::vector<SolutionPool::EntryRef>& entries) {
        if (entries.empty()) {
            return std::optional<PooledEntry>();
        }
        const SolutionPool::EntryRef& best = entries.front();
        return std::optional<PooledEntry>(PooledEntry{.objective = from_key(best.objective),
                                                      .worker = best.source,
                                                      .solution = best.solution});
    });
}

bool ExchangePool::crossover_pair(std::mt19937_64& rng, SharedSolution& a,
                                  SharedSolution& b) const {
    return read_entries(*pool_, [&](const std::vector<SolutionPool::EntryRef>& entries) {
        return draw_pair(entries, rng, a, b);
    });
}

bool ExchangePool::get_restart(Xoshiro256PlusPlus& rng, std::vector<double>& out) {
    return pool_->get_restart(rng, out);
}

}  // namespace mip_concurrent
