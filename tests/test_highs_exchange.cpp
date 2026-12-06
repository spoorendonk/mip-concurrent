// HiGHS workers exchanging solutions through the pool: a worker publishes
// each incumbent from HiGHS's improving-solution callback, and another imports
// it through the user-solution callback.  The two sides run one after the
// other on the same pool, so what crosses is fixed by the mechanism, not by
// thread timing: the importer's first user-solution query comes after setup,
// before any heuristic of its own has run.

#include "bound_pool.h"
#include "exchange_pool.h"
#include "feasibility.h"
#include "Highs.h"
#include "highs_original_model.h"
#include "highs_run.h"
#include "highs_worker.h"
#include "instances.h"
#include "original_model.h"
#include "race.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using mip_concurrent::ExchangePool;
using mip_concurrent::OptionSetting;
using mip_concurrent::OriginalModel;
using mip_concurrent::PublishResult;
using mip_concurrent::RaceResult;
using mip_concurrent::RaceStatus;
using mip_concurrent::WorkerConfig;
using mip_concurrent::WorkerResult;
using mip_concurrent::WorkerStatus;

namespace {

const std::string kInstancesDir = kInstancesPath;
constexpr double kUnlimited = std::numeric_limits<double>::infinity();
constexpr auto kNoDeadline = std::chrono::steady_clock::time_point::max();
constexpr int kCapacity = 10;

// flugpl's optimal objective (MIPLIB 3).
constexpr double kFlugplOptimum = 1201500.0;

HighsLp read(const std::string& path) {
    auto model = mip_concurrent::read_model(path);
    REQUIRE(model.has_value());
    return *model;
}

OriginalModel original_of(const HighsLp& model) {
    auto original = mip_concurrent::to_original_model(model, kFeasTol);
    REQUIRE(original.has_value());
    return *original;
}

// One worker exchanging through `pool` as `worker`, on a thread of its own
// as the race runs it (see `run_highs_worker` on thread-local schedulers).
WorkerResult run_on_pool(const HighsLp& model, ExchangePool& pool, int worker,
                         const WorkerConfig& config) {
    WorkerResult result;
    std::jthread([&] {
        result = mip_concurrent::run_highs_worker(model, config, std::stop_token{}, kNoDeadline,
                                                  &pool, worker);
    }).join();
    return result;
}

// Presolve off: the MIP solver runs, and asks for a user solution after its
// setup, on the model as given.
WorkerConfig importer_config(std::vector<OptionSetting> extra = {}) {
    WorkerConfig config;
    config.options = {{.name = "presolve", .value = "off"}};
    config.options.insert(config.options.end(), extra.begin(), extra.end());
    return config;
}

// min x + y  s.t.  x + y >= 1,  x, y integer in [0, 10].  Optimum 1.
HighsLp tiny_mip() {
    HighsLp model;
    model.num_col_ = 2;
    model.num_row_ = 1;
    model.sense_ = ObjSense::kMinimize;
    model.col_cost_ = {1.0, 1.0};
    model.col_lower_ = {0.0, 0.0};
    model.col_upper_ = {10.0, 10.0};
    model.row_lower_ = {1.0};
    model.row_upper_ = {kUnlimited};
    model.a_matrix_.format_ = MatrixFormat::kColwise;
    model.a_matrix_.num_col_ = 2;
    model.a_matrix_.num_row_ = 1;
    model.a_matrix_.start_ = {0, 1, 2};
    model.a_matrix_.index_ = {0, 0};
    model.a_matrix_.value_ = {1.0, 1.0};
    model.integrality_ = {HighsVarType::kInteger, HighsVarType::kInteger};
    return model;
}

// A MIP start for `model`, in HiGHS's raw solution-file format (column
// values only; HiGHS computes the rows).  A worker reads it through the
// `read_solution_file` option before its run and makes it the incumbent
// during setup, reporting it through the improving-solution callback.
// Named per test and process.
std::string write_start(const HighsLp& model, const std::vector<double>& x,
                        const std::string& name) {
    REQUIRE(x.size() == static_cast<std::size_t>(model.num_col_));
    const std::string path = (std::filesystem::temp_directory_path() /
                              std::format("mip_concurrent_start_{}_{}.sol", name, ::getpid()))
                                 .string();
    std::ofstream file(path);
    file << "Model status\nNot Set\n\n# Primal solution values\nFeasible\nObjective 0\n";
    file << std::format("# Columns {}\n", model.num_col_);
    const bool named = model.col_names_.size() == x.size();
    for (std::size_t j = 0; j < x.size(); ++j) {
        file << std::format("{} {:.17g}\n", named ? model.col_names_[j] : std::format("c{}", j),
                            x[j]);
    }
    REQUIRE(file.good());
    return path;
}

// flugpl's first incumbent and its optimum, from plain single-threaded HiGHS
// runs on a thread of their own (see `run_on_pool`).  Empty on a failure,
// which the caller's REQUIRE reports: Catch2 must not throw on that thread.
struct FlugplPoints {
    std::vector<double> first;
    std::vector<double> optimum;
};

FlugplPoints flugpl_points(const HighsLp& model) {
    FlugplPoints points;
    std::jthread([&] {
        for (const bool first : {true, false}) {
            Highs highs;
            highs.setOptionValue("output_flag", false);
            mip_concurrent::cpu_long_lived(highs).value();
            highs.setOptionValue("threads", HighsInt{1});
            if (first) {
                highs.setOptionValue("mip_max_improving_sols", HighsInt{1});
            }
            if (highs.passModel(model) == HighsStatus::kError ||
                highs.run() == HighsStatus::kError || !highs.getSolution().value_valid) {
                return;
            }
            (first ? points.first : points.optimum) = highs.getSolution().col_value;
        }
    }).join();
    REQUIRE(points.first.size() == static_cast<std::size_t>(model.num_col_));
    REQUIRE(points.optimum.size() == static_cast<std::size_t>(model.num_col_));
    return points;
}

}  // namespace

