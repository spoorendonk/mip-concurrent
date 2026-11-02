// The side race of the root LP (#96): IPX with crossover and PDLP with
// crossover on the original model's LP relaxation, the first optimal basis
// published once, the other solve stopped.  Every stop here is a poll's Nth
// call or a stop requested before the race, never a clock.

#include "Highs.h"
#include "highs_portfolio.h"
#include "highs_root_lp_race.h"
#include "highs_worker.h"
#include "instances.h"
#include "portfolio.h"
#include "race.h"
#include "race_board.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cmath>
#include <cstdint>
#include <functional>
#include <stop_token>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using mip_concurrent::race_root_lp;
using mip_concurrent::RootLpBasis;
using mip_concurrent::RootLpSlot;
using mip_concurrent::RootLpSolver;
using mip_concurrent::solve_root_lp_side;

namespace {

const std::string kInstancesDir = kInstancesPath;

HighsLp read(const std::string& name) {
    Highs highs;
    highs.setOptionValue("output_flag", false);
    REQUIRE(highs.readModel(kInstancesDir + "/" + name + ".mps") != HighsStatus::kError);
    return highs.getLp();
}

HighsLp relaxation(HighsLp model) {
    model.integrality_.clear();
    return model;
}

// True from its `n`th call on.
struct NthCall {
    std::int64_t n;
    std::int64_t calls = 0;
    bool operator()() { return ++calls >= n; }
};

// One side solve on a thread of its own, as the race runs it: HiGHS keeps its
// task scheduler per thread, and this one may have run others.
HighsModelStatus side_solve(const HighsLp& relaxation, RootLpSolver solver,
                            const std::function<bool()>& stop, RootLpSlot& slot) {
    HighsModelStatus status = HighsModelStatus::kNotset;
    std::jthread([&] { status = solve_root_lp_side(relaxation, solver, stop, slot); }).join();
    return status;
}

// `basis`, set on a fresh LP solve of `model`'s relaxation, is optimal at
// once, at its own objective.  The solve runs on a thread of its own; the
// checks run here, so a failure reports instead of terminating.
void check_optimal_basis(const HighsLp& model, const RootLpBasis& basis) {
    HighsStatus set = HighsStatus::kError;
    HighsStatus ran = HighsStatus::kError;
    HighsModelStatus status = HighsModelStatus::kNotset;
    HighsInt iterations = -1;
    double objective = 0.0;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        highs.setOptionValue("threads", HighsInt{1});
        highs.setOptionValue("presolve", "off");
        if (highs.passModel(relaxation(model)) == HighsStatus::kError) {
            return;
        }
        HighsBasis warm;
        warm.col_status = basis.col_status;
        warm.row_status = basis.row_status;
        warm.valid = true;
        set = highs.setBasis(warm);
        ran = highs.run();
        status = highs.getModelStatus();
        iterations = highs.getInfo().simplex_iteration_count;
        objective = highs.getInfo().objective_function_value;
    }).join();
    REQUIRE(set == HighsStatus::kOk);
    REQUIRE(ran == HighsStatus::kOk);
    REQUIRE(status == HighsModelStatus::kOptimal);
    CHECK(iterations <= 5);
    CHECK(std::abs(objective - basis.objective) <= 1e-6 * (1.0 + std::abs(objective)));
}

}  // namespace

TEST_CASE("the side race publishes an optimal basis of the LP relaxation", "[race][root-lp-race]") {
    const char* name = GENERATE("egout", "bell5", "gesa2");
    INFO(name);
    const HighsLp model = read(name);
    RootLpSlot slot;
    const std::stop_source never;
    const auto end = race_root_lp(model, never.get_token(), slot);
    REQUIRE(slot.state() == RootLpSlot::State::kReady);
    const RootLpBasis& basis = slot.basis();
    INFO("winner " << basis.solver << " ipx " << static_cast<int>(end.ipx) << " pdlp "
                   << static_cast<int>(end.pdlp));
    const bool ipx_won = basis.solver == "ipx";
    CHECK((ipx_won ? end.ipx : end.pdlp) == HighsModelStatus::kOptimal);
    // The loser was stopped, or finished before it saw the claim.
    const HighsModelStatus loser = ipx_won ? end.pdlp : end.ipx;
    CHECK((loser == HighsModelStatus::kInterrupt || loser == HighsModelStatus::kOptimal));

    check_optimal_basis(model, basis);
}

TEST_CASE("each side solve alone publishes an optimal basis", "[race][root-lp-race]") {
    const char* name = GENERATE("egout", "bell5", "gesa2");
    const RootLpSolver solver = GENERATE(RootLpSolver::kIpx, RootLpSolver::kPdlp);
    INFO(name << (solver == RootLpSolver::kIpx ? " ipx" : " pdlp"));
    const HighsLp model = read(name);
    RootLpSlot slot;
    const std::function<bool()> never = [] { return false; };
    CHECK(side_solve(relaxation(model), solver, never, slot) == HighsModelStatus::kOptimal);
    REQUIRE(slot.state() == RootLpSlot::State::kReady);
    CHECK(slot.basis().solver == (solver == RootLpSolver::kIpx ? "ipx" : "pdlp"));
    check_optimal_basis(model, slot.basis());
}

TEST_CASE("a stop before the side race ends both solves without a result", "[race][root-lp-race]") {
    RootLpSlot slot;
    std::stop_source stop;
    stop.request_stop();
    // gesa2, which LP presolve does not solve outright: each solve's first
    // poll inside the solver ends it.
    const auto end = race_root_lp(read("gesa2"), stop.get_token(), slot);
    CHECK(end.ipx == HighsModelStatus::kInterrupt);
    CHECK(end.pdlp == HighsModelStatus::kInterrupt);
    CHECK(slot.state() == RootLpSlot::State::kEmpty);
}

