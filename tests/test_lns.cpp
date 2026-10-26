// The LNS worker's engine-free half: the fixings each operator builds, and
// the adaptation of the fixing rate, the node limit and the operator bandit
// (SCIP ALNS's rules, see lns.h) on synthetic outcome sequences.  Every case
// runs on a fixed seed and asserts outcomes of a known number of draws.

#include "lns.h"
#include "original_model.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using Catch::Matchers::WithinAbs;
using mip_concurrent::Fixing;
using mip_concurrent::LinearRow;
using mip_concurrent::LnsAvailable;
using mip_concurrent::LnsController;
using mip_concurrent::LnsOperator;
using mip_concurrent::LnsOutcome;
using mip_concurrent::LnsParams;
using mip_concurrent::OriginalModel;

// A model with no rows: the fixings read only the columns.
OriginalModel columns(std::vector<double> lower, std::vector<double> upper,
                      std::vector<bool> is_integer) {
    const auto n = static_cast<int>(lower.size());
    return {.num_col = n,
            .num_row = 0,
            .col_cost = std::vector<double>(lower.size(), 0.0),
            .col_lower = std::move(lower),
            .col_upper = std::move(upper),
            .row_start = {0},
            .is_integer = std::move(is_integer)};
}

// `n` integer columns in [0, 10], each followed by a continuous one.
OriginalModel interleaved(std::size_t n) {
    std::vector<bool> is_integer;
    for (std::size_t j = 0; j < n; ++j) {
        is_integer.push_back(true);
        is_integer.push_back(false);
    }
    return columns(std::vector<double>(2 * n, 0.0), std::vector<double>(2 * n, 10.0),
                   std::move(is_integer));
}

// Every case runs on a fixed seed, as CLAUDE.md requires of heuristic tests.
// Taking it as a parameter keeps bugprone-random-generator-seed, armed
// against predictable seeds in production code, from reading the test's
// intended determinism as a finding.
std::mt19937_64 seeded(std::uint64_t seed) {
    return std::mt19937_64(seed);
}

bool is_integer(const OriginalModel& model, int col) {
    return model.is_integer[static_cast<std::size_t>(col)];
}

// Crossover available or not; the extended operators unavailable.
LnsAvailable crossover(bool available) {
    LnsAvailable out{};
    out[static_cast<std::size_t>(LnsOperator::kCrossover)] = available;
    return out;
}

LnsParams extended() {
    LnsParams params;
    params.extended_operators = true;
    return params;
}

// Record one neighbourhood on `op` with no gain and no time.
void record(LnsController& controller, LnsOperator op, LnsOutcome outcome, std::int64_t nodes = 0) {
    controller.record(op, outcome, 0.0, nodes);
}

}  // namespace

TEST_CASE("operators and outcomes have names", "[lns]") {
    using mip_concurrent::to_string;
    REQUIRE(to_string(LnsOperator::kMutation) == "mutation");
    REQUIRE(to_string(LnsOperator::kCrossover) == "crossover");
    REQUIRE(to_string(LnsOperator::kRins) == "rins");
    REQUIRE(to_string(LnsOperator::kLocalBranching) == "local-branching");
    REQUIRE(to_string(LnsOutcome::kImproved) == "improved");
    REQUIRE(to_string(LnsOutcome::kNoBetter) == "no-better");
    REQUIRE(to_string(LnsOutcome::kLimit) == "limit");
    REQUIRE(to_string(LnsOutcome::kStopped) == "stopped");
    REQUIRE(to_string(LnsOutcome::kError) == "error");
}