TEST_CASE("a published solution becomes another worker's primal bound by import",
          "[highs][exchange]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);

    // Worker 1 solves flugpl and publishes every incumbent HiGHS reports.
    const WorkerResult finder = run_on_pool(model, pool, 1, WorkerConfig{.seed = 1});
    INFO(finder.detail);
    REQUIRE(finder.status == WorkerStatus::kOptimal);
    REQUIRE(finder.exchange.published >= 1);
    REQUIRE(finder.exchange.new_best >= 1);
    REQUIRE(finder.exchange.publish_refused == 0);
    // Nothing else was in the pool, so it imported nothing.
    REQUIRE(finder.exchange.imported == 0);
    REQUIRE(pool.best_objective() == Catch::Approx(kFlugplOptimum));
    // The pooled objective is HiGHS's own, unchanged.
    REQUIRE(pool.best_objective() == finder.primal_bound);

    // Worker 0's first chance at a solution is the user-solution query after
    // setup, where it takes worker 1's optimum.
    const WorkerResult importer = run_on_pool(model, pool, 0, importer_config());
    INFO(importer.detail);
    REQUIRE(importer.status == WorkerStatus::kOptimal);
    REQUIRE(importer.exchange.imported == 1);
    REQUIRE(importer.exchange.import_rejected == 0);
    REQUIRE(importer.primal_bound == Catch::Approx(pool.best_objective()));
    REQUIRE(is_feasible(model, importer.solution));
    // The import improved the upper limit, so HiGHS adopted it, timed apart
    // from the import (#87); the finder imported nothing and adopted nothing.
    REQUIRE(importer.exchange.adopt_s > 0.0);
    REQUIRE(finder.exchange.adopt_s == 0.0);
    // Pins the import to that first query: from then on HiGHS reports at
    // most the imported optimum found again, rounding below it, which the
    // pool admits without counting it a new best.  Had the worker started
    // without it, it would have published its own worse incumbents first,
    // as the finder did.
    REQUIRE(finder.exchange.published >= 2);
    REQUIRE(importer.exchange.published <= 1);
    REQUIRE(importer.exchange.new_best == 0);
}

