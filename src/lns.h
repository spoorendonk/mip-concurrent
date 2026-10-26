#pragma once

// Large neighbourhood search (Race, Exchange, Improve, section 2.3): the
// engine-free half of the LNS worker.  Which neighbourhood to try next, which
// columns it fixes, and how the neighbourhood's size and the operator choice
// adapt to the outcomes of earlier sub-solves.  The sub-solve itself is the
// worker adapter's (highs_lns_worker.h).
//
// The paper gives no fixing rate, operator choice or sub-MIP limits.  The
// reading taken here is SCIP's adaptive LNS (`src/scip/heur_alns.c` and
// `src/scip/bandit_exp3ix.c` at scipopt/scip commit a01de2cf; line numbers
// below refer to that commit): a target fixing rate per operator, a target
// node limit, and an Exp3-IX bandit choosing the operator.  Every place
// where SCIP's machinery has no counterpart here is a documented reading
// beside the code that takes it.

#include "race.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <string_view>
#include <vector>

namespace mip_concurrent {

struct OriginalModel;

// How a neighbourhood is built from pooled solutions.
enum class LnsOperator {
    // Each integer column fixed, independently with the target fixing rate,
    // to its rounded value in the reference solution.
    kMutation,
    // The integer columns on which two pooled solutions from different
    // workers agree, fixed to that value, brought to the target fixing rate
    // as SCIP does (see `crossover_fixings`).
    kCrossover,
    // An extension beyond the paper (#54), with `LnsParams::extended_operators`:
    // SCIP ALNS's RINS, the integer columns on which the pool's best and the
    // root LP solution agree (see `rins_fixings`).
    kRins,
    // An extension beyond the paper (#54), with `LnsParams::extended_operators`:
    // SCIP ALNS's local branching, a row bounding the distance from the pool's
    // best on the binary columns (see `local_branching_row`).  Taken in place
    // of SCIP's proximity neighbourhood, which replaces the objective that
    // the sub-solve's cutoff, outcome and publishes read.
    kLocalBranching,
};

// Which operators can build a neighbourhood now, indexed by `LnsOperator`.
// Mutation always can, whatever its entry says.
using LnsAvailable = std::array<bool, kLnsOperators>;

// How one sub-solve ended, as the adaptation reads it.
enum class LnsOutcome {
    // It found a solution better than the pool's best, and published it.
    kImproved,
    // It proved the neighbourhood holds nothing better than the cutoff.
    kNoBetter,
    // It hit its node or time limit without improving.
    kLimit,
    // The race's stop ended it; it says nothing about the neighbourhood.
    kStopped,
    // The engine failed; it says nothing about the neighbourhood either.
    kError,
};

// One fixing: column `col` of the original model fixed at `value`.
struct Fixing {
    int col = 0;
    double value = 0.0;
};

// "mutation", "crossover", "rins", "local-branching".
std::string_view to_string(LnsOperator op);
// "improved", "no-better", "limit", "stopped", "error".
std::string_view to_string(LnsOutcome outcome);

// Every tunable of the LNS worker's adaptation.  Defaults are SCIP's ALNS
// defaults unless said otherwise.
struct LnsParams {
    // Bounds of each operator's target fixing rate, the share of integer
    // columns a neighbourhood fixes.  SCIP: `minfixingrate` 0.3 and
    // `maxfixingrate` 0.9 for both mutation and crossover (lines 166-167,
    // 181-182).  The rate starts at the maximum, "the most conservative
    // value" (`resetFixingRate`, line 526).
    double min_fixing_rate = 0.3;
    double max_fixing_rate = 0.9;
    // The step the rate moves by, its geometric decay applied after every
    // adaptive outcome, and the step's floor.  SCIP: FIXINGRATE_STARTINC
    // 0.2, FIXINGRATE_DECAY 0.75 (lines 144-145), LRATEMIN 0.01 (line 98).
    double fixing_rate_increment = 0.2;
    double fixing_rate_decay = 0.75;
    double min_fixing_rate_increment = 0.01;
    // How far a crossover's agreed share may miss the target rate before it
    // is filled up or cut down to it.  SCIP: `fixtol`, `unfixtol` 0.1
    // (lines 123-124).
    double fix_tolerance = 0.1;
    double unfix_tolerance = 0.1;
    // The sub-solve's node limit: starts at `min_nodes`, grows by
    // `node_factor` (times, plus one) on every node limit hit without
    // improvement, never past `max_nodes`.  SCIP: `minnodes` 50, `maxnodes`
    // 5000, `targetnodefactor` 1.05 (lines 94-97).
    std::int64_t min_nodes = 50;
    std::int64_t max_nodes = 5000;
    double node_factor = 1.05;
    // The sub-solve's time limit (`HeuristicSettings::lns_time_limit_s`).
    // Fixed, not adapted.
    double time_limit_s = HeuristicSettings{}.lns_time_limit_s;
    // The sub-solve's minimum improvement over the cutoff
    // (`HeuristicSettings::lns_min_improve`, see `min_improvement_bound`).
    // SCIP: `minimprove` 0.01, not adapted by default (`adjustminimprove`
    // FALSE, lines 106-110); 0 is the pool's best itself (issue #20).
    double min_improve = HeuristicSettings{}.lns_min_improve;
    // Whether the sub-solve follows the pool's best while it runs
    // (`HeuristicSettings::lns_live_cutoff`).
    bool live_cutoff = HeuristicSettings{}.lns_live_cutoff;
    // Whether the bandit also chooses RINS and local branching
    // (`HeuristicSettings::lns_extended_operators`); off, it chooses between
    // mutation and crossover alone, the paper's two.
    bool extended_operators = HeuristicSettings{}.lns_extended_operators;
    // The bandit's reward (`getReward`, lines 2074-2145): an improving
    // neighbourhood earns `reward_control` for finding a new best plus the
    // rest for the gap it closed, divided by its effort when
    // `scale_by_effort`, then rescaled into [`reward_baseline`, 1]; one with
    // nothing earns up to `reward_baseline`, less the more nodes it spent.
    // SCIP: `rewardcontrol` 0.8, `rewardbaseline` 0.5, `scalebyeffort` TRUE
    // (lines 118-122).
    double reward_control = 0.8;
    double reward_baseline = 0.5;
    bool scale_by_effort = true;
};

// The objective bound a sub-solve searches below, in the model's sense
// (`sense` 1 minimising, -1 maximising), for the pool's best `cutoff` and
// the race's best dual bound `dual_bound`, both in that sense with the
// offset: SCIP's sub-SCIP cutoff (`setupSubScip`, lines 2254-2268), in
// minimisation form (1 - r) * upper + r * lower, or without a finite lower
// bound (1 - r) * upper for a nonnegative upper and (1 + r) * upper for a
// negative one, never past the cutoff.  SCIP also subtracts its summation
// epsilon from the cutoff and floors the bound for an integral objective;
// this function cannot, not knowing whether the objective is integral, and
// HiGHS takes its `objective_bound` as is, so for an integral objective the
// bound prunes less than SCIP's (it is never wrong: no solution is lost).
// A live cutoff, applied whenever the pool's best improves, replaces the
// bound with that best, rounded, without the margin.  `cutoff` infinite
// (no pooled solution) or `ratio` 0: `cutoff` itself.
double min_improvement_bound(double sense, double cutoff, double dual_bound, double ratio);

// Mutation: each integer column of `model` (`model.is_integer`) fixed
// independently with probability `rate` to its rounded value in
// `reference`, clamped to the column's integral bounds.  Continuous columns
// are never fixed, nor is an integer column without an integer in its
// bounds.  `out` is cleared first and holds the fixings in column order; it
// is reserved to `model.num_col`, so a reused vector allocates only once.
//
// Independent draws are issue #20's reading of the paper ("fix each integer
// variable independently, with probability alpha").  SCIP's mutation
// (`varFixingsMutation`, lines 3166-3237) instead fixes exactly
// floor(rate * n) + 1 columns drawn without replacement; the expected share
// is the same, the count here varies binomially around it.
void mutation_fixings(const OriginalModel& model, std::span<const double> reference, double rate,
                      std::mt19937_64& rng, std::vector<Fixing>& out);

// Crossover: the integer columns on which `a` and `b` agree (the same
// rounded value), fixed to that value clamped to the column's integral
// bounds, then brought to the target rate as SCIP brings every
// neighbourhood to it (`neighborhoodFixVariables`, lines 1815-1905).  With
// n integer columns:
//
// - more than floor((rate + unfix_tolerance) * n) agreed: keep
//   floor(rate * n) of them, drawn uniformly (`alnsUnfixVariables`, line
//   1668);
// - fewer than floor((rate - fix_tolerance) * n) agreed: keep every agreed
//   column and fix floor(rate * n) minus that many more to their value in
//   `a`, drawn uniformly from the rest (`alnsFixMoreVariables`, line 1430,
//   with `a` as SCIP's reference solution: the better of the two drawn
//   parents, `nhRefsolCrossover`, line 3110);
// - otherwise: exactly the agreed columns.
//
// SCIP ranks the columns to keep or add by variable-graph distance, reduced
// cost and pseudo cost, with a random score only breaking ties; none of
// those exists outside a branch-and-bound engine, so the draw here is the
// random score alone.  `out` is cleared first, in column order, reserved as
// in `mutation_fixings`.  `a` and `b` must have `model.num_col` entries.
void crossover_fixings(const OriginalModel& model, std::span<const double> a,
                       std::span<const double> b, double rate, std::mt19937_64& rng,
                       std::vector<Fixing>& out, double fix_tolerance = LnsParams{}.fix_tolerance,
                       double unfix_tolerance = LnsParams{}.unfix_tolerance);

// RINS (#54, an extension beyond the paper): the integer columns on which
// `reference` and the root LP solution `lp` agree within the model's
// feasibility tolerance, fixed to `reference`'s value clamped to the
// column's integral bounds, then brought to the target rate as
// `crossover_fixings` brings its agreed columns, with `reference` filling
// up.  SCIP's `varFixingsRins` (line 2936) compares the incumbent with the
// current node's LP solution through `fixMatchingSolutionValues` (line
// 2870, SCIPisFeasZero of the difference); the only LP solution the race
// shares is the root's (`ExchangePool::root_lp`), so that is the one read.
// `reference` and `lp` must have `model.num_col` entries.
void rins_fixings(const OriginalModel& model, std::span<const double> reference,
                  std::span<const double> lp, double rate, std::mt19937_64& rng,
                  std::vector<Fixing>& out, double fix_tolerance = LnsParams{}.fix_tolerance,
                  double unfix_tolerance = LnsParams{}.unfix_tolerance);

// Local branching's fixings (#54, an extension beyond the paper): SCIP's
// local branching neighbourhood has no fixings of its own, so
// `neighborhoodFixVariables` (line 1815) fixes floor(rate * n) of the n
// integer columns to their value in `reference` (`alnsFixMoreVariables`,
// line 1430), drawn uniformly here as in `crossover_fixings`, unless
// floor((rate - fix_tolerance) * n) is 0, when it fixes none.  SCIP then runs
// the neighbourhood only if floor(rate * n) is 0 too, and otherwise does not
// run it (lines 1838-1880); here it runs on its row alone.  With the default
// rates that needs a model of at most 4 integer columns.
void local_branching_fixings(const OriginalModel& model, std::span<const double> reference,
                             double rate, std::mt19937_64& rng, std::vector<Fixing>& out,
                             double fix_tolerance = LnsParams{}.fix_tolerance,
                             double unfix_tolerance = LnsParams{}.unfix_tolerance);

// One linear row, sum of values[k] * x[cols[k]] <= upper, added to a
// sub-solve.
struct LinearRow {
    std::vector<int> cols;
    std::vector<double> values;
    double upper = 0.0;
};

// Local branching's row (#54, an extension beyond the paper): SCIP's
// `addLocalBranchingConstraint` (line 3244) with the distance of
// `changeSubscipLocalbranching` (line 3313).  Over the binary columns (an
// integer column with bounds [0, 1]), the number that differ from
// `reference` is at most max(2, floor(0.2 * binaries)): coefficient 1 where
// `reference` is 0 (within 1e-9, SCIPisEQ's epsilon), else -1 with 1 taken
// off the right-hand side.  False, `out` cleared, with 3 binaries or fewer,
// where SCIP adds no row and the neighbourhood does not run.  The binaries
// are the original model's, the only model the LNS worker sees; SCIP counts
// its presolved problem's.
bool local_branching_row(const OriginalModel& model, std::span<const double> reference,
                         LinearRow& out);

// The LNS worker's adaptation: SCIP ALNS's target fixing rates, target node
// limit and Exp3-IX operator bandit, fed one finished neighbourhood at a
// time.  Owned and used by one worker thread; not thread-safe.
class LnsController {
public:
    // With `extended_operators`, `local_branching` says whether the model has
    // the binaries local branching needs (`local_branching_row`); without
    // them it is not active, and the bandit runs over three operators.  SCIP
    // deactivates the neighbourhood on a model without binaries
    // (`nhDeactivateBinVars`, line 3685); with 1 to 3 its row is refused
    // (line 3267) and the call runs nothing, every time.  Deactivating it in
    // that case too is our reading: a neighbourhood that can never run only
    // spends the bandit's draws.
    LnsController(const LnsParams& params, std::uint64_t seed, bool local_branching = true);