TEST_CASE("mutation fixes integer columns, rounded and clamped", "[lns]") {
    // Integer [0, 5], integer [0, 5], continuous, integer [-2, 2], integer
    // [1.5, 3.5] (integral bounds [2, 3]), continuous.
    const OriginalModel model =
        columns({0.0, 0.0, 0.0, -2.0, 1.5, 0.0}, {5.0, 5.0, 5.0, 2.0, 3.5, 5.0},
                {true, true, false, true, true, false});
    const std::vector<double> reference{2.4, 7.0, 1.3, -3.6, 3.7, 0.5};
    std::mt19937_64 rng = seeded(1);
    std::vector<Fixing> out{{.col = 9, .value = 9.0}};

    mip_concurrent::mutation_fixings(model, reference, 0.0, rng, out);
    REQUIRE(out.empty());

    mip_concurrent::mutation_fixings(model, reference, 1.0, rng, out);
    REQUIRE(out.size() == 4);
    const std::vector<int> cols{0, 1, 3, 4};
    const std::vector<double> values{2.0, 5.0, -2.0, 3.0};
    for (std::size_t i = 0; i < out.size(); ++i) {
        REQUIRE(out[i].col == cols[i]);
        REQUIRE(out[i].value == values[i]);
    }
}

TEST_CASE("mutation fixes about the rate's share of integer columns", "[lns]") {
    constexpr std::size_t kIntegers = 10000;
    const OriginalModel model = interleaved(kIntegers);
    const std::vector<double> reference(2 * kIntegers, 4.2);
    std::mt19937_64 rng = seeded(2);
    std::vector<Fixing> out;
    for (const double rate : {0.3, 0.75}) {
        mip_concurrent::mutation_fixings(model, reference, rate, rng, out);
        // Binomial(10000, rate): a standard deviation below 0.005.
        const double share = static_cast<double>(out.size()) / kIntegers;
        REQUIRE_THAT(share, WithinAbs(rate, 0.02));
        for (const Fixing& f : out) {
            REQUIRE(is_integer(model, f.col));
            REQUIRE(f.value == 4.0);
        }
    }
}

TEST_CASE("crossover fixes the agreed integer columns within the tolerances", "[lns]") {
    // Ten integer columns, each followed by a continuous one.  `a` and `b`
    // agree (after rounding) on integer columns 0, 2, 4, 6, 8 and on every
    // continuous one, which crossover still leaves free.
    const OriginalModel model = interleaved(10);
    std::vector<double> a(20, 0.0);
    std::vector<double> b(20, 0.0);
    for (std::size_t j = 0; j < 10; ++j) {
        a[2 * j] = (j % 2 == 0) ? 3.2 : 1.0;
        b[2 * j] = (j % 2 == 0) ? 2.9 : 2.0;
        a[(2 * j) + 1] = b[(2 * j) + 1] = 0.5;
    }
    std::mt19937_64 rng = seeded(3);
    std::vector<Fixing> out;
    // An agreed share of 0.5 is within 0.1 of each of these rates.
    for (const double rate : {0.4, 0.5, 0.6}) {
        mip_concurrent::crossover_fixings(model, a, b, rate, rng, out);
        REQUIRE(out.size() == 5);
        for (std::size_t i = 0; i < out.size(); ++i) {
            REQUIRE(std::cmp_equal(out[i].col, 4 * i));
            REQUIRE(out[i].value == 3.0);
        }
    }
}

TEST_CASE("crossover is cut down or filled up to the target rate", "[lns]") {
    constexpr std::size_t kIntegers = 100;
    const OriginalModel model = interleaved(kIntegers);
    std::mt19937_64 rng = seeded(4);
    std::vector<Fixing> out;

    SECTION("too many agreed: a random subset of them, at the target") {
        // Every column agrees; the cap is (0.3 + 0.1) * 100 = 40.
        const std::vector<double> a(2 * kIntegers, 7.0);
        mip_concurrent::crossover_fixings(model, a, a, 0.3, rng, out);
        REQUIRE(out.size() == static_cast<std::size_t>(0.3 * static_cast<double>(kIntegers)));
        for (const Fixing& f : out) {
            REQUIRE(is_integer(model, f.col));
            REQUIRE(f.value == 7.0);
        }
        // A different draw keeps a different subset.
        std::vector<Fixing> again;
        mip_concurrent::crossover_fixings(model, a, a, 0.3, rng, again);
        REQUIRE(again.size() == out.size());
        bool differs = false;
        for (std::size_t i = 0; i < out.size(); ++i) {
            differs = differs || out[i].col != again[i].col;
        }
        REQUIRE(differs);
    }

    SECTION("too few agreed: every agreed one, plus others from `a`") {
        // Integer columns 0..9 agree on 1; the others differ, `a` at 5.
        std::vector<double> a(2 * kIntegers, 5.0);
        std::vector<double> b(2 * kIntegers, 6.0);
        for (std::size_t j = 0; j < 10; ++j) {
            a[2 * j] = b[2 * j] = 1.0;
        }
        // The floor is (0.5 - 0.1) * 100 = 40 > 10: fill up to 50.
        mip_concurrent::crossover_fixings(model, a, b, 0.5, rng, out);
        REQUIRE(out.size() == static_cast<std::size_t>(0.5 * static_cast<double>(kIntegers)));
        for (std::size_t i = 0; i < 10; ++i) {
            REQUIRE(std::cmp_equal(out[i].col, 2 * i));
            REQUIRE(out[i].value == 1.0);
        }
        for (std::size_t i = 10; i < out.size(); ++i) {
            REQUIRE(is_integer(model, out[i].col));
            REQUIRE(out[i].value == 5.0);
        }
    }
}

