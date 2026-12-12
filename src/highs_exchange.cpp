#include "highs_exchange.h"

#include "api.h"
#include "exchange_pool.h"
#include "lp_data/HConst.h"
#include "lp_data/HighsCallback.h"
#include "race.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <utility>
#include <vector>

namespace mip_concurrent {

ExchangeSide::ExchangeSide(ExchangePool& pool, int worker, ObjSense sense,
                           const ExchangeOptions& options)
    : pool_(pool),
      worker_(worker),
      sense_(sense == ObjSense::kMinimize ? 1.0 : -1.0),
      import_tries_(options.import_tries == 0 ? std::numeric_limits<std::size_t>::max()
                                              : options.import_tries),
      bounds_(options.bounds),
      export_bounds_(options.export_bounds && options.bounds != nullptr),
      continuous_bounds_(options.continuous_bounds),
      bound_strengthening_(options.bound_strengthening),
      reads_pool_(options.reads_pool),
      repair_imports_(options.repair_imports) {
    // A pull offers at most the pool's entries, so this is the most `offers_`
    // ever holds and HiGHS's poll never grows it.
    offers_.reserve(std::min(import_tries_, static_cast<std::size_t>(pool_.capacity())));
    if (bounds_ != nullptr) {
        changes_.reserve(bounds_->num_cols());
    }
}

char incumbent_source(const HighsCallbackOutput& out) {
    return out.mip_solution_source == ' ' ? kUnknownSource : out.mip_solution_source;
}

void ExchangeSide::publish(const HighsCallbackOutput& out) {
    const PublishResult published = [&] {
        const ExchangeTimer timer(counts_.publish_s);
        return pool_.publish(worker_, out.mip_solution, out.objective_function_value,
                             incumbent_source(out));
    }();
    counts_.published += static_cast<std::size_t>(published == PublishResult::kAccepted ||
                                                  published == PublishResult::kNewBest);
    counts_.new_best += static_cast<std::size_t>(published == PublishResult::kNewBest);
    counts_.publish_refused += static_cast<std::size_t>(published == PublishResult::kInvalid);
}

HighsExternalExchange ExchangeSide::hook() {
    HighsExternalExchange hook;
    if (reads_pool_) {
        hook.cutoff = &pool_.best_key_atomic();
        hook.version = &pool_.version_atomic();
        hook.pull = [this](double primal_key, std::vector<double>& x, double& objective) {
            return pull(primal_key, x, objective);
        };
        hook.rejected = [this] { reject(); };
        hook.repair_imports = repair_imports_;
    }
    if (bounds_ != nullptr) {
        hook.bound_version = &bounds_->version_atomic();
        hook.pull_bounds = [this](std::vector<HighsInt>& cols, std::vector<double>& lower,
                                  std::vector<double>& upper) { pull_bounds(cols, lower, upper); };
        if (export_bounds_) {
            hook.export_bounds =
                [this](const std::vector<HighsInt>& cols, const std::vector<double>& lower,
                       const std::vector<double>& upper) { export_bounds(cols, lower, upper); };
            hook.export_continuous = continuous_bounds_;
        }
        hook.bound_strengthening = bound_strengthening_;
    }
    return hook;
}

void ExchangeSide::export_bounds(const std::vector<HighsInt>& cols,
                                 const std::vector<double>& lower,
                                 const std::vector<double>& upper) {
    // Bounds derived under this worker's incumbent as the cutoff hold for
    // every solution better than it; once the pool refused one of its
    // incumbents, the race may hold nothing that good, and they could cut
    // off the race's own optimum.
    if (counts_.publish_refused > 0) {
        return;
    }
    changes_.clear();
    const auto num_cols = static_cast<HighsInt>(bounds_->num_cols());
    for (std::size_t i = 0; i < cols.size(); ++i) {
        if (cols[i] >= 0 && cols[i] < num_cols) {
            changes_.push_back({.col = cols[i], .lower = lower[i], .upper = upper[i]});
        }
    }
    if (!changes_.empty()) {
        bounds_->publish(changes_);
        counts_.bounds_exported += changes_.size();
    }
}

void ExchangeSide::pull_bounds(std::vector<HighsInt>& cols, std::vector<double>& lower,
                               std::vector<double>& upper) {
    cols.clear();
    lower.clear();
    upper.clear();
    changes_.clear();
    bounds_->pull(cursor_, changes_);
    for (const BoundChange& change : changes_) {
        cols.push_back(change.col);
        lower.push_back(change.lower);
        upper.push_back(change.upper);
    }
}

bool ExchangeSide::pull(double primal_key, std::vector<double>& x, double& objective) {
    const double bound = tightened(primal_key);
    if (pool_.pull(worker_, seen_, sense_ * bound, refused_, import_tries_, offers_)) {
        next_offer_ = 0;
    }
    // Offers left from an earlier version are checked against the
    // incumbent again: it may have improved since.
    while (next_offer_ < offers_.size()) {
        ExchangePool::PooledEntry& offer = offers_[next_offer_++];
        if (sense_ * offer.objective < bound) {
            x = *offer.solution;  // the one copy, outside the pool lock
            objective = offer.objective;
            return true;
        }
    }
    return false;
}

void ExchangeSide::reject() {
    if (next_offer_ > 0) {
        const ExchangePool::PooledEntry& offer = offers_[next_offer_ - 1];
        refused_.push_back({.worker = offer.worker, .objective = offer.objective});
    }
}

ExchangeCounts ExchangeSide::finish(const HighsExternalExchange& hook) const {
    ExchangeCounts counts = counts_;
    counts.imported = static_cast<std::size_t>(hook.imports);
    counts.import_rejected = static_cast<std::size_t>(hook.import_rejects);
    counts.import_repairs = static_cast<std::size_t>(hook.import_repairs);
    counts.import_repaired = static_cast<std::size_t>(hook.import_repaired);
    counts.import_repair_s = hook.import_repair_time;
    counts.cutoffs = static_cast<std::size_t>(hook.cutoffs);
    counts.polls = static_cast<std::size_t>(hook.polls);
    counts.cutoff_s = hook.cutoff_time;
    counts.import_s = hook.import_time;
    counts.adopt_s = hook.adopt_time;
    counts.bounds_imported = static_cast<std::size_t>(hook.bounds_imported);
    counts.bound_import_infeasible = static_cast<std::size_t>(hook.bound_import_infeasible);
    counts.bound_export_s = hook.bound_export_time;
    counts.bound_import_s = hook.bound_import_time;
    counts.root_bounds_exported = static_cast<std::size_t>(hook.root_bounds_exported);
    counts.root_bounds_imported = static_cast<std::size_t>(hook.root_bounds_imported);
    return counts;
}

}  // namespace mip_concurrent