    // The operator for the next neighbourhood, drawn from the bandit among
    // the active ones (mutation and crossover, and with
    // `extended_operators` RINS and, on a model with the binaries, local
    // branching), one that is `available`.  A draw that picks an
    // unavailable operator rewards it 0, as SCIP rewards a neighbourhood
    // whose fixings did not run, and draws again (lines 2540-2547), at most
    // once per active operator, after which mutation is returned.  Unlike
    // SCIP, it does not draw again when mutation is the only available
    // operator left, and returns it: with the two paper operators, that
    // keeps the random stream as it was before the extended ones existed.
    // Crossover is unavailable without a pair, as SCIP's crossover does not
    // run without two solutions.  RINS is unavailable until the root LP
    // solution is published; SCIP's RINS without an LP solution is delayed
    // instead, and rewarded 0 only after repeated delays (lines 2520-2537),
    // a case that needs a node LP the race does not share, so the delay is
    // not modelled.
    LnsOperator choose(const LnsAvailable& available);

    // The target fixing rate of the operator `choose` last returned
    // (mutation before the first call), and of a given operator.  SCIP keeps
    // one per neighbourhood (`NH_FIXINGRATE`, line 369).
    [[nodiscard]] double fixing_rate() const { return fixing_rate(last_); }
    [[nodiscard]] double fixing_rate(LnsOperator op) const;
    // The next sub-solve's node and time limits.
    [[nodiscard]] std::int64_t node_limit() const { return target_nodes_; }
    [[nodiscard]] double time_limit_s() const { return params_.time_limit_s; }
    // The bandit's current probability of drawing `op`, for logging.
    [[nodiscard]] double probability(LnsOperator op) const;