TEST_CASE("the controller starts at SCIP's initial values", "[lns]") {
    const LnsParams params;
    const LnsController controller(params, 0);
    REQUIRE(controller.fixing_rate() == params.max_fixing_rate);
    REQUIRE(controller.fixing_rate(LnsOperator::kCrossover) == params.max_fixing_rate);
    REQUIRE(controller.node_limit() == params.min_nodes);
    REQUIRE(controller.time_limit_s() == params.time_limit_s);
    REQUIRE(controller.probability(LnsOperator::kMutation) == 0.5);
    REQUIRE(controller.probability(LnsOperator::kCrossover) == 0.5);
    REQUIRE(controller.probability(LnsOperator::kRins) == 0.0);
    REQUIRE(controller.probability(LnsOperator::kLocalBranching) == 0.0);
    const LnsController wide(extended(), 0);
    for (const LnsOperator op : {LnsOperator::kMutation, LnsOperator::kCrossover,
                                 LnsOperator::kRins, LnsOperator::kLocalBranching}) {
        REQUIRE(wide.probability(op) == 0.25);
        REQUIRE(wide.fixing_rate(op) == params.max_fixing_rate);
    }
}

TEST_CASE("inconsistent parameters are refused", "[lns]") {
    LnsParams params;
    params.min_fixing_rate = 0.95;
    REQUIRE_THROWS_AS(LnsController(params, 0), std::invalid_argument);
    params = {};
    params.max_nodes = params.min_nodes - 1;
    REQUIRE_THROWS_AS(LnsController(params, 0), std::invalid_argument);
}

TEST_CASE("a solved neighbourhood lowers the fixing rate, a limit raises it", "[lns]") {
    LnsController controller(LnsParams{}, 0);
    constexpr auto kMut = LnsOperator::kMutation;
    // 0.9 - 0.2; the step decays to 0.15.
    record(controller, kMut, LnsOutcome::kNoBetter);
    REQUIRE_THAT(controller.fixing_rate(kMut), WithinAbs(0.7, 1e-12));
    // + 0.15; the step decays to 0.1125.
    record(controller, kMut, LnsOutcome::kLimit);
    REQUIRE_THAT(controller.fixing_rate(kMut), WithinAbs(0.85, 1e-12));
    // + 0.1125 clamps at the maximum; the step still decays, to 0.084375.
    record(controller, kMut, LnsOutcome::kLimit);
    REQUIRE_THAT(controller.fixing_rate(kMut), WithinAbs(0.9, 1e-12));
    // An improvement lowers it too.
    controller.record(kMut, LnsOutcome::kImproved, 0.1, 0);
    REQUIRE_THAT(controller.fixing_rate(kMut), WithinAbs(0.815625, 1e-12));
    // The other operator's rate is its own.
    REQUIRE(controller.fixing_rate(LnsOperator::kCrossover) == LnsParams{}.max_fixing_rate);
}

