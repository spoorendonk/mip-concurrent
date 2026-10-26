#include "lns.h"

#include "original_model.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace mip_concurrent {

namespace {

// Below this the bandit's weights are rescaled so the largest is 1.  Exp3-IX
// only ever shrinks weights, so a long run could underflow them to zero;
// rescaling every weight by one factor leaves the distribution, all the
// algorithm reads, unchanged.  Not in SCIP, whose heuristic runs too rarely
// for this to matter.
constexpr double kRescaleBelow = 1e-100;

bool is_integer_col(const OriginalModel& model, int col) {
    return static_cast<std::size_t>(col) < model.is_integer.size() &&
           model.is_integer[static_cast<std::size_t>(col)];
}

// The value an integer column is fixed at for solution value `x`: `x`
// rounded and clamped to the column's integral bounds (within the model's
// tolerance, so a bound of 2 - 1e-9 still admits 2); nullopt for a
// non-finite `x` or a column with no integer in its bounds.
std::optional<double> fixing_value(const OriginalModel& model, int col, double x) {
    if (!std::isfinite(x)) {
        return std::nullopt;
    }
    const auto j = static_cast<std::size_t>(col);
    const double lower = std::ceil(model.col_lower[j] - model.feasibility_tolerance);
    const double upper = std::floor(model.col_upper[j] + model.feasibility_tolerance);
    if (lower > upper) {
        return std::nullopt;
    }
    return std::clamp(std::round(x), lower, upper);
}

// Selection sampling (Knuth's Algorithm S): called once for each of
// `remaining` candidates in turn, takes exactly `needed` of them, every
// subset equally likely, with no scratch array.  Decrements both.
bool take(std::mt19937_64& rng, int& needed, int& remaining) {
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    const bool taken = static_cast<double>(remaining) * unit(rng) < static_cast<double>(needed);
    --remaining;
    if (taken) {
        --needed;
    }
    return taken;
}

}  // namespace

double min_improvement_bound(double sense, double cutoff, double dual_bound, double ratio) {
    if (!std::isfinite(cutoff) || ratio == 0.0) {
        return cutoff;
    }
    const double upper = sense * cutoff;
    const double lower = sense * dual_bound;
    double bound = 0.0;
    if (std::isfinite(lower)) {
        bound = ((1.0 - ratio) * upper) + (ratio * lower);
    } else {
        bound = upper >= 0.0 ? (1.0 - ratio) * upper : (1.0 + ratio) * upper;
    }
    return sense * std::min(upper, bound);
}

std::string_view to_string(LnsOperator op) {
    switch (op) {
        case LnsOperator::kMutation:
            return "mutation";
        case LnsOperator::kCrossover:
            return "crossover";
        case LnsOperator::kRins:
            return "rins";
        case LnsOperator::kLocalBranching:
            return "local-branching";
    }
    return "unknown";
}

std::string_view to_string(LnsOutcome outcome) {
    switch (outcome) {
        case LnsOutcome::kImproved:
            return "improved";
        case LnsOutcome::kNoBetter:
            return "no-better";
        case LnsOutcome::kLimit:
            return "limit";
        case LnsOutcome::kStopped:
            return "stopped";
        case LnsOutcome::kError:
            return "error";
    }
    return "unknown";
}

void mutation_fixings(const OriginalModel& model, std::span<const double> reference, double rate,
                      std::mt19937_64& rng, std::vector<Fixing>& out) {
    out.clear();
    out.reserve(static_cast<std::size_t>(model.num_col));
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    for (int col = 0; col < model.num_col; ++col) {
        if (!is_integer_col(model, col)) {
            continue;
        }
        // Drawn for every integer column, fixed or not, so the stream a
        // seed gives does not depend on the reference's values.
        if (!(unit(rng) < rate)) {
            continue;
        }
        if (const std::optional<double> value =
                fixing_value(model, col, reference[static_cast<std::size_t>(col)])) {
            out.push_back({.col = col, .value = *value});
        }
    }
}

