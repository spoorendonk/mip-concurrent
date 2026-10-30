// One worker's side of the exchange, driven directly with the callback data
// and hook calls HiGHS would make, so each rule is pinned without a solve:
// what is published, the import margin and its sign in either sense, the
// skip of the worker's own solutions, the hook's wiring to the pool, and the
// counts HiGHS leaves in the hook.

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

// Callback output carrying what `ExchangeSide` reads for a publish: the
// incumbent and its objective, with the primal bound HiGHS reports beside
// them.  The rest stays default.
HighsCallbackOutput at_bound(double primal_bound) {
    HighsCallbackOutput out;
    out.mip_primal_bound = primal_bound;
    out.objective_function_value = primal_bound;
    return out;
}

// The worker's incumbent as the hook's `pull` receives it: sense * bound.
double key_of(ObjSense sense, double primal_bound) {
    return (sense == ObjSense::kMinimize ? 1.0 : -1.0) * primal_bound;
}

// Whether `side` pulls a solution for a worker at `primal_bound`.
bool pulls(ExchangeSide& side, ObjSense sense, double primal_bound) {
    std::vector<double> x;
    double objective = 0.0;
    return side.pull(key_of(sense, primal_bound), x, objective);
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
    const ExchangeCounts counts = side.finish(side.hook());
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
    const ExchangeCounts counts = side.finish(side.hook());
    REQUIRE(counts.published == 2);
    REQUIRE(counts.new_best == 1);
}

TEST_CASE("a pull skips the worker's own solutions", "[exchange]") {
    const OriginalModel model = tiny(ObjSense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(0, {1.0, 0.0}) == PublishResult::kNewBest);
    ExchangeSide own(pool, 0, ObjSense::kMinimize);
    std::vector<double> x;
    double objective = 0.0;
    REQUIRE_FALSE(own.pull(kInf, x, objective));
    ExchangeSide other(pool, 1, ObjSense::kMinimize);
    REQUIRE(other.pull(kInf, x, objective));
    REQUIRE(x == std::vector<double>{1.0, 0.0});
    REQUIRE(objective == 1.0);
}

TEST_CASE("a pull takes a solution only past the margin, in either sense", "[exchange]") {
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
    REQUIRE_FALSE(pulls(near, sense, bound_behind_by(kImportMargin / 2)));

    // Behind by twice the margin: taken, with its objective in the sense.
    ExchangeSide far(pool, 0, sense);
    std::vector<double> x;
    double objective = 0.0;
    REQUIRE(far.pull(key_of(sense, bound_behind_by(2 * kImportMargin)), x, objective));
    REQUIRE(objective == pooled);

    // No incumbent: the infinite key takes anything.
    ExchangeSide none(pool, 0, sense);
    REQUIRE(none.pull(kInf, x, objective));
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
    REQUIRE_FALSE(pulls(near, sense, pooled + (worse * margin / 2)));
    ExchangeSide far(pool, 0, sense);
    REQUIRE(pulls(far, sense, pooled + (worse * margin * 2)));
}

TEST_CASE("a pull offers again only after the pool's version changes", "[exchange]") {
    const OriginalModel model = tiny(ObjSense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, {2.0, 0.0}) == PublishResult::kNewBest);
    ExchangeSide side(pool, 0, ObjSense::kMinimize);
    REQUIRE(pulls(side, ObjSense::kMinimize, kInf));
    // Refused by the engine, say: the same version offers nothing more.
    REQUIRE_FALSE(pulls(side, ObjSense::kMinimize, kInf));
    REQUIRE(pool.publish(1, {1.0, 0.0}) == PublishResult::kNewBest);
    REQUIRE(pulls(side, ObjSense::kMinimize, kInf));
}