TEST_CASE("the fixing rate clamps at its minimum and its step at the floor", "[lns]") {
    const LnsParams params;
    LnsController controller(params, 0);
    constexpr auto kCross = LnsOperator::kCrossover;
    // 0.2 * 0.75^k drops below 0.01 at k = 11.
    for (int k = 0; k < 20; ++k) {
        record(controller, kCross, LnsOutcome::kNoBetter);
    }
    REQUIRE(controller.fixing_rate(kCross) == params.min_fixing_rate);
    record(controller, kCross, LnsOutcome::kLimit);
    REQUIRE_THAT(controller.fixing_rate(kCross),
                 WithinAbs(params.min_fixing_rate + params.min_fixing_rate_increment, 1e-12));
}

TEST_CASE("the node limit grows on limits hit, from the second neighbourhood", "[lns]") {
    LnsParams params;
    params.max_nodes = 60;
    LnsController controller(params, 0);
    constexpr auto kMut = LnsOperator::kMutation;
    // The first adaptive neighbourhood leaves the node limit, as SCIP waits
    // for one call per neighbourhood.
    record(controller, kMut, LnsOutcome::kLimit);
    REQUIRE(controller.node_limit() == 50);
    // floor(50 * 1.05) + 1.
    record(controller, kMut, LnsOutcome::kLimit);
    REQUIRE(controller.node_limit() == 53);
    // Nothing but a limit moves it.
    record(controller, kMut, LnsOutcome::kNoBetter);
    controller.record(kMut, LnsOutcome::kImproved, 0.5, 10);
    REQUIRE(controller.node_limit() == 53);
    // floor(53 * 1.05) + 1, then clamped at 60.
    record(controller, kMut, LnsOutcome::kLimit);
    REQUIRE(controller.node_limit() == 56);
    record(controller, kMut, LnsOutcome::kLimit);
    record(controller, kMut, LnsOutcome::kLimit);
    REQUIRE(controller.node_limit() == 60);
}

TEST_CASE("stopped and failed neighbourhoods are counted and adapt nothing", "[lns]") {
    LnsController controller(LnsParams{}, 0);
    constexpr auto kMut = LnsOperator::kMutation;
    record(controller, kMut, LnsOutcome::kNoBetter);
    const double rate = controller.fixing_rate(kMut);
    const double p = controller.probability(kMut);
    for (int k = 0; k < 5; ++k) {
        record(controller, kMut, LnsOutcome::kStopped, 1000);
        record(controller, kMut, LnsOutcome::kError, 1000);
    }
    REQUIRE(controller.fixing_rate(kMut) == rate);
    REQUIRE(controller.probability(kMut) == p);
    REQUIRE(controller.node_limit() == LnsParams{}.min_nodes);
    // The next limit is the first adaptive one after the kNoBetter, so it
    // already moves the node limit: stopped ones did not count as calls.
    record(controller, kMut, LnsOutcome::kLimit);
    REQUIRE(controller.node_limit() == 53);
    REQUIRE_THAT(controller.fixing_rate(kMut), WithinAbs(rate + 0.15, 1e-12));

    const auto& counts = controller.counts(kMut);
    REQUIRE(counts.tried == 12);
    REQUIRE(counts.no_better == 1);
    REQUIRE(counts.limit == 1);
    REQUIRE(counts.improved == 0);
    REQUIRE(controller.counts(LnsOperator::kCrossover).tried == 0);
}

TEST_CASE("counts are kept per operator", "[lns]") {
    LnsController controller(LnsParams{}, 0);
    controller.record(LnsOperator::kCrossover, LnsOutcome::kImproved, 0.2, 7);
    controller.record(LnsOperator::kCrossover, LnsOutcome::kLimit, 0.0, 50);
    controller.record(LnsOperator::kMutation, LnsOutcome::kNoBetter, 0.0, 3);
    const auto& cross = controller.counts(LnsOperator::kCrossover);
    REQUIRE(cross.tried == 2);
    REQUIRE(cross.improved == 1);
    REQUIRE(cross.limit == 1);
    REQUIRE(controller.counts(LnsOperator::kMutation).no_better == 1);
}