namespace {

// SCIP's `neighborhoodFixVariables` (lines 1815-1905) over the agreed
// columns `agreed_value` gives (nullopt for a column not agreed), with n
// integer columns:
//
// - more than floor((rate + unfix_tolerance) * n) agreed: keep
//   floor(rate * n) of them, drawn uniformly (`alnsUnfixVariables`, line
//   1668);
// - fewer than floor((rate - fix_tolerance) * n) agreed: keep every agreed
//   column and fix floor(rate * n) minus that many more to their value in
//   `reference`, drawn uniformly from the rest (`alnsFixMoreVariables`,
//   line 1430);
// - otherwise: exactly the agreed columns.
//
// SCIP ranks the columns to keep or add by variable-graph distance, reduced
// cost and pseudo cost, with a random score only breaking ties; none of
// those exists outside a branch-and-bound engine, so the draw here is the
// random score alone.  `out` is cleared first, in column order, reserved to
// `model.num_col`.
template <typename AgreedValue>
void fix_to_target(const OriginalModel& model, std::span<const double> reference,
                   const AgreedValue& agreed_value, double rate, std::mt19937_64& rng,
                   std::vector<Fixing>& out, double fix_tolerance, double unfix_tolerance) {
    out.clear();
    out.reserve(static_cast<std::size_t>(model.num_col));
    int num_integer = 0;
    int num_agreed = 0;
    for (int col = 0; col < model.num_col; ++col) {
        if (is_integer_col(model, col)) {
            ++num_integer;
            num_agreed += agreed_value(col).has_value() ? 1 : 0;
        }
    }
    // SCIP's targets, truncated as its int casts truncate (lines 1859-1863).
    const double n = num_integer;
    const int target = static_cast<int>(rate * n);
    const int min_fixings = std::max(static_cast<int>((rate - fix_tolerance) * n), 0);
    const int max_fixings = std::min(static_cast<int>((rate + unfix_tolerance) * n), num_integer);

    // How many agreed columns to keep, out of how many; how many others to
    // add from `reference`, out of how many.
    int keep = num_agreed;
    int agreed_left = num_agreed;
    int add = 0;
    int others_left = num_integer - num_agreed;
    if (num_agreed > max_fixings) {
        keep = target;
    } else if (num_agreed < min_fixings) {
        add = std::max(target - num_agreed, 0);
    }

    for (int col = 0; col < model.num_col; ++col) {
        if (!is_integer_col(model, col)) {
            continue;
        }
        if (const std::optional<double> value = agreed_value(col)) {
            if (take(rng, keep, agreed_left)) {
                out.push_back({.col = col, .value = *value});
            }
        } else if (add > 0 && take(rng, add, others_left)) {
            // SCIP skips a reference value outside the column's bounds or
            // fractional (lines 1539-1547); `fixing_value` rounds and clamps
            // instead, which is the same on a feasible `reference`.
            if (const std::optional<double> value =
                    fixing_value(model, col, reference[static_cast<std::size_t>(col)])) {
                out.push_back({.col = col, .value = *value});
            }
        }
    }
}

}  // namespace

void crossover_fixings(const OriginalModel& model, std::span<const double> a,
                       std::span<const double> b, double rate, std::mt19937_64& rng,
                       std::vector<Fixing>& out, double fix_tolerance, double unfix_tolerance) {
    // The agreed value of column `col`, nullopt where `a` and `b` disagree.
    // SCIP compares the raw values within its feasibility tolerance
    // (`fixMatchingSolutionValues`, line 2870); comparing rounded values is
    // the same on integer-feasible solutions.  `a` is SCIP's reference
    // solution: the better of the two drawn parents (`nhRefsolCrossover`,
    // line 3110).
    const auto agreed_value = [&](int col) -> std::optional<double> {
        const auto j = static_cast<std::size_t>(col);
        if (!std::isfinite(a[j]) || !std::isfinite(b[j]) || std::round(a[j]) != std::round(b[j])) {
            return std::nullopt;
        }
        return fixing_value(model, col, a[j]);
    };
    fix_to_target(model, a, agreed_value, rate, rng, out, fix_tolerance, unfix_tolerance);
}