    // One finished neighbourhood built by `op`.  `gain` is the relative
    // improvement of the pool's best by this neighbourhood, >= 0, 0 unless
    // kImproved; the bandit reads it, clamped to [0, 1], where SCIP reads
    // the share of the primal-dual gap closed, which needs a dual bound the
    // LNS worker does not have.  Pass 1 when the pool held no solution
    // before, as SCIP counts a first incumbent as closing the whole gap.
    // `nodes` is the sub-solve's node count (SCIP's adaptation reads no
    // time).  kStopped and kError are counted and adapt nothing: they say
    // nothing about the neighbourhood (SCIP adapts on a sub-SCIP's
    // TERMINATE and USERINTERRUPT too, but those are the main solve's
    // interrupts reaching the sub-SCIP, which here end the worker).
    void record(LnsOperator op, LnsOutcome outcome, double gain, std::int64_t nodes);

    [[nodiscard]] const LnsCounts& counts(LnsOperator op) const { return counts_[index(op)]; }

    // The worker's random stream, for the fixings: one seeded stream for the
    // bandit and the neighbourhoods, so a worker's run is a function of its
    // seed and the outcomes it saw.
    std::mt19937_64& rng() { return rng_; }

private:
    static constexpr int kOperators = static_cast<int>(kLnsOperators);
    // The paper's two operators, without `extended_operators`.
    static constexpr int kPaperOperators = 2;
    static constexpr std::size_t index(LnsOperator op) { return static_cast<std::size_t>(op); }

