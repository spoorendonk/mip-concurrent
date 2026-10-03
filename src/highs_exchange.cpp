#include "highs_exchange.h"

#include "exchange_pool.h"
#include "lp_data/HConst.h"
#include "lp_data/HighsCallback.h"
#include "race.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <vector>

namespace mip_concurrent {

ExchangeSide::ExchangeSide(ExchangePool& pool, int worker, ObjSense sense, BoundPool* bounds,
                           bool export_bounds)
    : pool_(pool),
      worker_(worker),
      sense_(sense == ObjSense::kMinimize ? 1.0 : -1.0),
      bounds_(bounds),
      export_bounds_(export_bounds && bounds != nullptr) {
    if (bounds_ != nullptr) {
        changes_.reserve(bounds_->num_cols());
    }
}

void ExchangeSide::publish(const HighsCallbackOutput& out) {
    const PublishResult published =
        pool_.publish(worker_, out.mip_solution, out.objective_function_value);
    counts_.published += static_cast<std::size_t>(published == PublishResult::kAccepted ||
                                                  published == PublishResult::kNewBest);
    counts_.new_best += static_cast<std::size_t>(published == PublishResult::kNewBest);
    counts_.publish_refused += static_cast<std::size_t>(published == PublishResult::kInvalid);
}

HighsExternalExchange ExchangeSide::hook() {
    HighsExternalExchange hook;
    hook.cutoff = &pool_.best_key_atomic();
    hook.version = &pool_.version_atomic();
    hook.pull = [this](double primal_key, std::vector<double>& x, double& objective) {
        return pull(primal_key, x, objective);
    };
    if (bounds_ != nullptr) {
        hook.bound_version = &bounds_->version_atomic();
        hook.pull_bounds = [this](std::vector<HighsInt>& cols, std::vector<double>& lower,
                                  std::vector<double>& upper) { pull_bounds(cols, lower, upper); };
        if (export_bounds_) {
            hook.export_bounds =
                [this](const std::vector<HighsInt>& cols, const std::vector<double>& lower,
                       const std::vector<double>& upper) { export_bounds(cols, lower, upper); };
        }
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
    // Without an incumbent the key is +inf and stays so: the margin would
    // make it inf - inf, a NaN no objective compares below.
    const double tightened =
        std::isfinite(primal_key)
            ? primal_key - (kImportMargin * std::max(1.0, std::abs(primal_key)))
            : primal_key;
    const std::optional<double> pulled = pool_.pull(worker_, seen_, sense_ * tightened, x);
    if (!pulled) {
        return false;
    }
    objective = *pulled;
    return true;
}

ExchangeCounts ExchangeSide::finish(const HighsExternalExchange& hook) const {
    ExchangeCounts counts = counts_;
    counts.imported = static_cast<std::size_t>(hook.imports);
    counts.import_rejected = static_cast<std::size_t>(hook.import_rejects);
    counts.cutoffs = static_cast<std::size_t>(hook.cutoffs);
    counts.polls = static_cast<std::size_t>(hook.polls);
    counts.cutoff_s = hook.cutoff_time;
    counts.import_s = hook.import_time;
    counts.bounds_exported = static_cast<std::size_t>(hook.bounds_exported);
    counts.bounds_imported = static_cast<std::size_t>(hook.bounds_imported);
    counts.bound_import_infeasible = static_cast<std::size_t>(hook.bound_import_infeasible);
    counts.bound_export_s = hook.bound_export_time;
    counts.bound_import_s = hook.bound_import_time;
    return counts;
}

}  // namespace mip_concurrent
