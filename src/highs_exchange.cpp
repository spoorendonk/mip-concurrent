#include "highs_exchange.h"

#include "exchange_pool.h"
#include "lp_data/HConst.h"
#include "lp_data/HighsCallback.h"
#include "race.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>

namespace mip_concurrent {

ExchangeSide::ExchangeSide(ExchangePool& pool, int worker, ObjSense sense)
    : pool_(pool), worker_(worker), sense_(sense == ObjSense::kMinimize ? 1.0 : -1.0) {}

void ExchangeSide::on_callback(int callback_type, const HighsCallbackOutput& out,
                               HighsCallbackInput& in) {
    switch (callback_type) {
        case kCallbackMipInterrupt:
            settle(out.mip_primal_bound);
            break;
        case kCallbackMipImprovingSolution:
            publish(out);
            break;
        case kCallbackMipUserSolution:
            supply(out, in);
            break;
        default:
            break;
    }
}

void ExchangeSide::publish(const HighsCallbackOutput& out) {
    settle(out.mip_primal_bound);
    const PublishResult published =
        pool_.publish(worker_, out.mip_solution, out.objective_function_value);
    counts_.published += static_cast<std::size_t>(published == PublishResult::kAccepted ||
                                                  published == PublishResult::kNewBest);
    counts_.new_best += static_cast<std::size_t>(published == PublishResult::kNewBest);
    counts_.publish_refused += static_cast<std::size_t>(published == PublishResult::kInvalid);
}

void ExchangeSide::supply(const HighsCallbackOutput& out, HighsCallbackInput& in) {
    settle(out.mip_primal_bound);
    // Without an incumbent the bound is infinite and stays so: the margin
    // would make it inf - inf, a NaN no objective compares below.
    const double bound = out.mip_primal_bound;
    const double tightened = std::isfinite(bound)
                                 ? bound - (sense_ * kImportMargin * std::max(1.0, std::abs(bound)))
                                 : bound;
    const std::optional<double> pulled = pool_.pull(worker_, seen_, tightened, in.user_solution);
    if (pulled) {
        in.user_has_solution = true;
        pending_ = pulled;
    }
}

void ExchangeSide::settle(double primal_bound) {
    if (!pending_) {
        return;
    }
    const double reached = sense_ * (primal_bound - *pending_);
    const bool accepted = reached <= kImportMargin * std::max(1.0, std::abs(*pending_));
    counts_.imported += static_cast<std::size_t>(accepted);
    counts_.import_rejected += static_cast<std::size_t>(!accepted);
    pending_.reset();
}

ExchangeCounts ExchangeSide::finish(double final_primal_bound) {
    settle(final_primal_bound);
    return counts_;
}

}  // namespace mip_concurrent