TEST_CASE("the reward pays a cheap improvement most", "[lns]") {
    constexpr auto kMut = LnsOperator::kMutation;
    // Reward 1, a loss of 0: Exp3-IX leaves the weight where it is.
    LnsController cheap(LnsParams{}, 0);
    cheap.record(kMut, LnsOutcome::kImproved, 1.0, 0);
    REQUIRE(cheap.probability(kMut) == 0.5);
    // The same improvement after 10000 nodes is divided by its effort.
    LnsController costly(LnsParams{}, 0);
    costly.record(kMut, LnsOutcome::kImproved, 1.0, 10000);
    REQUIRE(costly.probability(kMut) < 0.5);
    // Nothing found, no nodes spent: the baseline 0.5, lower still.
    LnsController empty(LnsParams{}, 0);
    record(empty, kMut, LnsOutcome::kNoBetter);
    REQUIRE(empty.probability(kMut) < costly.probability(kMut));
}

TEST_CASE("the bandit comes to prefer the operator that keeps improving", "[lns]") {
    for (const LnsOperator good : {LnsOperator::kMutation, LnsOperator::kCrossover}) {
        LnsController controller(LnsParams{}, 5);
        int good_late = 0;
        for (int k = 0; k < 300; ++k) {
            const LnsOperator op = controller.choose(crossover(true));
            REQUIRE(controller.fixing_rate() == controller.fixing_rate(op));
            if (op == good) {
                controller.record(op, LnsOutcome::kImproved, 0.05, 10);
            } else {
                record(controller, op, LnsOutcome::kLimit, controller.node_limit());
            }
            good_late += (k >= 200 && op == good) ? 1 : 0;
        }
        REQUIRE(controller.probability(good) > 0.9);
        REQUIRE(good_late > 80);
    }
}

TEST_CASE("crossover is never chosen while unavailable, and pays for it", "[lns]") {
    LnsController controller(LnsParams{}, 6);
    for (int k = 0; k < 50; ++k) {
        REQUIRE(controller.choose(crossover(false)) == LnsOperator::kMutation);
    }
    // Every draw that picked crossover rewarded it 0.
    REQUIRE(controller.probability(LnsOperator::kCrossover) < 0.5);
    // Nothing was recorded.
    REQUIRE(controller.counts(LnsOperator::kCrossover).tried == 0);
}

TEST_CASE("the minimum-improvement bound is SCIP's, in either sense", "[lns]") {
    using mip_concurrent::min_improvement_bound;
    constexpr double kInf = std::numeric_limits<double>::infinity();
    // Minimising: (1 - r) * upper + r * lower, a share r of the gap below.
    CHECK_THAT(min_improvement_bound(1.0, 100.0, 50.0, 0.01), WithinAbs(99.5, 1e-12));
    // Maximising the negated problem: the same bound, negated.
    CHECK_THAT(min_improvement_bound(-1.0, -100.0, -50.0, 0.01), WithinAbs(-99.5, 1e-12));
    // Without a finite dual bound: r of |upper|, below it whatever its sign.
    CHECK_THAT(min_improvement_bound(1.0, 100.0, -kInf, 0.01), WithinAbs(99.0, 1e-12));
    CHECK_THAT(min_improvement_bound(1.0, -100.0, -kInf, 0.01), WithinAbs(-101.0, 1e-12));
    CHECK_THAT(min_improvement_bound(-1.0, 100.0, kInf, 0.01), WithinAbs(101.0, 1e-12));
    // A dual bound past the cutoff, or none to improve on, leaves the cutoff.
    CHECK(min_improvement_bound(1.0, 100.0, 120.0, 0.01) == 100.0);
    CHECK(min_improvement_bound(1.0, 100.0, 50.0, 0.0) == 100.0);
    CHECK(min_improvement_bound(1.0, kInf, 50.0, 0.01) == kInf);
}