    // One operator's target fixing rate and the step it moves by (SCIP's
    // `NH_FIXINGRATE`).
    struct FixingRate {
        double target = 0.0;
        double increment = 0.0;
    };

    void adapt_fixing_rate(FixingRate& fx, LnsOutcome outcome) const;
    void adapt_node_limit(LnsOutcome outcome);
    [[nodiscard]] double reward(LnsOutcome outcome, double gain, std::int64_t nodes,
                                double fixed_share) const;
    void update_bandit(LnsOperator op, double reward);
    // The draw itself: walks the active operators' cumulative distribution.
    LnsOperator draw();

    LnsParams params_;
    // The active operators, the first `active_` of `LnsOperator`; every
    // inactive one has weight 0.
    int active_ = kPaperOperators;
    std::mt19937_64 rng_;
    LnsOperator last_ = LnsOperator::kMutation;
    std::array<FixingRate, kOperators> fixing_rates_{};
    std::int64_t target_nodes_ = 0;
    // Neighbourhoods that adapted something, the current one included once
    // `record` reaches the node limit rule.
    std::int64_t adaptive_calls_ = 0;
    // Exp3-IX (bandit_exp3ix.c): one weight per operator, their sum, and the
    // iteration counter its gamma_t and eta_t are computed from.
    std::array<double, kOperators> weights_{};
    double weight_sum_ = 0.0;
    std::int64_t iteration_ = 1;
    std::array<LnsCounts, kOperators> counts_{};
};

}  // namespace mip_concurrent