TEST_CASE("a worker's own publishes are no external cutoff, by offset and sense",
          "[highs][exchange]") {
    // Alone on the pool, every cutoff the worker polls is its own incumbent,
    // computed in the original space (sense * objective, offset included)
    // and converted back, off HiGHS's own reduced bound by about an ulp of
    // the larger of the two.  With costs in thirds and an offset the round
    // trip is inexact: on bell5 at a modest offset, and on egout, whose
    // reduced objective is small, at an offset of 1e13 / 3, where the error
    // dwarfs a margin taken relative to the reduced bound alone.  Without the
    // patch's margin, or with it relative to the reduced bound only, cutoffs
    // counted here in both senses.  None may count, which would make the race
    // treat the worker's proofs as made under the pool's.
    struct Case {
        const char* name;
        double offset;
    };
    const ObjSense sense = GENERATE(ObjSense::kMinimize, ObjSense::kMaximize);
    const Case c = GENERATE(Case{"bell5", 1234.5678901}, Case{"egout", 1e13 / 3.0});
    INFO((sense == ObjSense::kMinimize ? "min " : "max ") << c.name);
    HighsLp model = read(kInstancesDir + "/" + c.name + ".mps");
    // Thirds, which no double holds exactly.
    for (double& cost : model.col_cost_) {
        cost /= 3.0;
    }
    model.sense_ = sense;
    model.offset_ = c.offset;
    if (sense == ObjSense::kMaximize) {
        for (double& cost : model.col_cost_) {
            cost = -cost;
        }
    }
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    const WorkerResult alone = run_on_pool(model, pool, 0, WorkerConfig{});
    INFO(alone.detail);
    REQUIRE(alone.status == WorkerStatus::kOptimal);
    // Several incumbents, each lowering the pool's best: a lone worker's
    // incumbents only improve, so every admitted publish counts.  Not new
    // bests: at egout's offset the pool's 1e-9 relative margin is about 3e3,
    // more than any of egout's improvements.
    REQUIRE(pool.version() >= 2);
    REQUIRE(alone.exchange.polls > 0);
    REQUIRE(alone.exchange.cutoffs == 0);
    REQUIRE(alone.exchange.imported == 0);
}

TEST_CASE("an import the worker's engine refuses counts as rejected", "[highs][exchange]") {
    // (1 - 5e-7, 0) is within the pool's tolerance of 1e-6 on the row and on
    // integrality, and outside a worker's 1e-9.  Its objective, 1 - 5e-7, is
    // below the optimum, so no solution the worker finds itself can stand in
    // for it: the engine's refusal is all the counts can show.
    const HighsLp model = tiny_mip();
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    REQUIRE(pool.publish(1, {1.0 - 5e-7, 0.0}) == PublishResult::kNewBest);

    const WorkerResult strict = run_on_pool(
        model, pool, 0, importer_config({{.name = "mip_feasibility_tolerance", .value = "1e-9"}}));
    INFO(strict.detail);
    REQUIRE(strict.status == WorkerStatus::kOptimal);
    REQUIRE(strict.primal_bound == 1.0);
    REQUIRE(strict.exchange.imported == 0);
    // Refused once, after setup.  Its side remembers the refusal, so no later
    // change of the pool's version offers it again (pinned without a solve
    // in test_exchange_side).
    REQUIRE(strict.exchange.import_rejected == 1);
}

TEST_CASE("a refused import falls back to the next pooled solution in the same poll",
          "[highs][exchange]") {
    // The best pooled solution, (1 - 5e-7, 0) as above, does not map into a
    // worker at 1e-9; the second, (0, 1), the optimum, does.  Nothing else
    // publishes, and the worker's first chance at a solution is the poll
    // after setup, before any heuristic of its own: there it refuses the
    // first and imports the second.  Had it waited for the pool to change,
    // it would have had to find and publish a solution itself first.
    const HighsLp model = tiny_mip();
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    REQUIRE(pool.publish(1, {1.0 - 5e-7, 0.0}) == PublishResult::kNewBest);
    REQUIRE(pool.publish(2, {0.0, 1.0}) == PublishResult::kAccepted);

    const WorkerResult strict = run_on_pool(
        model, pool, 0, importer_config({{.name = "mip_feasibility_tolerance", .value = "1e-9"}}));
    INFO(strict.detail);
    REQUIRE(strict.status == WorkerStatus::kOptimal);
    REQUIRE(strict.primal_bound == 1.0);
    REQUIRE(strict.exchange.imported == 1);
    REQUIRE(strict.exchange.import_rejected == 1);
    // Pins the import to that first poll: the worker published at most the
    // imported optimum found again, never a solution of its own before it.
    REQUIRE(strict.exchange.published <= 1);
    REQUIRE(strict.exchange.new_best == 0);
}