void rins_fixings(const OriginalModel& model, std::span<const double> reference,
                  std::span<const double> lp, double rate, std::mt19937_64& rng,
                  std::vector<Fixing>& out, double fix_tolerance, double unfix_tolerance) {
    // The LP value is fractional where it disagrees, so the raw values are
    // compared, as SCIP compares them, not rounded ones.
    const auto agreed_value = [&](int col) -> std::optional<double> {
        const auto j = static_cast<std::size_t>(col);
        if (!std::isfinite(reference[j]) || !std::isfinite(lp[j]) ||
            std::abs(reference[j] - lp[j]) > model.feasibility_tolerance) {
            return std::nullopt;
        }
        return fixing_value(model, col, reference[j]);
    };
    fix_to_target(model, reference, agreed_value, rate, rng, out, fix_tolerance, unfix_tolerance);
}

void local_branching_fixings(const OriginalModel& model, std::span<const double> reference,
                             double rate, std::mt19937_64& rng, std::vector<Fixing>& out,
                             double fix_tolerance, double unfix_tolerance) {
    const auto none = [](int /*col*/) -> std::optional<double> { return std::nullopt; };
    fix_to_target(model, reference, none, rate, rng, out, fix_tolerance, unfix_tolerance);
}

bool local_branching_row(const OriginalModel& model, std::span<const double> reference,
                         LinearRow& out) {
    // SCIPisEQ's default epsilon.
    static constexpr double kEpsilon = 1e-9;
    // SCIP's distance, a share of the binaries, and its floor (lines 3313,
    // 3270).
    static constexpr double kDistanceShare = 0.2;
    static constexpr double kMinDistance = 2.0;
    static constexpr int kMinBinaries = 4;
    out.cols.clear();
    out.values.clear();
    for (int col = 0; col < model.num_col; ++col) {
        const auto j = static_cast<std::size_t>(col);
        if (is_integer_col(model, col) && model.col_lower[j] == 0.0 && model.col_upper[j] == 1.0) {
            out.cols.push_back(col);
        }
    }
    const auto binaries = static_cast<int>(out.cols.size());
    if (binaries < kMinBinaries) {
        out.cols.clear();
        return false;
    }
    out.values.reserve(out.cols.size());
    out.upper =
        std::max(static_cast<double>(static_cast<int>(kDistanceShare * binaries)), kMinDistance);
    for (const int col : out.cols) {
        if (std::abs(reference[static_cast<std::size_t>(col)]) <= kEpsilon) {
            out.values.push_back(1.0);
        } else {
            out.values.push_back(-1.0);
            out.upper -= 1.0;
        }
    }
    return true;
}

LnsController::LnsController(const LnsParams& params, std::uint64_t seed, bool local_branching)
    : params_(params),
      // Local branching is the last operator, so dropping it is one fewer.
      active_(params.extended_operators ? kOperators - (local_branching ? 0 : 1) : kPaperOperators),
      rng_(seed),
      target_nodes_(params.min_nodes) {
    if (params.min_fixing_rate < 0.0 || params.min_fixing_rate > params.max_fixing_rate ||
        params.max_fixing_rate > 1.0) {
        throw std::invalid_argument("LnsParams: need 0 <= min_fixing_rate <= max_fixing_rate <= 1");
    }
    if (params.min_nodes < 1 || params.min_nodes > params.max_nodes) {
        throw std::invalid_argument("LnsParams: need 1 <= min_nodes <= max_nodes");
    }
    // `resetFixingRate` (line 516): start at the maximum, the smallest
    // neighbourhood, with the full step.
    for (FixingRate& fx : fixing_rates_) {
        fx = {.target = params.max_fixing_rate, .increment = params.fixing_rate_increment};
    }
    // `SCIPbanditResetExp3IX` (bandit_exp3ix.c line 196): unit weights,
    // iteration 1; none for an inactive operator, which is never drawn.
    for (int i = 0; i < active_; ++i) {
        weights_[static_cast<std::size_t>(i)] = 1.0;
    }
    weight_sum_ = active_;
}

