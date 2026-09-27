// The race's stop conditions and final result with HiGHS workers, one test
// per condition.  Which one fires is fixed by construction, not by timing:
// a race without exchange has no gap stop of its own; one worker at a gap
// of 100% meets the race's gap at its first incumbent; a limit of 1e-9 s
// has expired before any worker starts.  Bundled instances only.

#include "feasibility.h"
#include "Highs.h"
#include "highs_worker.h"
#include "race.h"
#include "race_board.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

using mip_concurrent::GapLimits;
using mip_concurrent::RaceResult;
using mip_concurrent::RaceStatus;
using mip_concurrent::StopReason;
using mip_concurrent::WorkerConfig;
using mip_concurrent::WorkerResult;
using mip_concurrent::WorkerStatus;

namespace {

const std::string kInstancesDir = INSTANCES_DIR;
constexpr double kUnlimited = std::numeric_limits<double>::infinity();
constexpr double kInf = std::numeric_limits<double>::infinity();

// flugpl's optimal objective (MIPLIB 3).
constexpr double kFlugplOptimum = 1201500.0;

HighsLp read(const std::string& name) {
    auto model = mip_concurrent::read_model(kInstancesDir + "/" + name);
    REQUIRE(model.has_value());
    return *model;
}

std::vector<WorkerConfig> seeded(std::size_t workers) {
    std::vector<WorkerConfig> configs(workers);
    for (std::size_t i = 0; i < workers; ++i) {
        configs[i].seed = static_cast<int>(i);
    }
    return configs;
}

}  // namespace

TEST_CASE("a worker's optimality proof ends the race", "[highs][race][termination]") {
    // Without exchange the board has no pool, so no gap stop: the race can
    // only end on a worker's own proof.
    const HighsLp model = read("flugpl.mps");
    const RaceResult race =
        mip_concurrent::race_highs(model, seeded(2), kUnlimited, {}, /*exchange=*/false);
    CHECK(race.reason == StopReason::kOptimal);
    CHECK(race.status == RaceStatus::kOptimal);
    CHECK(race.objective == Catch::Approx(kFlugplOptimum));
    CHECK(is_feasible(model, race.solution));
    REQUIRE(race.winner);
    const std::size_t winner = race.winner.value_or(0);
    CHECK(race.workers[winner].primal_bound == Catch::Approx(race.objective));
    CHECK(race.dual_bound <= race.objective);
    CHECK(race.gap <= GapLimits{}.relative);
}

TEST_CASE("the race's gap limit ends the race", "[highs][race][termination]") {
    // At a gap of 100%, the pool's first solution and the root's dual bound
    // are within it: the board stops at the callback that publishes it,
    // before the worker's own HiGHS could end the run at the same gap.
    const HighsLp model = read("bell5.mps");
    const RaceResult race =
        mip_concurrent::race_highs(model, seeded(1), kUnlimited, {},
                                   /*exchange=*/true, GapLimits{.relative = 1.0});
    INFO(race.workers[0].detail);
    CHECK(race.reason == StopReason::kGapLimit);
    CHECK(race.status == RaceStatus::kOptimal);
    CHECK(race.gap <= 1.0);
    CHECK(std::isfinite(race.dual_bound));
    CHECK(is_feasible(model, race.solution));
    CHECK(race.winner == std::optional<std::size_t>(0));
}

TEST_CASE("the race's time limit ends the race", "[highs][race][termination]") {
    const HighsLp model = read("bell5.mps");
    const RaceResult race = mip_concurrent::race_highs(model, seeded(2), 1e-9, {});
    CHECK(race.status == RaceStatus::kTimeLimit);
    // Every worker returned stopped, the last of them stopping the race.
    CHECK(race.reason == StopReason::kWorkersDone);
    for (const WorkerResult& worker : race.workers) {
        CHECK(worker.status == WorkerStatus::kStopped);
    }
}

TEST_CASE("a stop from outside ends the race interrupted", "[highs][race][termination]") {
    const HighsLp model = read("bell5.mps");
    std::stop_source stop;
    stop.request_stop();
    const RaceResult race = mip_concurrent::race_highs(model, seeded(2), kUnlimited, stop);
    CHECK(race.status == RaceStatus::kInterrupted);
    CHECK(race.reason == StopReason::kWorkersDone);
    CHECK(race.objective == kInf);
    CHECK(race.solution.empty());
    CHECK_FALSE(race.winner);
}