TEST_CASE("an import that maps only after a repair is imported only with the repair",
          "[highs][exchange]") {
    // tiny_mip with y continuous: (0, 1 - 5e-7) is within the pool's
    // tolerance of 1e-6 on the row, outside a worker's 1e-9, by its
    // continuous part alone.  The repair LP fixes x at 0 and moves y to 1,
    // the optimum, which no solution of the worker's own beats.
    HighsLp model = tiny_mip();
    model.integrality_[1] = HighsVarType::kContinuous;
    const OriginalModel original = original_of(model);
    for (const bool repair : {false, true}) {
        CAPTURE(repair);
        ExchangePool pool(original, kCapacity);
        REQUIRE(pool.publish(1, {0.0, 1.0 - 5e-7}) == PublishResult::kNewBest);
        WorkerConfig config =
            importer_config({{.name = "mip_feasibility_tolerance", .value = "1e-9"}});
        config.repair_imports = repair;
        const WorkerResult strict = run_on_pool(model, pool, 0, config);
        INFO(strict.detail);
        REQUIRE(strict.status == WorkerStatus::kOptimal);
        REQUIRE(strict.primal_bound == Catch::Approx(1.0));
        const std::size_t repaired = repair ? 1 : 0;
        REQUIRE(strict.exchange.imported == repaired);
        // Unrepaired, the pooled point is refused once and not offered
        // again; repaired, it still beats the incumbent.
        REQUIRE(strict.exchange.import_rejected == 1 - repaired);
        REQUIRE(strict.exchange.import_repairs == repaired);
        REQUIRE(strict.exchange.import_repaired == repaired);
        if (repair) {
            // The repaired point, (0, 1), is offered but not admitted: it
            // shares the pooled point's integer part (x = 0) and is worse, so
            // the pool refuses it as a twin (mip-heuristics #204), and nothing
            // else the worker finds beats it, so the version stays at the
            // first publish.
            REQUIRE(strict.exchange.published == 0);
            REQUIRE(strict.exchange.publish_refused == 0);
            REQUIRE(pool.version() == 1);
        }
    }
}

TEST_CASE("racing HiGHS workers exchange solutions", "[highs][race][exchange]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    std::vector<WorkerConfig> configs(4);
    for (std::size_t i = 0; i < configs.size(); ++i) {
        configs[i].seed = static_cast<int>(i);
    }
    const RaceResult race = mip_concurrent::race_highs(model, configs, kUnlimited, {});
    CHECK(race.status == RaceStatus::kOptimal);
    CHECK(race.objective == Catch::Approx(kFlugplOptimum));
    REQUIRE(race.workers.size() == 4);
    std::size_t published = 0;
    for (const WorkerResult& result : race.workers) {
        INFO(result.detail);
        CHECK((result.status == WorkerStatus::kOptimal || result.status == WorkerStatus::kStopped));
        if (!result.solution.empty()) {
            CHECK(is_feasible(model, result.solution));
        }
        CHECK(result.exchange.publish_refused == 0);
        // Every worker's HiGHS polled the pool, whatever it found there.
        CHECK(result.exchange.polls > 0);
        published += result.exchange.published;
        // A publish is timed; the whole exchange holds the cutoffs and
        // imports beside it.  A HiGHS worker reads the pool only by import.
        CHECK((result.exchange.published == 0 || result.exchange.publish_s > 0.0));
        CHECK(result.exchange.pool_read_s == 0.0);
        CHECK(result.exchange.total_s() >= result.exchange.cutoff_s + result.exchange.import_s);
        CHECK(result.exchange.total_s() >= result.exchange.publish_s);
    }
    // Which worker publishes first is the scheduler's business; that someone
    // does is not.
    CHECK(published >= 1);
    // The setup, building the model the pool checks against and the pool,
    // took time, and the race's clock includes it.
    CHECK(race.setup_time_s > 0.0);
    CHECK(race.setup_time_s < race.run_time_s);
}

TEST_CASE("a race without exchange leaves every count at zero", "[highs][race][exchange]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const std::vector<WorkerResult> results =
        mip_concurrent::race_highs(model, std::vector<WorkerConfig>(2), kUnlimited, {},
                                   /*exchange=*/false)
            .workers;
    for (const WorkerResult& result : results) {
        INFO(result.detail);
        CHECK((result.status == WorkerStatus::kOptimal || result.status == WorkerStatus::kStopped));
        CHECK(result.exchange.published == 0);
        CHECK(result.exchange.imported == 0);
        CHECK(result.exchange.import_rejected == 0);
        CHECK(result.exchange.total_s() == 0.0);
    }
}

