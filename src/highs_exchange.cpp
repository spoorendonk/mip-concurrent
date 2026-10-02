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

ExchangeSide::ExchangeSide(ExchangePool& pool, int worker, ObjSense sense)
    : pool_(pool), worker_(worker), sense_(sense == ObjSense::kMinimize ? 1.0 : -1.0) {}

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
    return hook;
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
    return counts;
}

}  // namespace mip_concurrent