double LnsController::fixing_rate(LnsOperator op) const {
    return fixing_rates_[index(op)].target;
}

double LnsController::probability(LnsOperator op) const {
    return weights_[index(op)] / weight_sum_;
}

LnsOperator LnsController::draw() {
    // `SCIPbanditSelectExp3IX` (bandit_exp3ix.c line 85): walk the
    // cumulative distribution; the last active operator takes what is left.
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    const double value = unit(rng_);
    double cumulative = 0.0;
    for (int i = 0; i < active_ - 1; ++i) {
        cumulative += weights_[static_cast<std::size_t>(i)] / weight_sum_;
        if (value <= cumulative) {
            return static_cast<LnsOperator>(i);
        }
    }
    return static_cast<LnsOperator>(active_ - 1);
}

LnsOperator LnsController::choose(const LnsAvailable& available) {
    const auto usable = [&](LnsOperator op) {
        return op == LnsOperator::kMutation || available[index(op)];
    };
    bool others = false;
    for (int i = 1; i < active_; ++i) {
        others = others || usable(static_cast<LnsOperator>(i));
    }
    LnsOperator op = LnsOperator::kMutation;
    for (int tries = 0; tries < active_; ++tries) {
        op = draw();
        if (usable(op)) {
            break;
        }
        update_bandit(op, 0.0);
        op = LnsOperator::kMutation;
        if (!others) {
            break;
        }
    }
    last_ = op;
    return op;
}

void LnsController::record(LnsOperator op, LnsOutcome outcome, double gain, std::int64_t nodes) {
    const std::size_t i = index(op);
    LnsCounts& counts = counts_[i];
    ++counts.tried;
    switch (outcome) {
        case LnsOutcome::kImproved:
            ++counts.improved;
            break;
        case LnsOutcome::kNoBetter:
            ++counts.no_better;
            break;
        case LnsOutcome::kLimit:
            ++counts.limit;
            break;
        case LnsOutcome::kStopped:
        case LnsOutcome::kError:
            return;
    }
    // SCIP's order (lines 2686-2722): the reward is measured first, against
    // the fixing rate and node target the neighbourhood ran with, then the
    // fixing rate, the node target and the bandit are updated.  The share
    // of columns fixed is read as the operator's target rate: SCIP counts
    // the fixings made, which `record` is not given, and a mutation's count
    // has the target as its expectation, a crossover's is within the
    // tolerances of it.
    const double gained = reward(outcome, gain, nodes, fixing_rates_[i].target);
    adapt_fixing_rate(fixing_rates_[i], outcome);
    // SCIP adapts the node target once the heuristic has been called at
    // least once per active neighbourhood (line 2717), counting its calls;
    // here, once per operator, counting the neighbourhoods that adapt.
    ++adaptive_calls_;
    if (adaptive_calls_ >= active_) {
        adapt_node_limit(outcome);
    }
    update_bandit(op, gained);
}