TEST_CASE("a race refuses a model it cannot exchange", "[highs][exchange]") {
    HighsLp model = tiny_mip();
    model.integrality_[1] = HighsVarType::kSemiContinuous;
    REQUIRE_THROWS_AS(
        mip_concurrent::race_highs(model, std::vector<WorkerConfig>(1), kUnlimited, {}),
        std::invalid_argument);
}

TEST_CASE("the pool checks at the loosest tolerance any worker runs with", "[highs][exchange]") {
    const double default_tolerance = mip_concurrent::exchange_tolerance({});
    REQUIRE(default_tolerance == kFeasTol);

    std::vector<WorkerConfig> configs(3);
    configs[1].options = {{.name = "mip_feasibility_tolerance", .value = "1e-4"},
                          {.name = "mip_feasibility_tolerance", .value = "1e-5"}};
    configs[2].options = {{.name = "mip_feasibility_tolerance", .value = "1e-8"}};
    // The last setting of a config wins, and the loosest config sets the pool's.
    REQUIRE(mip_concurrent::exchange_tolerance(configs) == 1e-5);

    // What a worker at 1e-5 accepts, a pool at HiGHS's default would refuse;
    // a pool at the loosest tolerance admits it.
    const HighsLp model = tiny_mip();
    const std::vector<double> slightly_off = {1.0 - 5e-6, 0.0};
    const OriginalModel at_default = original_of(model);
    ExchangePool default_pool(at_default, kCapacity);
    REQUIRE(default_pool.publish(1, slightly_off) == PublishResult::kInvalid);
    auto at_loosest =
        mip_concurrent::to_original_model(model, mip_concurrent::exchange_tolerance(configs));
    REQUIRE(at_loosest.has_value());
    ExchangePool loosest_pool(*at_loosest, kCapacity);
    REQUIRE(loosest_pool.publish(1, slightly_off) == PublishResult::kNewBest);

    // And a race with such a mix runs to the optimum, refusing nothing.
    const RaceResult race =
        mip_concurrent::race_highs(read(kInstancesDir + "/flugpl.mps"), configs, kUnlimited, {});
    CHECK(race.status == RaceStatus::kOptimal);
    for (const WorkerResult& result : race.workers) {
        INFO(result.detail);
        CHECK((result.status == WorkerStatus::kOptimal || result.status == WorkerStatus::kStopped));
        CHECK(result.exchange.publish_refused == 0);
    }
}

// Imports into a worker that already has an incumbent: the MIP start at
// flugpl's first incumbent, with the optimum in the pool.  HiGHS v1.15.1
// screened a supplied solution by comparing its original-space objective
// with its reduced upper bound, and dropped the import in the two
// offset-1e7 cases below (in general: when minimising, whenever its
// improvement was at most the reduced model's offset; when maximising,
// whenever the two objectives summed to at least minus that offset), which
// this repository's patch fixed (mip-concurrent #32).  v1.16 screens it in
// the reduced space itself, so it lands at every offset and sense.
TEST_CASE("an import into a worker with an incumbent, by offset and sense", "[highs][exchange]") {
    const HighsLp flugpl = read(kInstancesDir + "/flugpl.mps");
    const FlugplPoints points = flugpl_points(flugpl);

    struct Case {
        const char* name;
        ObjSense sense;
        double offset;
    };
    // Maximisations negate the costs, so the optimum stays the same point.
    const Case c = GENERATE(Case{"min_offset0", ObjSense::kMinimize, 0.0},
                            Case{"max_negative", ObjSense::kMaximize, 0.0},
                            Case{"min_offset_positive", ObjSense::kMinimize, 1e7},
                            Case{"max_positive", ObjSense::kMaximize, 1e7});
    INFO(c.name);
    HighsLp model = flugpl;
    model.sense_ = c.sense;
    model.offset_ = c.offset;
    if (c.sense == ObjSense::kMaximize) {
        for (double& cost : model.col_cost_) {
            cost = -cost;
        }
    }
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    REQUIRE(pool.publish(1, points.optimum) == PublishResult::kNewBest);

    const std::string start = write_start(model, points.first, c.name);
    const WorkerResult importer = run_on_pool(
        model, pool, 0, importer_config({{.name = "read_solution_file", .value = start}}));
    std::filesystem::remove(start);
    INFO(importer.detail);
    REQUIRE(importer.status == WorkerStatus::kOptimal);
    // The start was the worker's incumbent, and it published it.
    REQUIRE(importer.exchange.published >= 1);
    REQUIRE(importer.exchange.imported == 1);
    REQUIRE(importer.exchange.import_rejected == 0);
    REQUIRE(importer.primal_bound == Catch::Approx(pool.best_objective()));
}

