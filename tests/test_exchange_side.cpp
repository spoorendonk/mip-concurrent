// One worker's side of the exchange, driven directly with the callback data
// HiGHS would pass, so each rule is pinned without a solve: what is
// published, the import margin and its sign in either sense, the skip of the
// worker's own solutions, and when a pending import is settled.

#include "exchange_pool.h"
#include "Highs.h"
#include "highs_exchange.h"
#include "highs_original_model.h"
#include "original_model.h"
#include "race.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <limits>
#include <vector>

using mip_concurrent::ExchangeCounts;
using mip_concurrent::ExchangePool;
using mip_concurrent::ExchangeSide;
using mip_concurrent::kImportMargin;
using mip_concurrent::OriginalModel;
using mip_concurrent::PublishResult;

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr int kCapacity = 10;

// `sense` scale * (x + y)  s.t.  x + y >= 1,  x, y integer in [0, 10].  With
// max, the costs are -scale, so (1, 0) is the optimum in both senses.
OriginalModel tiny(ObjSense sense, double scale = 1.0) {
    const double cost = sense == ObjSense::kMinimize ? scale : -scale;
    HighsLp lp;
    lp.num_col_ = 2;
    lp.num_row_ = 1;
    lp.sense_ = sense;
    lp.col_cost_ = {cost, cost};
    lp.col_lower_ = {0.0, 0.0};
    lp.col_upper_ = {10.0, 10.0};
    lp.row_lower_ = {1.0};
    lp.row_upper_ = {kInf};
    lp.a_matrix_.format_ = MatrixFormat::kColwise;
    lp.a_matrix_.num_col_ = 2;
    lp.a_matrix_.num_row_ = 1;
    lp.a_matrix_.start_ = {0, 1, 2};
    lp.a_matrix_.index_ = {0, 0};
    lp.a_matrix_.value_ = {1.0, 1.0};
    lp.integrality_ = {HighsVarType::kInteger, HighsVarType::kInteger};
    auto model = mip_concurrent::to_original_model(lp, 1e-6);
    REQUIRE(model.has_value());
    return *model;
}

// Callback output carrying what `ExchangeSide` reads: the primal bound, and
// for a publish the incumbent and its objective.  The rest stays default.
HighsCallbackOutput at_bound(double primal_bound) {
    HighsCallbackOutput out;
    out.mip_primal_bound = primal_bound;
    out.objective_function_value = primal_bound;
    return out;
}

HighsCallbackInput empty_input() {
    HighsCallbackInput in;
    in.user_solution.assign(2, 0.0);
    return in;
}

}  // namespace

TEST_CASE("a published incumbent carries HiGHS's objective, not the reported bound", "[exchange]") {
    const OriginalModel model = tiny(ObjSense::kMinimize);
    ExchangePool pool(model, kCapacity);
    ExchangeSide side(pool, 0, ObjSense::kMinimize);
    // The primal bound HiGHS reports is clipped by its objective_bound option,
    // so it can differ from the incumbent's objective.
    HighsCallbackOutput out = at_bound(1.5);
    out.mip_solution = {2.0, 0.0};
    out.objective_function_value = 2.0;
    side.publish(out);
    REQUIRE(pool.best_objective() == 2.0);
    const ExchangeCounts counts = side.finish(2.0);
    REQUIRE(counts.published == 1);
    REQUIRE(counts.new_best == 1);
    REQUIRE(counts.publish_refused == 0);
}

TEST_CASE("a publish admitted without improving the best is not a new best", "[exchange]") {
    const OriginalModel model = tiny(ObjSense::kMinimize);
    ExchangePool pool(model, kCapacity);
    ExchangeSide side(pool, 0, ObjSense::kMinimize);
    HighsCallbackOutput best = at_bound(1.0);
    best.mip_solution = {1.0, 0.0};
    side.publish(best);
    // Admitted to the pool, which has room, but not better than its best.
    HighsCallbackOutput worse = at_bound(1.0);
    worse.mip_solution = {3.0, 0.0};
    worse.objective_function_value = 3.0;
    side.publish(worse);
    const ExchangeCounts counts = side.finish(1.0);
    REQUIRE(counts.published == 2);
    REQUIRE(counts.new_best == 1);
}

TEST_CASE("a supply skips the worker's own solutions", "[exchange]") {
    const OriginalModel model = tiny(ObjSense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(0, {1.0, 0.0}) == PublishResult::kNewBest);
    ExchangeSide own(pool, 0, ObjSense::kMinimize);
    HighsCallbackInput in = empty_input();
    own.supply(at_bound(kInf), in);
    REQUIRE_FALSE(in.user_has_solution);
    ExchangeSide other(pool, 1, ObjSense::kMinimize);
    other.supply(at_bound(kInf), in);
    REQUIRE(in.user_has_solution);
    REQUIRE(in.user_solution == std::vector<double>{1.0, 0.0});
}

TEST_CASE("a supply takes a solution only past the margin, in either sense", "[exchange]") {
    const ObjSense sense = GENERATE(ObjSense::kMinimize, ObjSense::kMaximize);
    INFO((sense == ObjSense::kMinimize ? "min" : "max"));
    const OriginalModel model = tiny(sense);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, {1.0, 0.0}) == PublishResult::kNewBest);
    const double pooled = pool.best_objective();  // 1 when min, -1 when max
    // A bound "worse" than the pooled objective by `step`, in the sense.
    const double worse = sense == ObjSense::kMinimize ? 1.0 : -1.0;
    const auto bound_behind_by = [&](double step) { return pooled + (worse * step); };

    // Behind by half the margin: a strict comparison would take it; the
    // margin does not.
    ExchangeSide near(pool, 0, sense);
    HighsCallbackInput in = empty_input();
    near.supply(at_bound(bound_behind_by(kImportMargin / 2)), in);
    REQUIRE_FALSE(in.user_has_solution);

    // Behind by twice the margin: taken.
    ExchangeSide far(pool, 0, sense);
    far.supply(at_bound(bound_behind_by(2 * kImportMargin)), in);
    REQUIRE(in.user_has_solution);

    // No incumbent: the infinite bound in the sense takes anything.
    ExchangeSide none(pool, 0, sense);
    HighsCallbackInput fresh = empty_input();
    none.supply(at_bound(worse * kInf), fresh);
    REQUIRE(fresh.user_has_solution);
}