TEST_CASE("RINS fixes where the reference and the LP agree, to the reference", "[lns]") {
    // Integer columns in [0, 5] but the third, continuous.  The LP agrees
    // with the reference on columns 0 and 4 (within the 1e-6 tolerance), not
    // on 1 (fractional) or 3, though both round to the reference.
    OriginalModel model = columns({0.0, 0.0, 0.0, 0.0, 0.0}, {5.0, 5.0, 5.0, 5.0, 5.0},
                                  {true, true, false, true, true});
    model.feasibility_tolerance = 1e-6;
    const std::vector<double> reference{2.0, 1.0, 0.7, 3.0, 0.0};
    const std::vector<double> lp{2.0 + 1e-7, 0.8, 0.7, 3.4, 0.0};
    std::mt19937_64 rng = seeded(11);
    std::vector<Fixing> out;
    // Rate 0.5 of 4 integers: target 2, tolerances [1, 2]; both agreed kept.
    mip_concurrent::rins_fixings(model, reference, lp, 0.5, rng, out);
    REQUIRE(out.size() == 2);
    CHECK(out[0].col == 0);
    CHECK(out[0].value == 2.0);
    CHECK(out[1].col == 4);
    CHECK(out[1].value == 0.0);
    // Rate 1: target 4, so the two disagreeing integers are fixed to the
    // reference as well.
    mip_concurrent::rins_fixings(model, reference, lp, 1.0, rng, out);
    REQUIRE(out.size() == 4);
    for (const Fixing& f : out) {
        REQUIRE(is_integer(model, f.col));
        REQUIRE(f.value == reference[static_cast<std::size_t>(f.col)]);
    }
}

TEST_CASE("RINS is cut down to the target rate when most columns agree", "[lns]") {
    constexpr std::size_t kIntegers = 1000;
    const OriginalModel model = interleaved(kIntegers);
    const std::vector<double> reference(2 * kIntegers, 3.0);
    std::mt19937_64 rng = seeded(12);
    std::vector<Fixing> out;
    mip_concurrent::rins_fixings(model, reference, reference, 0.3, rng, out);
    REQUIRE(out.size() == 300);
    for (const Fixing& f : out) {
        REQUIRE(is_integer(model, f.col));
        REQUIRE(f.value == 3.0);
    }
}

TEST_CASE("local branching fixes the target share of the reference", "[lns]") {
    constexpr std::size_t kIntegers = 1000;
    const OriginalModel model = interleaved(kIntegers);
    std::vector<double> reference(2 * kIntegers, 0.0);
    for (std::size_t j = 0; j < reference.size(); ++j) {
        reference[j] = static_cast<double>(j % 7);
    }
    std::mt19937_64 rng = seeded(13);
    std::vector<Fixing> out;
    for (const double rate : {0.3, 0.9}) {
        mip_concurrent::local_branching_fixings(model, reference, rate, rng, out);
        REQUIRE(out.size() == static_cast<std::size_t>(rate * kIntegers));
        for (const Fixing& f : out) {
            REQUIRE(is_integer(model, f.col));
            REQUIRE(f.value == reference[static_cast<std::size_t>(f.col)]);
        }
    }
    // Below the fixing tolerance nothing is filled up (SCIP would not run
    // the neighbourhood at all, see lns.h).
    mip_concurrent::local_branching_fixings(model, reference, 0.05, rng, out);
    REQUIRE(out.empty());
}