TEST_CASE("a race's pool admits what its loosest worker accepts", "[highs][race][exchange]") {
    // A MIP start 5e-5 off integrality: a worker at 1e-4 takes it as its
    // incumbent and publishes it, which a pool at HiGHS's default 1e-6 would
    // refuse.  Presolve off, or HiGHS maps the start through presolve and
    // reports the rounded point instead.
    const HighsLp model = tiny_mip();
    const std::string start = write_start(model, {1.0 + 5e-5, 0.0}, "loose");
    WorkerConfig loose;
    loose.options = {{.name = "mip_feasibility_tolerance", .value = "1e-4"},
                     {.name = "presolve", .value = "off"},
                     {.name = "read_solution_file", .value = start}};
    const std::vector<WorkerResult> results =
        mip_concurrent::race_highs(model, std::vector<WorkerConfig>{loose}, kUnlimited, {}).workers;
    std::filesystem::remove(start);
    REQUIRE(results.size() == 1);
    INFO(results[0].detail);
    REQUIRE(results[0].status == WorkerStatus::kOptimal);
    REQUIRE(results[0].exchange.published >= 1);
    REQUIRE(results[0].exchange.publish_refused == 0);
}

TEST_CASE("the dual worker exports its bounds unless it imports only", "[highs][bounds]") {
    // mip-concurrent #44: the seat keeping strong dual reductions and
    // symmetry handling shares its bounds, as SCIP's first solver does,
    // unless `exports_bounds` is off.  One worker, one thread.
    const HighsLp model = read(kInstancesDir + "/egout.mps");
    const OriginalModel original = original_of(model);
    const bool exports = GENERATE(true, false);
    INFO("exports " << exports);
    WorkerConfig dual;
    dual.dual_worker = true;
    dual.exports_bounds = exports;
    ExchangePool pool(original, kCapacity);
    mip_concurrent::BoundPool bounds(original.col_lower, original.col_upper);
    WorkerResult result;
    std::jthread([&] {
        result = mip_concurrent::run_highs_worker(model, dual, std::stop_token{}, kNoDeadline,
                                                  &pool, 0, nullptr, true, nullptr, &bounds);
    }).join();
    REQUIRE(result.status == WorkerStatus::kOptimal);
    CHECK((result.exchange.bounds_exported > 0) == exports);
}

TEST_CASE("a worker exports continuous columns' bounds only when asked", "[highs][bounds]") {
    // The adapter's switch reaches HiGHS's hook: egout's continuous columns
    // get tighter in its presolve and propagation, and only a worker asked to
    // share them puts them in the bound pool.  One worker, one thread.
    const HighsLp model = read(kInstancesDir + "/egout.mps");
    const OriginalModel original = original_of(model);
    const bool continuous = GENERATE(false, true);
    INFO("continuous " << continuous);
    ExchangePool pool(original, kCapacity);
    mip_concurrent::BoundPool bounds(original.col_lower, original.col_upper);
    WorkerResult result;
    std::jthread([&] {
        result =
            mip_concurrent::run_highs_worker(model, WorkerConfig{}, std::stop_token{}, kNoDeadline,
                                             &pool, 0, nullptr, true, nullptr, &bounds, continuous);
    }).join();
    REQUIRE(result.status == WorkerStatus::kOptimal);
    REQUIRE(result.exchange.bounds_exported > 0);
    mip_concurrent::BoundCursor cursor;
    std::vector<mip_concurrent::BoundChange> changes;
    bounds.pull(cursor, changes);
    std::size_t continuous_cols = 0;
    for (const mip_concurrent::BoundChange& change : changes) {
        continuous_cols +=
            static_cast<std::size_t>(model.integrality_[change.col] == HighsVarType::kContinuous);
    }
    CHECK((continuous_cols > 0) == continuous);
}