TEST_CASE("a proof of infeasibility ends the race infeasible", "[highs][race][termination]") {
    // x + y >= 3 with x, y binary.
    HighsLp model;
    model.num_col_ = 2;
    model.num_row_ = 1;
    model.sense_ = ObjSense::kMinimize;
    model.col_cost_ = {1.0, 1.0};
    model.col_lower_ = {0.0, 0.0};
    model.col_upper_ = {1.0, 1.0};
    model.row_lower_ = {3.0};
    model.row_upper_ = {kInf};
    model.a_matrix_.format_ = MatrixFormat::kColwise;
    model.a_matrix_.num_col_ = 2;
    model.a_matrix_.num_row_ = 1;
    model.a_matrix_.start_ = {0, 1, 2};
    model.a_matrix_.index_ = {0, 0};
    model.a_matrix_.value_ = {1.0, 1.0};
    model.integrality_ = {HighsVarType::kInteger, HighsVarType::kInteger};
    const RaceResult race = mip_concurrent::race_highs(model, seeded(2), kUnlimited, {});
    CHECK(race.status == RaceStatus::kInfeasible);
    CHECK(race.reason == StopReason::kInfeasible);
    CHECK(race.objective == kInf);
    CHECK(race.dual_bound == kInf);
    CHECK_FALSE(race.winner);
}

TEST_CASE("a worker at a tighter tolerance proves no infeasibility", "[highs][race][termination]") {
    // x + y = 1 + 5e-5 over integers: feasible at 1e-4, infeasible at HiGHS's
    // default 1e-6.  The race's tolerance is its loosest worker's, 1e-4; that
    // worker is held to its node limit before it finds anything, so the only
    // "infeasible" comes from the default-tolerance worker, which is not a
    // proof at the race's tolerance.
    HighsLp model;
    model.num_col_ = 2;
    model.num_row_ = 1;
    model.sense_ = ObjSense::kMinimize;
    model.col_cost_ = {1.0, 1.0};
    model.col_lower_ = {0.0, 0.0};
    model.col_upper_ = {10.0, 10.0};
    model.row_lower_ = {1.0 + 5e-5};
    model.row_upper_ = {1.0 + 5e-5};
    model.a_matrix_.format_ = MatrixFormat::kColwise;
    model.a_matrix_.num_col_ = 2;
    model.a_matrix_.num_row_ = 1;
    model.a_matrix_.start_ = {0, 1, 2};
    model.a_matrix_.index_ = {0, 0};
    model.a_matrix_.value_ = {1.0, 1.0};
    model.integrality_ = {HighsVarType::kInteger, HighsVarType::kInteger};
    std::vector<WorkerConfig> configs(2);
    configs[0].options = {{.name = "mip_feasibility_tolerance", .value = "1e-4"},
                          {.name = "presolve", .value = "off"},
                          {.name = "mip_max_nodes", .value = "0"}};
    const RaceResult race = mip_concurrent::race_highs(model, configs, kUnlimited, {});
    INFO(race.workers[0].detail << " / " << race.workers[1].detail);
    CHECK(race.workers[1].status == WorkerStatus::kInfeasible);
    // The result records which worker ran at the race's tolerance, which
    // `summarize` takes bounds and proofs from.
    CHECK(race.workers[0].at_race_tolerance);
    CHECK_FALSE(race.workers[1].at_race_tolerance);
    CHECK(race.reason != StopReason::kInfeasible);
    CHECK(race.status != RaceStatus::kInfeasible);
}

TEST_CASE("seats all tighter than the default still prove infeasibility",
          "[highs][race][termination]") {
    // The race's tolerance is its loosest seat's, 1e-7 here, not HiGHS's
    // default: every worker is at it, so their "infeasible" is a proof.
    const HighsLp model = read("infeasible-mip0.mps");
    std::vector<WorkerConfig> configs(2);
    for (WorkerConfig& config : configs) {
        config.options = {{.name = "mip_feasibility_tolerance", .value = "1e-7"}};
    }
    const RaceResult race = mip_concurrent::race_highs(model, configs, kUnlimited, {});
    CHECK(race.reason == StopReason::kInfeasible);
    CHECK(race.status == RaceStatus::kInfeasible);
}