// `updateFixingRate` (line 581), with SCIP's sub-SCIP statuses read as the
// outcomes here:
//
// - kNoBetter is OPTIMAL or INFEASIBLE with no new best (the cutoff makes a
//   neighbourhood with nothing better infeasible): the rate decreases, "make
//   subproblem harder".
// - kImproved is read as OPTIMAL, SOLLIMIT or BESTSOLLIMIT with a new best:
//   the rate decreases.  SCIP leaves the rate alone when a new best came
//   with a NODELIMIT; the outcome does not say which limit, if any, ended an
//   improving sub-solve, so that case decreases here too.
// - kLimit is NODELIMIT or STALLNODELIMIT with no new best: the rate
//   increases, "make the subproblem easier".  SCIP's TIMELIMIT changes
//   nothing, but a sub-SCIP's time limit is what is left of the main solve,
//   while the per-neighbourhood time limit here is an effort limit like the
//   node limit, so it is read as one.
//
// Issue #21 words this the other way round ("rises when neighbourhoods solve
// quickly with nothing better and falls when the sub-solve hits its
// limits"); SCIP's source is followed.  Every adaptive outcome then decays
// the step, as SCIP decays it after every status (line 623).
void LnsController::adapt_fixing_rate(FixingRate& fx, LnsOutcome outcome) const {
    switch (outcome) {
        case LnsOutcome::kImproved:
        case LnsOutcome::kNoBetter:
            fx.target = std::max(fx.target - fx.increment, params_.min_fixing_rate);
            break;
        case LnsOutcome::kLimit:
            fx.target = std::min(fx.target + fx.increment, params_.max_fixing_rate);
            break;
        case LnsOutcome::kStopped:
        case LnsOutcome::kError:
            return;
    }
    // `updateFixingRateIncrement` (line 544).
    fx.increment =
        std::max(fx.increment * params_.fixing_rate_decay, params_.min_fixing_rate_increment);
}

// `updateTargetNodeLimit` (line 650) and `increaseTargetNodeLimit` (line 628):
// only a node limit hit with no new best grows the target.  kLimit covers the
// neighbourhood's own time limit too, which SCIP does not have (its sub-SCIP
// runs on the main solve's remaining time, whose TIMELIMIT adapts nothing):
// a time-out is read as an effort limit here, as in the fixing-rate rule, so
// it grows the target as well, up to `max_nodes`.
//
// SCIP's target node count is the least node budget a sub-SCIP must be
// given to run at all, and the budget itself is a share of the main
// solve's nodes (`determineLimits`, line 1973).  A dedicated LNS worker has
// no main tree to take a share of, and always runs, so the target is read
// as the sub-solve's node limit itself.
void LnsController::adapt_node_limit(LnsOutcome outcome) {
    if (outcome != LnsOutcome::kLimit) {
        return;
    }
    target_nodes_ =
        static_cast<std::int64_t>(static_cast<double>(target_nodes_) * params_.node_factor) + 1;
    target_nodes_ = std::min(target_nodes_, params_.max_nodes);
}

// `getReward` (line 2074).
double LnsController::reward(LnsOutcome outcome, double gain, std::int64_t nodes,
                             double fixed_share) const {
    // Every fixed column is assumed to shrink the sub-problem linearly.
    const double used_nodes = static_cast<double>(nodes) * (1.0 - fixed_share);
    if (outcome == LnsOutcome::kImproved) {
        const double closed_gap = std::clamp(gain, 0.0, 1.0);
        double value = params_.reward_control + ((1.0 - params_.reward_control) * closed_gap);
        if (params_.scale_by_effort) {
            value /= (used_nodes / 100.0) + 1.0;
        }
        return params_.reward_baseline + ((1.0 - params_.reward_baseline) * value);
    }
    const double penalty = std::max(0.0, 1.0 - (used_nodes / static_cast<double>(target_nodes_)));
    return params_.reward_baseline * penalty;
}

// `SCIPbanditUpdateExp3IX` (bandit_exp3ix.c line 148).
void LnsController::update_bandit(LnsOperator op, double reward) {
    const std::size_t i = index(op);
    const double k = active_;
    const double gamma = std::sqrt(std::log(k) / (4.0 * static_cast<double>(iteration_) * k));
    const double eta = 2.0 * gamma;
    const double prob = weights_[i] / weight_sum_;
    const double loss = (1.0 - reward) / (prob + gamma);
    weight_sum_ -= weights_[i];
    weights_[i] *= std::exp(-eta * loss);
    weight_sum_ += weights_[i];
    ++iteration_;
    if (weight_sum_ < kRescaleBelow) {
        const double largest = *std::ranges::max_element(weights_);
        weight_sum_ = 0.0;
        for (double& w : weights_) {
            w /= largest;
            weight_sum_ += w;
        }
    }
}

}  // namespace mip_concurrent