TEST_CASE("a stop during a side solve ends it without a result", "[race][root-lp-race]") {
    const RootLpSolver solver = GENERATE(RootLpSolver::kIpx, RootLpSolver::kPdlp);
    const HighsLp lp = relaxation(read("gesa2"));
    // The solve's own polls, unstopped: all but the last call, which
    // `solve_root_lp_side` makes after the solve.  The 3rd call lands inside
    // the solve only if there are more than 3.
    RootLpSlot unstopped_slot;
    NthCall count{.n = INT64_MAX};
    REQUIRE(side_solve(lp, solver, std::ref(count), unstopped_slot) == HighsModelStatus::kOptimal);
    REQUIRE(count.calls > 3);

    RootLpSlot slot;
    NthCall nth{.n = 3};
    const std::function<bool()> stop = std::ref(nth);
    CHECK(side_solve(lp, solver, stop, slot) == HighsModelStatus::kInterrupt);
    CHECK(nth.calls >= 3);
    CHECK(slot.state() == RootLpSlot::State::kOpen);
    slot.close();
    CHECK(slot.state() == RootLpSlot::State::kEmpty);
}

TEST_CASE("a claimed slot stops the other side solve and keeps the first result",
          "[race][root-lp-race]") {
    const RootLpSolver solver = GENERATE(RootLpSolver::kIpx, RootLpSolver::kPdlp);
    RootLpSlot slot;
    REQUIRE(slot.publish({.objective = 1.0, .solver = "first"}));
    CHECK_FALSE(slot.publish({.objective = 2.0, .solver = "second"}));
    const std::function<bool()> never = [] { return false; };
    CHECK(side_solve(relaxation(read("gesa2")), solver, never, slot) ==
          HighsModelStatus::kInterrupt);
    slot.close();
    REQUIRE(slot.state() == RootLpSlot::State::kReady);
    CHECK(slot.basis().solver == "first");
    CHECK(slot.basis().objective == 1.0);
}

namespace {

// A race of `name` under `mode` and `threshold` with four threads, checked:
// the side race ran exactly when `runs`; a winner has a time and none has
// neither; every seat, and only a seat, of a race with the side race passed
// its root once; a seat took a basis only one the side race published.
void check_root_lp_race(const char* name, mip_concurrent::RootLpRace mode, double threshold,
                        bool runs) {
    const HighsLp model = read(name);
    const auto portfolio = mip_concurrent::parse_portfolio(mip_concurrent::kDefaultPortfolio);
    REQUIRE(portfolio.has_value());
    const std::vector<mip_concurrent::WorkerConfig> configs =
        mip_concurrent::assign_seats(*portfolio, 4, 0);
    mip_concurrent::HeuristicSettings settings;
    settings.root_lp_race = mode;
    settings.root_lp_race_min_nonzeros = threshold;
    const mip_concurrent::RaceResult race = mip_concurrent::race_highs(
        model, configs, mip_concurrent::kNoTimeLimit, {},
        /*exchange=*/true, {}, mip_concurrent::BoundSharing::kAll, settings);
    CHECK(race.status == mip_concurrent::RaceStatus::kOptimal);
    CHECK(race.root_lp_race == runs);
    CHECK(race.root_lp_race_winner.empty() == !race.root_lp_race_s.has_value());
    if (!race.root_lp_race_winner.empty()) {
        CHECK((race.root_lp_race_winner == "ipx" || race.root_lp_race_winner == "pdlp"));
    }
    REQUIRE(race.workers.size() == configs.size());
    for (std::size_t i = 0; i < configs.size(); ++i) {
        INFO("worker " << i);
        const mip_concurrent::WorkerResult& worker = race.workers[i];
        const bool seat = configs[i].kind == mip_concurrent::WorkerKind::kMip;
        CHECK(worker.root_passed.has_value() == (runs && seat));
        CHECK(worker.root_lp_iterations.has_value() == worker.root_basis_taken.has_value());
        if (!runs || !seat) {
            CHECK_FALSE(worker.root_basis_taken.has_value());
            continue;
        }
        if (worker.root_basis_taken.value_or(false)) {
            CHECK_FALSE(race.root_lp_race_winner.empty());
        }
    }
}

}  // namespace

// Four different races, none repeated: off and auto past its threshold on
// egout, on and auto short of it on bell5, each instance a case of its own.
TEST_CASE("a race on egout runs the side race for auto past its threshold, not for off",
          "[race][root-lp-race]") {
    using mip_concurrent::RootLpRace;
    const auto [mode, threshold, runs] = GENERATE(std::tuple{RootLpRace::kOff, 0.0, false},
                                                  std::tuple{RootLpRace::kAuto, 0.0, true});
    INFO("mode " << static_cast<int>(mode));
    check_root_lp_race("egout", mode, threshold, runs);
}

TEST_CASE("a race on bell5 runs the side race for on, not for auto short of its threshold",
          "[race][root-lp-race]") {
    using mip_concurrent::RootLpRace;
    const auto [mode, threshold, runs] = GENERATE(std::tuple{RootLpRace::kOn, 1e12, true},
                                                  std::tuple{RootLpRace::kAuto, 1e12, false});
    INFO("mode " << static_cast<int>(mode));
    check_root_lp_race("bell5", mode, threshold, runs);
}