TEST_CASE("a refused solution is followed by the next and never offered again", "[exchange]") {
    const OriginalModel model = tiny(ObjSense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, {1.0, 0.0}) == PublishResult::kNewBest);
    REQUIRE(pool.publish(2, {0.0, 2.0}) == PublishResult::kAccepted);
    REQUIRE(pool.publish(1, {3.0, 0.0}) == PublishResult::kAccepted);
    REQUIRE(pool.publish(2, {0.0, 4.0}) == PublishResult::kAccepted);
    // Driven through the hook, as HiGHS's poll drives it: each refusal is
    // reported, then the next solution pulled, until the offers run out.
    const auto drain = [&](const HighsExternalExchange& hook, bool refuse) {
        std::vector<double> x;
        double objective = 0.0;
        std::vector<double> offered;
        while (hook.pull(kInf, x, objective)) {
            offered.push_back(objective);
            if (refuse) {
                hook.rejected();
            }
        }
        return offered;
    };
    ExchangeSide side(pool, 0, ObjSense::kMinimize);
    const HighsExternalExchange hook = side.hook();
    REQUIRE(hook.rejected);
    // Every one, best first.
    REQUIRE(drain(hook, true) == std::vector<double>{1.0, 2.0, 3.0, 4.0});
    // A new version offers the new 5 alone: the rest were refused.
    REQUIRE(pool.publish(1, {5.0, 0.0}) == PublishResult::kAccepted);
    REQUIRE(drain(hook, false) == std::vector<double>{5.0});

    // With `import_tries` 3, the best three, best first.
    ExchangeSide capped(pool, 0, ObjSense::kMinimize, {.import_tries = 3});
    const HighsExternalExchange capped_hook = capped.hook();
    REQUIRE(drain(capped_hook, true) == std::vector<double>{1.0, 2.0, 3.0});
    // A new version offers what was not refused, 4, 5, and the new 6.
    REQUIRE(pool.publish(1, {6.0, 0.0}) == PublishResult::kAccepted);
    REQUIRE(drain(capped_hook, false) == std::vector<double>{4.0, 5.0, 6.0});
}

TEST_CASE("an offer left from an earlier version must still beat the incumbent", "[exchange]") {
    const OriginalModel model = tiny(ObjSense::kMinimize);
    ExchangePool pool(model, kCapacity);
    REQUIRE(pool.publish(1, {1.0, 0.0}) == PublishResult::kNewBest);
    REQUIRE(pool.publish(2, {0.0, 3.0}) == PublishResult::kAccepted);
    ExchangeSide side(pool, 0, ObjSense::kMinimize);
    std::vector<double> x;
    double objective = 0.0;
    REQUIRE(side.pull(kInf, x, objective));
    REQUIRE(objective == 1.0);
    // Imported: the incumbent is now 1, which the second offer, 3, does not
    // beat, though the pool has not changed.
    REQUIRE_FALSE(side.pull(1.0, x, objective));
}

TEST_CASE("the hook reads the pool's fast lane and version, and pulls", "[exchange]") {
    const OriginalModel model = tiny(ObjSense::kMaximize);
    ExchangePool pool(model, kCapacity);
    ExchangeSide side(pool, 0, ObjSense::kMaximize);
    const HighsExternalExchange hook = side.hook();
    REQUIRE(hook.cutoff == &pool.best_key_atomic());
    REQUIRE(hook.version == &pool.version_atomic());
    REQUIRE(hook.cutoff->load() == kInf);
    REQUIRE(hook.version->load() == 0);

    REQUIRE(pool.publish(1, {1.0, 0.0}) == PublishResult::kNewBest);
    // Minimisation form: the maximisation's -1 is the key 1.
    REQUIRE(hook.cutoff->load() == 1.0);
    REQUIRE(hook.version->load() == 1);
    std::vector<double> x;
    double objective = 0.0;
    REQUIRE(hook.pull(kInf, x, objective));
    REQUIRE(objective == -1.0);
}

TEST_CASE("the counts take what HiGHS recorded in the hook", "[exchange]") {
    const OriginalModel model = tiny(ObjSense::kMinimize);
    ExchangePool pool(model, kCapacity);
    ExchangeSide side(pool, 0, ObjSense::kMinimize);
    HighsCallbackOutput out = at_bound(1.0);
    out.mip_solution = {1.0, 0.0};
    side.publish(out);
    HighsExternalExchange hook = side.hook();
    hook.polls = 7;
    hook.cutoffs = 2;
    hook.imports = 3;
    hook.import_rejects = 1;
    hook.import_repairs = 5;
    hook.import_repaired = 4;
    hook.import_repair_time = 0.125;
    hook.cutoff_time = 0.25;
    hook.import_time = 0.5;
    hook.adopt_time = 0.75;
    const ExchangeCounts counts = side.finish(hook);
    REQUIRE(counts.published == 1);
    REQUIRE(counts.polls == 7);
    REQUIRE(counts.cutoffs == 2);
    REQUIRE(counts.imported == 3);
    REQUIRE(counts.import_rejected == 1);
    REQUIRE(counts.import_repairs == 5);
    REQUIRE(counts.import_repaired == 4);
    REQUIRE(counts.import_repair_s == 0.125);
    REQUIRE(counts.cutoff_s == 0.25);
    REQUIRE(counts.import_s == 0.5);
    REQUIRE(counts.adopt_s == 0.75);
    // The engine's adoption is not the exchange's time.
    REQUIRE(counts.total_s() == counts.cutoff_s + counts.import_s + counts.publish_s);
}