TEST_CASE("the local branching row bounds the distance on the binaries", "[lns]") {
    // Twelve binaries, an integer in [0, 5] and a continuous column in
    // [0, 1]; neither of the last two is a binary.  The reference has three
    // binaries at 1.
    std::vector<double> lower(14, 0.0);
    std::vector<double> upper(14, 1.0);
    upper[12] = 5.0;
    std::vector<bool> integer(14, true);
    integer[13] = false;
    const OriginalModel model = columns(lower, upper, integer);
    std::vector<double> reference(14, 0.0);
    reference[2] = reference[5] = reference[9] = 1.0;
    reference[12] = 4.0;
    LinearRow row;
    REQUIRE(mip_concurrent::local_branching_row(model, reference, row));
    REQUIRE(row.cols.size() == 12);
    REQUIRE(row.values.size() == 12);
    // max(2, floor(0.2 * 12)) = 2, less one for each binary at 1.
    CHECK(row.upper == 2.0 - 3.0);
    for (std::size_t k = 0; k < row.cols.size(); ++k) {
        const auto col = static_cast<std::size_t>(row.cols[k]);
        CHECK(row.values[k] == (reference[col] == 0.0 ? 1.0 : -1.0));
    }
    // The reference itself is at distance 0: its activity is -3 <= -1.
    double activity = 0.0;
    for (std::size_t k = 0; k < row.cols.size(); ++k) {
        activity += row.values[k] * reference[static_cast<std::size_t>(row.cols[k])];
    }
    CHECK(activity <= row.upper);
    // Three binaries are too few, as in SCIP.
    const OriginalModel few = columns({0.0, 0.0, 0.0}, {1.0, 1.0, 1.0}, {true, true, true});
    const std::vector<double> few_reference{0.0, 1.0, 0.0};
    CHECK_FALSE(mip_concurrent::local_branching_row(few, few_reference, row));
    CHECK(row.cols.empty());
}

TEST_CASE("the extended operators are drawn only when available", "[lns]") {
    LnsController controller(extended(), 21);
    LnsAvailable rins_only{};
    rins_only[static_cast<std::size_t>(LnsOperator::kRins)] = true;
    int rins = 0;
    for (int k = 0; k < 200; ++k) {
        const LnsOperator op = controller.choose(rins_only);
        REQUIRE((op == LnsOperator::kMutation || op == LnsOperator::kRins));
        rins += op == LnsOperator::kRins ? 1 : 0;
    }
    CHECK(rins > 0);
    // Every draw of crossover or local branching rewarded it 0.
    CHECK(controller.probability(LnsOperator::kCrossover) < 0.25);
    CHECK(controller.probability(LnsOperator::kLocalBranching) < 0.25);
    // Mutation alone available: never anything else.
    for (int k = 0; k < 50; ++k) {
        REQUIRE(controller.choose(LnsAvailable{}) == LnsOperator::kMutation);
    }
}

TEST_CASE("without the extended operators their availability changes nothing", "[lns]") {
    LnsController plain(LnsParams{}, 22);
    LnsController offered(LnsParams{}, 22);
    LnsAvailable all{};
    all.fill(true);
    for (int k = 0; k < 200; ++k) {
        const bool paired = k % 3 != 0;
        LnsAvailable with = all;
        with[static_cast<std::size_t>(LnsOperator::kCrossover)] = paired;
        const LnsOperator a = plain.choose(crossover(paired));
        const LnsOperator b = offered.choose(with);
        REQUIRE(a == b);
        REQUIRE((a == LnsOperator::kMutation || a == LnsOperator::kCrossover));
        record(plain, a, LnsOutcome::kLimit, 10);
        record(offered, b, LnsOutcome::kLimit, 10);
    }
}

TEST_CASE("a model without enough binaries leaves local branching out", "[lns]") {
    const LnsController controller(extended(), 0, /*local_branching=*/false);
    CHECK(controller.probability(LnsOperator::kLocalBranching) == 0.0);
    for (const LnsOperator op :
         {LnsOperator::kMutation, LnsOperator::kCrossover, LnsOperator::kRins}) {
        CHECK(controller.probability(op) == 1.0 / 3.0);
    }
}

TEST_CASE("the two-operator stream is pinned", "[lns]") {
    // Recorded from the two-operator controller as it was before the
    // extended operators existed (and checked equal to it): a change here
    // changes every two-operator LNS run.
    LnsController controller(LnsParams{}, 23);
    std::string ops;
    for (int k = 0; k < 40; ++k) {
        const LnsOperator op = controller.choose(crossover(k % 4 != 0));
        ops += op == LnsOperator::kMutation ? 'm' : 'c';
        controller.record(op, k % 3 == 0 ? LnsOutcome::kImproved : LnsOutcome::kLimit,
                          k % 3 == 0 ? 0.01 : 0.0, 20);
    }
    CHECK(ops == "mmccmmmmmcccmcmcmcmcmcmmmcmcmccmmcccmmcc");
}