TEST_CASE("a pending import settles by the next bound, in either sense", "[exchange]") {
    const ObjSense sense = GENERATE(ObjSense::kMinimize, ObjSense::kMaximize);
    INFO((sense == ObjSense::kMinimize ? "min" : "max"));
    const OriginalModel model = tiny(sense);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, {1.0, 0.0}) == PublishResult::kNewBest);
    const double pooled = pool.best_objective();
    const double worse = sense == ObjSense::kMinimize ? 1.0 : -1.0;
    const double behind = pooled + (worse * 3.0);  // the worker's incumbent

    SECTION("reached: adopted") {
        ExchangeSide side(pool, 0, sense);
        HighsCallbackInput in = empty_input();
        side.supply(at_bound(behind), in);
        side.settle(pooled);
        const ExchangeCounts counts = side.finish(pooled);
        REQUIRE(counts.imported == 1);
        REQUIRE(counts.import_rejected == 0);
    }
    SECTION("not reached: rejected") {
        ExchangeSide side(pool, 0, sense);
        HighsCallbackInput in = empty_input();
        side.supply(at_bound(behind), in);
        side.settle(behind);
        const ExchangeCounts counts = side.finish(behind);
        REQUIRE(counts.imported == 0);
        REQUIRE(counts.import_rejected == 1);
    }
    SECTION("the next supply settles the previous one first") {
        // Two user-solution queries with no other callback between them:
        // the second's bound settles the first, before `finish` could
        // judge it by a later one.
        ExchangeSide side(pool, 0, sense);
        HighsCallbackInput in = empty_input();
        side.supply(at_bound(behind), in);
        HighsCallbackInput again = empty_input();
        side.supply(at_bound(behind), again);
        REQUIRE_FALSE(again.user_has_solution);  // version unchanged
        const ExchangeCounts counts = side.finish(pooled);
        REQUIRE(counts.import_rejected == 1);
        REQUIRE(counts.imported == 0);
    }
    SECTION("a publish settles a pending import first") {
        ExchangeSide side(pool, 0, sense);
        HighsCallbackInput in = empty_input();
        side.supply(at_bound(behind), in);
        HighsCallbackOutput own = at_bound(behind);
        own.mip_solution = {4.0, 0.0};
        own.objective_function_value = pooled + (worse * 3.0);
        side.publish(own);
        const ExchangeCounts counts = side.finish(pooled);
        REQUIRE(counts.import_rejected == 1);
        REQUIRE(counts.imported == 0);
    }
    SECTION("finish settles what is still pending") {
        ExchangeSide side(pool, 0, sense);
        HighsCallbackInput in = empty_input();
        side.supply(at_bound(behind), in);
        const ExchangeCounts counts = side.finish(pooled);
        REQUIRE(counts.imported == 1);
        REQUIRE(counts.import_rejected == 0);
    }
}

TEST_CASE("the margin is relative to the objective's size", "[exchange]") {
    // Objectives around 1e6: the margin is 1e-3 there, far above an
    // absolute 1e-9.
    const ObjSense sense = GENERATE(ObjSense::kMinimize, ObjSense::kMaximize);
    INFO((sense == ObjSense::kMinimize ? "min" : "max"));
    const double scale = 1e6;
    const OriginalModel model = tiny(sense, scale);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, {1.0, 0.0}) == PublishResult::kNewBest);
    const double pooled = pool.best_objective();  // 1e6 when min, -1e6 when max
    const double worse = sense == ObjSense::kMinimize ? 1.0 : -1.0;
    const double margin = kImportMargin * scale;

    ExchangeSide near(pool, 0, sense);
    HighsCallbackInput in = empty_input();
    near.supply(at_bound(pooled + (worse * margin / 2)), in);
    REQUIRE_FALSE(in.user_has_solution);

    ExchangeSide far(pool, 0, sense);
    far.supply(at_bound(pooled + (worse * margin * 2)), in);
    REQUIRE(in.user_has_solution);
    // HiGHS reporting the imported objective within the margin of the
    // pooled one settles it as adopted.
    const ExchangeCounts counts = far.finish(pooled + (worse * margin / 2));
    REQUIRE(counts.imported == 1);
    REQUIRE(counts.import_rejected == 0);
}

TEST_CASE("every MIP callback the worker starts settles a pending import", "[exchange]") {
    const OriginalModel model = tiny(ObjSense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, {1.0, 0.0}) == PublishResult::kNewBest);
    const double behind = 4.0;
    ExchangeSide side(pool, 0, ObjSense::kMinimize);
    HighsCallbackInput in = empty_input();
    side.on_callback(kCallbackMipUserSolution, at_bound(behind), in);
    REQUIRE(in.user_has_solution);
    // The interrupt, the most frequent of them, carries the bound that
    // judges the import: still behind, so rejected, whatever comes later.
    HighsCallbackInput unused = empty_input();
    side.on_callback(kCallbackMipInterrupt, at_bound(behind), unused);
    REQUIRE_FALSE(unused.user_has_solution);
    const ExchangeCounts counts = side.finish(1.0);
    REQUIRE(counts.import_rejected == 1);
    REQUIRE(counts.imported == 0);
}
