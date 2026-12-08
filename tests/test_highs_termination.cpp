// The race's stop conditions and final result with HiGHS workers, one test
// per condition.  Which one fires is fixed by construction, not by timing:
// a race without exchange has no gap stop of its own; one worker at a gap
// of 100% meets the race's gap at its first incumbent; a limit of 1e-9 s
// has expired before any worker starts.  Bundled instances, one generated
// market-split model no test solves, and small models written in their tests.

#include "exchange_pool.h"
#include "feasibility.h"
#include "Highs.h"
#include "highs_original_model.h"
#include "highs_run.h"
#include "highs_worker.h"
#include "instances.h"
#include "ipm/ipx/lp_solver.h"
#include "ipm/IpxWrapper.h"
#include "lp_data/HighsModelUtils.h"
#include "mip/HighsCliqueTable.h"
#include "mip/HighsCutPool.h"
#include "mip/HighsGFkSolve.h"
#include "mip/HighsMipSolver.h"
#include "mip/HighsMipSolverData.h"
#include "mip/HighsMipWorker.h"
#include "original_model.h"
#include "race.h"
#include "race_board.h"
#include "util/HighsRandom.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using mip_concurrent::ExchangePool;
using mip_concurrent::GapLimits;
using mip_concurrent::RaceResult;
using mip_concurrent::RaceStatus;
using mip_concurrent::StopReason;
using mip_concurrent::WorkerConfig;
using mip_concurrent::WorkerResult;
using mip_concurrent::WorkerStatus;

namespace {

const std::string kInstancesDir = kInstancesPath;
constexpr double kUnlimited = std::numeric_limits<double>::infinity();
constexpr double kInf = std::numeric_limits<double>::infinity();

// flugpl's optimal objective (MIPLIB 3).
constexpr double kFlugplOptimum = 1201500.0;

HighsLp read(const std::string& name) {
    auto model = mip_concurrent::read_model(kInstancesDir + "/" + name);
    REQUIRE(model.has_value());
    return *model;
}

// A market-split instance (Cornuejols and Dawande): `rows` equations
// sum_j a_ij x_j + s+_i - s-_i = floor(sum_j a_ij / 2) over binary x, with
// a_ij in [0, 99] from a fixed LCG, minimising the slacks.  At 5 x 40 no
// branch-and-bound proves it in a test's lifetime, so a solve on it ends only
// on a stop; x = 0 is feasible, so the first incumbent comes at once.
HighsLp market_split(int rows, int cols) {
    HighsLp lp;
    lp.num_col_ = cols + (2 * rows);
    lp.num_row_ = rows;
    lp.sense_ = ObjSense::kMinimize;
    std::uint64_t state = 12345;
    std::vector<std::vector<double>> a(rows, std::vector<double>(cols));
    for (std::vector<double>& row : a) {
        double sum = 0.0;
        for (double& value : row) {
            state = (state * 6364136223846793005ULL) + 1442695040888963407ULL;
            value = static_cast<double>((state >> 33) % 100);
            sum += value;
        }
        lp.row_lower_.push_back(std::floor(sum / 2.0));
        lp.row_upper_.push_back(std::floor(sum / 2.0));
    }
    lp.a_matrix_.format_ = MatrixFormat::kColwise;
    lp.a_matrix_.num_col_ = lp.num_col_;
    lp.a_matrix_.num_row_ = rows;
    lp.a_matrix_.start_ = {0};
    const auto add_column = [&lp](double cost, double upper, HighsVarType type,
                                  const std::vector<std::pair<int, double>>& entries) {
        lp.col_cost_.push_back(cost);
        lp.col_lower_.push_back(0.0);
        lp.col_upper_.push_back(upper);
        lp.integrality_.push_back(type);
        for (const auto& [row, value] : entries) {
            lp.a_matrix_.index_.push_back(row);
            lp.a_matrix_.value_.push_back(value);
        }
        lp.a_matrix_.start_.push_back(static_cast<HighsInt>(lp.a_matrix_.index_.size()));
    };
    for (int j = 0; j < cols; ++j) {
        std::vector<std::pair<int, double>> entries;
        for (int i = 0; i < rows; ++i) {
            if (a[i][j] != 0.0) {
                entries.emplace_back(i, a[i][j]);
            }
        }
        add_column(0.0, 1.0, HighsVarType::kInteger, entries);
    }
    for (int i = 0; i < rows; ++i) {
        add_column(1.0, kInf, HighsVarType::kContinuous, {{i, 1.0}});
        add_column(1.0, kInf, HighsVarType::kContinuous, {{i, -1.0}});
    }
    return lp;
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

TEST_CASE("a stop before the deadline ends the race interrupted, not timed out",
          "[highs][race][termination]") {
    // The stop comes before the race begins and the limit is so small that
    // every worker joins after the deadline: the race was interrupted all
    // the same.
    const HighsLp model = read("bell5.mps");
    std::stop_source stop;
    stop.request_stop();
    const RaceResult race = mip_concurrent::race_highs(model, seeded(2), 1e-9, stop);
    CHECK(race.status == RaceStatus::kInterrupted);
    CHECK(race.reason == StopReason::kWorkersDone);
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

TEST_CASE("a stop from another thread ends a worker mid-solve through HiGHS's terminator",
          "[highs][race][termination]") {
    // The worker publishes its first incumbent from inside HiGHS's solve,
    // and the stop comes from this thread only after that, so it lands in
    // the running solve: in the root's LPs, a RINS/RENS sub-MIP, strong
    // branching or the tree, wherever HiGHS happens to be.  The worker
    // answers no interrupt callback and HiGHS cannot finish this model on
    // its own, so the run ends only because the terminator reached the code
    // running at the stop; kHighsInterrupt is the status only the terminator
    // sets.  A node limit the stop always beats bounds the run's effort, so
    // a terminator that fails to reach HiGHS fails the test at that limit
    // instead of hanging it.
    const HighsLp model = market_split(5, 40);
    auto original = mip_concurrent::to_original_model(model, kFeasTol);
    REQUIRE(original.has_value());
    ExchangePool pool(*original, 10);
    WorkerConfig config;
    config.options = {{.name = "mip_max_nodes", .value = "100000"}};
    std::stop_source stop;
    std::atomic<bool> returned{false};
    WorkerResult result;
    std::jthread worker([&] {
        result = mip_concurrent::run_highs_worker(model, config, stop.get_token(),
                                                  std::chrono::steady_clock::time_point::max(),
                                                  &pool, 0);
        returned.store(true, std::memory_order_release);
    });
    while (pool.version() == 0 && !returned.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    REQUIRE_FALSE(returned.load(std::memory_order_acquire));  // published, still solving
    stop.request_stop();
    worker.join();
    INFO(result.detail);
    CHECK(result.status != WorkerStatus::kOtherLimit);  // not the node limit
    CHECK(result.status == WorkerStatus::kStopped);
    CHECK(result.detail == Highs{}.modelStatusToString(HighsModelStatus::kHighsInterrupt));
    CHECK(std::isfinite(result.primal_bound));
}

TEST_CASE("a terminator set before the run stops the MIP at its first limit check",
          "[highs][termination]") {
    const HighsLp model = read("bell5.mps");
    Highs highs;
    highs.setOptionValue("output_flag", false);
    mip_concurrent::cpu_long_lived(highs).value();
    REQUIRE(highs.passModel(model) == HighsStatus::kOk);
    std::atomic<HighsModelStatus> terminator{HighsModelStatus::kHighsInterrupt};
    highs.setMipTerminator(&terminator);
    highs.run();
    CHECK(highs.getModelStatus() == HighsModelStatus::kHighsInterrupt);
    CHECK(highs.getInfo().mip_node_count == 0);
}

namespace {

// A top-level HighsMipSolver as a worker runs one: a timeless log (one line
// per display call) on a fresh one-thread scheduler, profiled, `record` its
// terminator, and every log line handed to `on_log`.  The log fixes points
// in a solve by its own effort, not by the clock.  Build, run and destroy it
// on the solve's own thread; members go in reverse, the solver first.
struct WorkerMip {
    Highs highs;
    HighsProfiling profiling;
    HighsCallback callback{&highs};
    HighsSolution none;
    std::optional<HighsMipSolver> solver;

    WorkerMip(const HighsLp& model, std::atomic<HighsModelStatus>& record, HighsInt max_nodes,
              std::function<void(const std::string&)> on_log) {
        highs.setOptionValue("output_flag", true);
        highs.setOptionValue("log_to_console", false);
        highs.setOptionValue("timeless_log", true);
        highs.setOptionValue("mip_min_logging_interval", 0.0);
        highs.setOptionValue("threads", HighsInt{1});
        mip_concurrent::cpu_long_lived(highs).value();
        highs.setOptionValue("mip_max_nodes", max_nodes);
        REQUIRE(highs.passModel(model) == HighsStatus::kOk);
        REQUIRE(highs.initializeMultiThreading() == HighsStatus::kOk);
        // The analyzer takes libc++'s `std::function` buffer, moved into the
        // callback, as leaked (macOS).
        // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
        highs.setCallback([on_log = std::move(on_log)](int /*type*/, const std::string& message,
                                                       const HighsCallbackOutput* /*out*/,
                                                       HighsCallbackInput* /*in*/,
                                                       void* /*data*/) { on_log(message); });
        highs.startCallback(kCallbackLogging);
        highs.initializeProfiling(&profiling);
        none.value_valid = false;
        solver.emplace(callback, highs.getOptions(), model, none);
        solver->setProfiling(&profiling);
        solver->initialiseTerminator(1, 0, &record);
    }
};

// A sub-MIP as HiGHS's solveSubMip (HighsPrimalHeuristics.cpp) builds one:
// a HighsMipSolver with `submip` set, one level down, sharing its parent's
// callback and profiling, its terminator taken from the parent's through
// `initialiseTerminator(parent)`.  A sub-MIP answers no user interrupt and
// the options set no time limit, so its limit checks and its LP
// relaxations' simplex can stop it only through that terminator.  The
// parent is a top-level HighsMipSolver on the same model, given `record`
// already terminated, so it stops at its first limit check with its solver
// data built.
//
// With `stop_at_line` 0 the sub-MIP inherits the record terminated.
// Otherwise the record is reset, and another thread stores the stop, as
// the race's stop bridge does, once the sub-MIP has logged `stop_at_line`
// lines: its log is timeless, one line per display call, so that point is
// fixed by the solve's own effort, not by the clock, and the stop lands in
// the running sub-MIP.  The log is only the trigger; the stop itself goes
// through the record alone.  Both solvers run on a fresh thread whose HiGHS
// scheduler has one thread, as a worker's does.
struct SubMipRun {
    HighsModelStatus parent_status = HighsModelStatus::kNotset;
    HighsModelStatus status = HighsModelStatus::kNotset;
    HighsModelStatus termination_status = HighsModelStatus::kNotset;
    int64_t nodes = -1;
    int64_t lp_iterations = -1;
    int lines = 0;             // the sub-MIP's log lines
    std::string trigger_line;  // the one after which the stop was requested
};

SubMipRun run_sub_mip(const HighsLp& model, HighsInt max_nodes, int stop_at_line) {
    SubMipRun run;
    std::atomic<HighsModelStatus> record{HighsModelStatus::kHighsInterrupt};
    std::atomic<bool> request{false};
    std::jthread([&] {
        bool counting = false;
        WorkerMip mip(model, record, max_nodes, [&](const std::string& message) {
            if (counting && ++run.lines == stop_at_line) {
                run.trigger_line = message;
                request.store(true, std::memory_order_release);
                request.notify_one();
            }
        });
        HighsMipSolver& parent = *mip.solver;
        parent.run();
        run.parent_status = parent.modelstatus_;

        HighsMipSolver sub(mip.callback, mip.highs.getOptions(), model, mip.none, /*submip=*/true,
                           /*submip_level=*/1);
        sub.initialiseTerminator(parent);
        sub.setProfiling(&mip.profiling);
        std::jthread stopper;
        if (stop_at_line > 0) {
            record.store(HighsModelStatus::kNotset, std::memory_order_release);
            stopper = std::jthread([&](const std::stop_token& cancel) {
                const std::stop_callback wake(cancel, [&] {
                    request.store(true, std::memory_order_release);
                    request.notify_one();
                });
                request.wait(false, std::memory_order_acquire);
                if (!cancel.stop_requested()) {
                    record.store(HighsModelStatus::kHighsInterrupt, std::memory_order_release);
                }
            });
        }
        counting = true;
        sub.run();
        counting = false;
        stopper = {};  // a stop never requested is cancelled, then joined
        run.status = sub.modelstatus_;
        run.termination_status = sub.terminationStatus();
        run.nodes = sub.mipdata_->num_nodes;
        run.lp_iterations = sub.mipdata_->total_lp_iterations;
    }).join();
    return run;
}

}  // namespace

TEST_CASE("a sub-MIP inherits its parent's terminated terminator and stops at once",
          "[highs][termination]") {
    // It ends after presolve, before setup and the root LP.
    const SubMipRun run = run_sub_mip(market_split(5, 40), kHighsIInf, 0);
    REQUIRE(run.parent_status == HighsModelStatus::kHighsInterrupt);
    CHECK(run.status == HighsModelStatus::kHighsInterrupt);
    CHECK(run.termination_status == HighsModelStatus::kHighsInterrupt);
    CHECK(run.nodes == 0);
    CHECK(run.lp_iterations == 0);
}

TEST_CASE("a stop from another thread ends a running sub-MIP through its terminator",
          "[highs][race][termination]") {
    // The sub-MIP solves a market-split model it cannot finish, its effort
    // bounded by a node limit that would end it with kSolutionLimit had the
    // stop not reached it.  The stop is requested in its tree search, after
    // `kTriggerLine` log lines.  kHighsInterrupt is set only by the
    // terminator, and it is the termination status solveSubMip hands back to
    // the parent's worker (setHeurTerminationStatus), which ends the parent
    // too.
    constexpr HighsInt kNodeBound = 100000;
    constexpr int kTriggerLine = 100;
    const SubMipRun run = run_sub_mip(market_split(5, 40), kNodeBound, kTriggerLine);
    REQUIRE(run.parent_status == HighsModelStatus::kHighsInterrupt);
    INFO("nodes " << run.nodes << ", LP iterations " << run.lp_iterations << ", log lines "
                  << run.lines << ", stop requested after: " << run.trigger_line);
    REQUIRE(run.lines >= kTriggerLine);
    // The trigger is a display line, its first number the nodes explored:
    // the stop was requested in the tree, past the root.
    const std::size_t digits = run.trigger_line.find_first_of("0123456789");
    REQUIRE(digits != std::string::npos);
    const int64_t nodes_at_request = std::stoll(run.trigger_line.substr(digits));
    CHECK(nodes_at_request > 0);
    CHECK(run.status == HighsModelStatus::kHighsInterrupt);
    CHECK(run.termination_status == HighsModelStatus::kHighsInterrupt);
    CHECK(run.nodes >= nodes_at_request);
    CHECK(run.nodes < kNodeBound);
}

TEST_CASE("the simplex bails out on its terminator", "[highs][termination]") {
    // What HighsLpRelaxation attaches to each LP relaxation: its MIP
    // solver's terminator, here a one-instance one, already terminated.
    Highs highs;
    highs.setOptionValue("output_flag", false);
    highs.setOptionValue("presolve", kHighsOffString);
    highs.setOptionValue("solver", kSimplexString);
    REQUIRE(highs.readModel(kInstancesDir + "/25fv47.mps") == HighsStatus::kOk);
    std::atomic<HighsModelStatus> record{HighsModelStatus::kHighsInterrupt};
    HighsTerminator terminator{};
    terminator.initialise(1, 0, &record);
    REQUIRE(terminator.terminated());
    highs.setSimplexTerminator(&terminator);
    highs.run();
    CHECK(highs.getModelStatus() == HighsModelStatus::kInterrupt);
    const HighsInt interrupted_iterations = highs.getInfo().simplex_iteration_count;

    // Detached, the same solve runs on, to optimality.
    highs.setSimplexTerminator(nullptr);
    highs.clearSolver();
    highs.run();
    CHECK(highs.getModelStatus() == HighsModelStatus::kOptimal);
    CHECK(interrupted_iterations < highs.getInfo().simplex_iteration_count);
}

TEST_CASE("a stop before the root's restart ends the solve", "[highs][termination]") {
    // An LNS neighbourhood's shape: half of egout's integer columns fixed at
    // the optimum, and the optimum as cutoff, so the root restarts (37.5% of
    // its integers inactive).  The stop lands at the root's second display
    // row, after its LP and before the restart test: the log is timeless,
    // so that point is fixed by the solve's effort, not by the clock.
    // `performRestart` then re-presolves and returns early on the terminator
    // with the rebuild half done; without the patch's guard the root went
    // back to its start on that state, crashing or restarting without end.
    HighsLp model = read("egout.mps");
    std::vector<double> optimum;
    double optimal_objective = 0.0;
    std::jthread([&] {
        Highs plain;
        plain.setOptionValue("output_flag", false);
        plain.setOptionValue("threads", HighsInt{1});
        mip_concurrent::cpu_long_lived(plain).value();
        REQUIRE(plain.passModel(model) == HighsStatus::kOk);
        plain.run();
        optimum = plain.getSolution().col_value;
        optimal_objective = plain.getInfo().objective_function_value;
    }).join();
    REQUIRE(optimum.size() == static_cast<std::size_t>(model.num_col_));
    for (HighsInt j = 0; j < model.num_col_; j += 2) {
        if (model.integrality_[j] == HighsVarType::kInteger) {
            model.col_lower_[j] = model.col_upper_[j] = std::round(optimum[j]);
        }
    }

    HighsModelStatus status = HighsModelStatus::kNotset;
    bool restarted_after_stop = false;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("threads", HighsInt{1});
        mip_concurrent::cpu_long_lived(highs).value();
        highs.setOptionValue("log_to_console", false);
        highs.setOptionValue("objective_bound", optimal_objective);
        REQUIRE(highs.passModel(model) == HighsStatus::kOk);
        std::atomic<HighsModelStatus> terminator{HighsModelStatus::kNotset};
        highs.setMipTerminator(&terminator);
        int rows = 0;
        highs.setCallback([&](int callback_type, const std::string& message,
                              const HighsCallbackOutput* /*data_out*/,
                              HighsCallbackInput* /*data_in*/, void* /*user_data*/) {
            if (callback_type != kCallbackLogging) {
                return;
            }
            // A display row: the gap column's percent and the time column's
            // seconds.
            if (message.contains('%') && message.ends_with("s\n") && ++rows == 2) {
                terminator.store(HighsModelStatus::kHighsInterrupt, std::memory_order_release);
            }
            if (rows >= 2 && message.contains("restarting")) {
                restarted_after_stop = true;
            }
        });
        highs.startCallback(kCallbackLogging);
        highs.run();
        status = highs.getModelStatus();
    }).join();
    CHECK(restarted_after_stop);
    CHECK(status == HighsModelStatus::kHighsInterrupt);
}

namespace {

// A WorkerMip's solve to its end.  With `stop_at` set, the stop is stored, as the race's stop
// bridge does, from the log callback at the first line containing it, and `reductions` is the
// postsolve stack's length once the solve has ended.  With `stop_at` empty the solve runs to its
// end, and `reductions` is that length at the first line containing `measure_at`: a line setup logs
// once a presolve has ended.  Presolve is deterministic under a timeless log, so the two runs reach
// the trigger line in the same state.
struct PresolveRun {
    HighsModelStatus status = HighsModelStatus::kNotset;
    int64_t nodes = -1;
    std::size_t reductions = 0;
    bool stopped = false;  // the trigger line was logged and the stop stored
    std::string log;
};

PresolveRun run_mip(const HighsLp& model, const std::string& stop_at,
                    const std::string& measure_at) {
    PresolveRun run;
    std::atomic<HighsModelStatus> record{HighsModelStatus::kNotset};
    std::jthread([&] {
        const HighsMipSolver* solver = nullptr;  // set before it logs
        bool measured = false;
        WorkerMip mip(model, record, kHighsIInf, [&](const std::string& message) {
            run.log += message;
            if (!stop_at.empty() && !run.stopped && message.contains(stop_at)) {
                run.stopped = true;
                record.store(HighsModelStatus::kHighsInterrupt, std::memory_order_release);
            }
            if (stop_at.empty() && !measured && message.contains(measure_at)) {
                measured = true;
                run.reductions = solver->mipdata_->postSolveStack.numReductions();
            }
        });
        solver = &*mip.solver;
        mip.solver->run();
        run.status = solver->modelstatus_;
        run.nodes = solver->mipdata_->num_nodes;
        if (!stop_at.empty()) {
            run.reductions = solver->mipdata_->postSolveStack.numReductions();
        } else {
            REQUIRE(measured);
        }
    }).join();
    return run;
}

}  // namespace

TEST_CASE("a stop during the initial presolve ends the solve there", "[highs][termination]") {
    // The stop lands at presolve's first log line, before any reduction.
    // Presolve polls it with its clock and ends early, keeping what it has
    // reduced; the solve then ends interrupted before setup.  Unstopped,
    // the same presolve goes on to more reductions, so fewer is presolve
    // cut short, not a stop after it.
    const HighsLp model = read("egout.mps");
    const PresolveRun full = run_mip(model, "", "Solving MIP model with");
    REQUIRE(full.status == HighsModelStatus::kOptimal);
    const PresolveRun stopped = run_mip(model, "Presolving model", "");
    INFO(stopped.log);
    REQUIRE(stopped.stopped);
    CHECK(stopped.status == HighsModelStatus::kHighsInterrupt);
    CHECK(stopped.nodes == 0);
    CHECK(stopped.reductions < full.reductions);
    // Ended after presolve, as the time limit ends it, not in setup.
    CHECK(stopped.log.contains("Presolve: " +
                               utilModelStatusToString(HighsModelStatus::kHighsInterrupt)));
}

TEST_CASE("a stop at the root's restart cuts its presolve short", "[highs][termination]") {
    // rgn restarts its root, logging the restart just before it
    // re-presolves; that presolve logs nothing, so the stop lands at the
    // restart's line.  Unstopped, setup logs the restarted model once that
    // presolve has ended, having reduced it further.  Stopped, the restart
    // ends before those reductions are all made: without the poll the
    // presolve finished and the stop ended the solve in setup.
    const HighsLp model = read("rgn.mps");
    const PresolveRun at_restart = run_mip(model, "", "restarting");
    const PresolveRun full = run_mip(model, "", "Model after restart has");
    REQUIRE(full.status == HighsModelStatus::kOptimal);
    REQUIRE(full.reductions > at_restart.reductions);
    const PresolveRun stopped = run_mip(model, "restarting", "");
    INFO(stopped.log);
    REQUIRE(stopped.stopped);
    CHECK(stopped.status == HighsModelStatus::kHighsInterrupt);
    CHECK(stopped.nodes == 0);
    CHECK(stopped.reductions < full.reductions);
}

TEST_CASE("mod-k's GF(k) solve polls its stop per pivot and per basic solution",
          "[highs][termination]") {
    // Mod-k separation's elimination has no work bound, and its enumeration
    // reports one basic solution per nonbasic column; on a large model either
    // ran for tens of seconds past the race's stop.  The stop is a predicate
    // polled once per pivot and once per enumerated solution, so counting
    // its calls fixes where it lands.  The system is over GF(2): two rows,
    // four columns, the second row's right-hand side 1, solved as the
    // separator calls it.
    const std::vector<int64_t> values{1, 1, 1, 1, 1, 1};
    const std::vector<HighsInt> rows{0, 0, 1, 0, 1, 1};
    const std::vector<HighsInt> starts{0, 1, 3, 5, 6};
    // `stop` sees the solutions reported so far; without it nothing polls.
    auto solve = [&](const std::function<bool(int)>& stop) {
        HighsGFkSolve gfk;
        gfk.fromCSC<2>(values, rows, starts, 2);
        gfk.setRhs<2>(1, 1);
        int reports = 0;
        if (stop) {
            gfk.stopped = [&] { return stop(reports); };
        }
        gfk.solve<2>([&](std::vector<HighsGFkSolve::SolutionEntry>& /*solution*/,
                         HighsInt /*rhs_index*/) { ++reports; });
        return reports;
    };
    const int all = solve(nullptr);
    REQUIRE(all >= 2);
    // Unstopped, the enumeration polls once per solution it reports, the
    // elimination at least once more.
    int unstopped_polls = 0;
    CHECK(solve([&](int /*reports*/) { return ++unstopped_polls < 0; }) == all);
    CHECK(unstopped_polls > all);
    int polls = 0;
    CHECK(solve([&](int /*reports*/) { return ++polls > 0; }) == 0);  // at the first pivot
    CHECK(polls == 1);
    // Stopped once the first solution is out: the enumeration's next poll
    // ends it, so no second solution follows.
    CHECK(solve([](int reports) { return reports > 0; }) == 1);
}

TEST_CASE("clique separation ends its search on a stopped terminator", "[highs][termination]") {
    // Clique separation's Bron-Kerbosch search is bounded only by
    // neighbourhood queries in proportion to the model, and on a large
    // clique-rich model it ran for tens of seconds past the race's stop.  It
    // now polls the MIP solver's terminator once per recursive call and per vertex tried.  After
    // a solve of p0548 its clique table and solver data are still live: at
    // the point with every integral column at 0.9 every clique of two or
    // more positive literals is violated, so an unstopped search finds cuts,
    // and one whose terminator is stopped returns at its first call with
    // none.
    const HighsLp model = read("p0548.mps");
    std::atomic<HighsModelStatus> record{HighsModelStatus::kNotset};
    int unstopped_cuts = -1;
    int stopped_cuts = -1;
    HighsModelStatus termination = HighsModelStatus::kNotset;
    std::jthread([&] {
        WorkerMip mip(model, record, kHighsIInf, [](const std::string& /*message*/) {});
        // Without presolve, which since HiGHS v1.16 reduces p0548 to two
        // continuous columns, leaving the search no vertex; the solver reads
        // the options it was built with through a pointer.
        mip.highs.setOptionValue("presolve", "off");
        HighsMipSolver& solver = *mip.solver;
        solver.run();
        REQUIRE(solver.modelstatus_ == HighsModelStatus::kOptimal);
        REQUIRE(solver.mipdata_->cliquetable.numCliques() > 0);
        REQUIRE_FALSE(solver.mipdata_->integral_cols.empty());
        record.store(HighsModelStatus::kNotset, std::memory_order_release);  // the solve's end
        solver.termination_status_ = HighsModelStatus::kNotset;
        // The search's budget counts queries since the table was built; the
        // solve's own must not use it up before either call polls.
        solver.mipdata_->cliquetable.getNumNeighbourhoodQueries() = 0;
        const std::vector<double> point(static_cast<std::size_t>(solver.numCol()), 0.9);
        auto separate = [&] {
            HighsCutPool pool(solver.numCol(), 10, 100000, 0);
            HighsRandom random(0);
            int64_t queries = 0;
            solver.mipdata_->cliquetable.separateCliques(solver, point, pool,
                                                         solver.mipdata_->feastol, random, queries);
            return static_cast<int>(pool.getNumCuts());
        };
        unstopped_cuts = separate();
        record.store(HighsModelStatus::kHighsInterrupt, std::memory_order_release);
        stopped_cuts = separate();
        termination = solver.termination_status_;
    }).join();
    CHECK(unstopped_cuts > 0);
    CHECK(stopped_cuts == 0);
    CHECK(termination == HighsModelStatus::kHighsInterrupt);
}

TEST_CASE("the stop and the time limit end the analytic centre", "[highs][termination]") {
    // The centre is an LP solved by a Highs instance of its own, which had
    // neither the MIP's stop nor its time limit: with one thread it ran to
    // its end inside the root's wait for it, minutes on a large LP.  The stop
    // is stored, or the time limit set to zero, at the line the root logs
    // between its limit check and that wait (one of the profiling's), so the
    // centre's solve is the first to see it.  Its model status, which a
    // discarded centre leaves in the solver data, says what ended it; one
    // that ran to its end leaves kNotset, and a kept one its solution.
    enum class End { kNone, kStop, kTimeLimit };
    const HighsLp model = read("p0548.mps");
    struct Centre {
        bool reached = false;
        std::size_t size = 0;
        HighsModelStatus ended = HighsModelStatus::kNotset;
        HighsModelStatus solve = HighsModelStatus::kNotset;
    };
    const auto run = [&](End end) {
        Centre centre;
        std::atomic<HighsModelStatus> record{HighsModelStatus::kNotset};
        std::jthread([&] {
            // Declared before the solver, so it outlives the log callback.
            std::function<void()> act = [] {};
            WorkerMip mip(model, record, 1, [&](const std::string& message) {
                if (message.contains("starting  analytic centre synch")) {
                    centre.reached = true;
                    act();
                }
            });
            if (end == End::kStop) {
                act = [&] {
                    record.store(HighsModelStatus::kHighsInterrupt, std::memory_order_release);
                };
            } else if (end == End::kTimeLimit) {
                act = [&] { mip.highs.setOptionValue("time_limit", 0.0); };
            }
            mip.highs.setOptionValue("presolve", "off");
            mip.profiling.mip_ = true;
            mip.solver->run();
            centre.size = mip.solver->mipdata_->analyticCenter.size();
            centre.ended = mip.solver->mipdata_->analyticCenterStatus;
            centre.solve = mip.solver->modelstatus_;
        }).join();
        return centre;
    };
    const Centre kept = run(End::kNone);
    REQUIRE(kept.reached);
    CHECK(std::cmp_equal(kept.size, model.num_col_));
    CHECK(kept.solve != HighsModelStatus::kHighsInterrupt);
    const Centre stopped = run(End::kStop);
    REQUIRE(stopped.reached);
    CHECK(stopped.size == 0);
    CHECK(stopped.ended == HighsModelStatus::kInterrupt);
    CHECK(stopped.solve == HighsModelStatus::kHighsInterrupt);
    const Centre limited = run(End::kTimeLimit);
    REQUIRE(limited.reached);
    CHECK(limited.size == 0);
    CHECK(limited.ended == HighsModelStatus::kTimeLimit);
    CHECK(limited.solve == HighsModelStatus::kTimeLimit);
}

namespace {

// IPX on 80bau3b with its degenerate drops counted between interrupt checks,
// and stopped once, if `stop_after_drop`, at the first check after one.
struct IpxDrops {
    ipx::Int primal = 0;
    ipx::Int dual = 0;
    ipx::Int most_primal = 0;  // between two checks
    ipx::Int most_dual = 0;
    ipx::Int after_stop = 0;  // dropped after the stop
    ipx::Int status = 0;
};

IpxDrops run_ipx(bool stop_after_drop) {
    IpxDrops drops;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("threads", HighsInt{1});
        REQUIRE(highs.readModel(kInstancesDir + "/80bau3b.mps") == HighsStatus::kOk);
        const HighsLp& model = highs.getLp();
        REQUIRE(highs.initializeMultiThreading() == HighsStatus::kOk);
        HighsCallback callback{&highs};
        ipx::LpSolver solver;
        bool stopped = false;
        const auto count = [&] {
            const ipx::Info info = solver.GetInfo();
            const ipx::Int primal = info.primal_dropped - drops.primal;
            const ipx::Int dual = info.dual_dropped - drops.dual;
            drops.most_primal = std::max(drops.most_primal, primal);
            drops.most_dual = std::max(drops.most_dual, dual);
            drops.primal = info.primal_dropped;
            drops.dual = info.dual_dropped;
            return primal + dual;
        };
        const std::function<bool()> poll = [&] {
            const ipx::Int dropped = count();
            if (stopped) {
                drops.after_stop += dropped;
            }
            stopped = stopped || (stop_after_drop && dropped > 0);
            return stopped;
        };
        callback.stop_poll = &poll;
        ipx::Parameters parameters;
        parameters.display = 0;
        parameters.time_limit = kHighsInf;
        parameters.run_crossover = 0;
        parameters.start_crossover_tol = -1.0;
        solver.SetParameters(parameters);
        solver.SetCallback(&callback);
        ipx::Int num_col = 0;
        ipx::Int num_row = 0;
        double offset = 0.0;
        std::vector<ipx::Int> start;
        std::vector<ipx::Int> index;
        std::vector<double> cost;
        std::vector<double> lower;
        std::vector<double> upper;
        std::vector<double> value;
        std::vector<double> rhs;
        std::vector<char> type;
        fillInIpxData(model, num_col, num_row, offset, cost, lower, upper, start, index, value, rhs,
                      type);
        REQUIRE(solver.LoadModel(num_col, offset, cost.data(), lower.data(), upper.data(), num_row,
                                 start.data(), index.data(), value.data(), rhs.data(),
                                 type.data()) == 0);
        solver.Solve();
        const ipx::Int dropped = count();
        if (stopped) {
            drops.after_stop += dropped;
        }
        drops.status = solver.GetInfo().status_ipm;
    }).join();
    return drops;
}

}  // namespace

TEST_CASE("IPX's drop loops check for an interrupt at every variable", "[highs][termination]") {
    // Each factorization of IPX's basis KKT solver first drops the degenerate
    // variables, one basis solve per candidate.  On a large LP that ran for
    // 80 s without an interrupt check; now at most one variable is dropped
    // between two, and the loop ends on the first that asks for a stop.
    const IpxDrops run = run_ipx(false);
    CHECK(run.primal > 1);
    CHECK(run.dual > 1);
    CHECK(run.most_primal <= 1);
    CHECK(run.most_dual <= 1);
    CHECK(run.status == IPX_STATUS_optimal);
    const IpxDrops stopped = run_ipx(true);
    CHECK(stopped.primal + stopped.dual == 1);
    CHECK(stopped.after_stop == 0);
    CHECK(stopped.status == IPX_STATUS_user_interrupt);
}

TEST_CASE("clique merging ends on a stopped terminator", "[highs][termination]") {
    // Presolve's clique merging after probing ran for seconds past the stop
    // on a clique-rich model; both its loops now poll the MIP solver's
    // terminator.  Cliques {0,1}, {1,2}, {0,2} of three rows (the first
    // loop): an unstopped merge extends a row's clique by the third column, a
    // stopped one none.  The same cliques without a row (the second loop): an
    // unstopped merge leaves one clique, a stopped one all three.  The solver
    // only lends its domain: its record is already terminated, so it stops at
    // its first limit check with nothing fixed.
    const HighsLp model = read("p0548.mps");
    std::atomic<HighsModelStatus> record{HighsModelStatus::kHighsInterrupt};
    struct Merged {
        std::size_t extensions = 0;
        HighsInt cliques = 0;
    };
    std::vector<Merged> merged;
    std::jthread([&] {
        WorkerMip mip(model, record, kHighsIInf, [](const std::string& /*message*/) {});
        mip.highs.setOptionValue("presolve", "off");
        HighsMipSolver& solver = *mip.solver;
        solver.run();
        HighsDomain& domain = solver.mipdata_->getDomain();
        for (const bool stop : {false, true}) {
            for (const bool rows : {true, false}) {
                HighsCliqueTable table(solver.numCol());
                for (HighsInt row = 0; row < 3; ++row) {
                    std::array<HighsCliqueTable::CliqueVar, 2> clique{
                        HighsCliqueTable::CliqueVar(row == 2 ? 0 : row, 1),
                        HighsCliqueTable::CliqueVar(row == 2 ? 2 : row + 1, 1)};
                    table.addClique(solver, clique.data(), 2, false, rows ? row : -1);
                }
                record.store(stop ? HighsModelStatus::kHighsInterrupt : HighsModelStatus::kNotset,
                             std::memory_order_release);
                table.runCliqueMerging(domain);
                merged.push_back({table.getCliqueExtensions().size(), table.numCliques()});
            }
        }
    }).join();
    REQUIRE(merged.size() == 4);
    CHECK(merged[0].extensions > 0);  // unstopped, rows' cliques
    CHECK(merged[1].cliques == 1);    // unstopped, others
    CHECK(merged[2].extensions == 0);
    CHECK(merged[3].cliques == 3);
}

TEST_CASE("the root's rounding heuristics try no solution once stopped", "[highs][termination]") {
    // The root runs randomized rounding (a fixing and a propagation per
    // integral column) and shifting (up to one pass per integral column, each
    // a scan of a row against the fractional columns and a recomputation of
    // every row's activity) on its first LP's point even when the stop ended
    // that LP, and neither polled the stop: on a large dense model a seat
    // returned minutes after the race's stop.  Both now poll the MIP solver's
    // terminator, per column fixed and per pass.  A solve of market-split
    // stopped by its node limit after the root leaves its solver data live and
    // its domain feasible; with its cutoff lifted, an unstopped call of each
    // from the LP relaxation's point tries a solution (the slacks make every
    // rounding feasible), reported to the MIP solution callback, and a stopped
    // one tries none and records the stop.
    const HighsLp model = market_split(5, 40);
    std::atomic<HighsModelStatus> record{HighsModelStatus::kNotset};
    struct Call {
        int solutions = 0;
        HighsModelStatus termination = HighsModelStatus::kNotset;
    };
    std::vector<Call> calls;
    std::jthread([&] {
        WorkerMip mip(model, record, 1, [](const std::string& /*message*/) {});
        mip.highs.setOptionValue("presolve", "off");
        HighsMipSolver& solver = *mip.solver;
        solver.run();
        REQUIRE(solver.modelstatus_ == HighsModelStatus::kSolutionLimit);
        REQUIRE_FALSE(solver.mipdata_->workers.empty());
        HighsMipWorker& worker = solver.mipdata_->workers[0];
        REQUIRE_FALSE(worker.getGlobalDomain().infeasible());
        // Shifting takes the fractional columns from the LP relaxation, so
        // the point is its solution, as in a root separation round.
        HighsLpRelaxation& lp = worker.getLpRelaxation();
        REQUIRE_FALSE(lp.getFractionalIntegers().empty());
        const std::vector<double> point = lp.getLpSolver().getSolution().col_value;
        REQUIRE(point.size() == static_cast<std::size_t>(solver.numCol()));
        int solutions = 0;
        mip.callback.user_callback = [&solutions](int type, const std::string& /*message*/,
                                                  const HighsCallbackOutput* /*out*/,
                                                  HighsCallbackInput* /*in*/, void* /*data*/) {
            if (type == kCallbackMipSolution) {
                ++solutions;
            }
        };
        mip.callback.active[kCallbackMipSolution] = true;
        for (const bool stop : {false, true}) {
            for (const bool shifting : {false, true}) {
                // The cutoff would prune every rounded point, the solve's or
                // the last call's.
                solver.mipdata_->upper_bound = kHighsInf;
                solver.mipdata_->upper_limit = kHighsInf;
                solver.mipdata_->optimality_limit = kHighsInf;
                solutions = 0;
                solver.termination_status_ = HighsModelStatus::kNotset;
                record.store(stop ? HighsModelStatus::kHighsInterrupt : HighsModelStatus::kNotset,
                             std::memory_order_release);
                if (shifting) {
                    solver.mipdata_->heuristics.shifting(worker, point);
                } else {
                    solver.mipdata_->heuristics.randomizedRounding(worker, point);
                }
                calls.push_back({solutions, solver.termination_status_});
            }
        }
    }).join();
    REQUIRE(calls.size() == 4);
    for (std::size_t i = 0; i < 2; ++i) {
        CAPTURE(i);  // 0 randomized rounding, 1 shifting
        CHECK(calls[i].solutions > 0);
        CHECK(calls[i].termination == HighsModelStatus::kNotset);
        CHECK(calls[2 + i].solutions == 0);
        CHECK(calls[2 + i].termination == HighsModelStatus::kHighsInterrupt);
    }
}

namespace {

// A small general-integer model (14 columns in [0, 5], 3 rows, minimised):
// its tree search, below, ends with a search worker's domain empty.
HighsLp knapsack_rows() {
    const std::vector<std::vector<double>> a = {{9, 0, 48, 60, 9, 52, 0, 48, 33, 0, 8, 19, 39, 6},
                                                {52, 43, 0, 0, 47, 11, 0, 0, 36, 57, 0, 0, 0, 25},
                                                {40, 28, 0, 60, 0, 59, 51, 0, 34, 4, 1, 9, 0, 54}};
    HighsLp lp;
    lp.num_col_ = 14;
    lp.num_row_ = 3;
    lp.sense_ = ObjSense::kMinimize;
    lp.col_cost_ = {-36, -41, -28, -46, -27, -51, -21, -30, -35, -49, -8, -13, -40, -55};
    lp.col_lower_.assign(14, 0.0);
    lp.col_upper_.assign(14, 5.0);
    lp.integrality_.assign(14, HighsVarType::kInteger);
    lp.row_lower_.assign(3, -kHighsInf);
    lp.row_upper_ = {827, 677, 850};
    lp.a_matrix_.format_ = MatrixFormat::kRowwise;
    lp.a_matrix_.start_ = {0};
    for (const std::vector<double>& row : a) {
        for (HighsInt col = 0; col < 14; ++col) {
            if (row[col] != 0.0) {
                lp.a_matrix_.index_.push_back(col);
                lp.a_matrix_.value_.push_back(row[col]);
            }
        }
        lp.a_matrix_.start_.push_back(static_cast<HighsInt>(lp.a_matrix_.index_.size()));
    }
    lp.a_matrix_.num_col_ = 14;
    lp.a_matrix_.num_row_ = 3;
    return lp;
}

// A feasible point of it, better than the incumbent the search has when it is
// injected and worse than the optimum, -1460.
const std::vector<double> kInjected = {1, 5, 5, 1, 0, 0, 5, 5, 0, 5, 5, 0, 5, 5};
constexpr double kInjectedObjective = -1442.0;
constexpr double kKnapsackOptimum = -1460.0;

}  // namespace

TEST_CASE("the search workers' solutions are added before an infeasible one raises the bound",
          "[highs][termination]") {
    // Two search workers, run one after another (simulated concurrency), so
    // the search is the same on every run.  At the first query between
    // rounds with both workers, a feasible point is put in the first
    // worker's buffer, as its search would have put one (so the case shows
    // the loop's order, not that an unaided search buffers two solutions).
    // The worker then finds the optimum itself and ends with an empty
    // domain: the premise, checked below.  Unfixed, the loop raised the
    // bound to the upper bound before it added either solution, and the
    // first one's callback reported a dual bound equal to its own objective,
    // a gap of 0 above the optimum.  Every kind of callback the race reads a
    // dual bound from is checked.
    struct Report {
        int type = 0;
        double objective = 0.0;
        double dual_bound = 0.0;
    };
    std::vector<Report> reports;
    HighsModelStatus status = HighsModelStatus::kNotset;
    double objective = 0.0;
    std::size_t buffered = 0;     // in the worker, the injected point included
    std::size_t injected_at = 0;  // the reports before the injection
    int queries_after = 0;        // before-dive queries after the injection
    bool worker_infeasible = false;
    bool worker_terminated = false;
    std::jthread([&] {
        Highs highs;
        // The logging callback comes only with output on, one per display
        // line whatever the clock says.
        highs.setOptionValue("output_flag", true);
        highs.setOptionValue("log_to_console", false);
        highs.setOptionValue("mip_min_logging_interval", 0.0);
        highs.setOptionValue("threads", HighsInt{2});
        mip_concurrent::cpu_long_lived(highs).value();
        highs.setOptionValue("parallel", "choose");
        highs.setOptionValue("presolve", "off");
        highs.setOptionValue("random_seed", HighsInt{2220});
        highs.setOptionValue("mip_rel_gap", 0.0);
        highs.setOptionValue("mip_abs_gap", 1e-6);
        highs.setOptionValue("mip_allow_restart", false);
        highs.setOptionValue("mip_allow_cut_separation_at_nodes", false);
        highs.setOptionValue("mip_search_simulate_concurrency", true);
        highs.setOptionValue("mip_heuristic_effort", 0.0);
        for (const char* option :
             {"mip_heuristic_run_rins", "mip_heuristic_run_rens",
              "mip_heuristic_run_root_reduced_cost", "mip_heuristic_run_feasibility_jump"}) {
            highs.setOptionValue(option, false);
        }
        for (const char* option : {"mip_heuristic_fpr_lp_effort", "mip_heuristic_recombine_effort",
                                   "mip_heuristic_ruin_effort", "mip_heuristic_scylla_effort",
                                   "mip_heuristic_local_mip_effort", "mip_heuristic_fpr_effort",
                                   "mip_heuristic_fj_effort"}) {
            highs.setOptionValue(option, 0.0);
        }
        REQUIRE(highs.passModel(knapsack_rows()) == HighsStatus::kOk);
        REQUIRE(highs.initializeMultiThreading() == HighsStatus::kOk);
        const HighsLp& model = highs.getLp();  // column-wise, as the solver takes it
        CHECK(is_feasible(model, kInjected));
        CHECK(model.objectiveValue(kInjected) == kInjectedObjective);
        HighsProfiling profiling;
        highs.initializeProfiling(&profiling);
        HighsCallback callback{&highs};
        HighsSolution none;
        none.value_valid = false;
        HighsMipSolver solver(callback, highs.getOptions(), model, none);
        solver.setProfiling(&profiling);
        callback.user_callback = [&](int type, const std::string& /*message*/,
                                     const HighsCallbackOutput* out, HighsCallbackInput* /*in*/,
                                     void* /*data*/) {
            reports.push_back({type, out->objective_function_value, out->mip_dual_bound});
            if (type != kCallbackMipUserSolution ||
                out->external_solution_query_origin != kExternalMipSolutionQueryOriginBeforeDive) {
                return;
            }
            if (buffered > 0) {
                ++queries_after;
            } else if (solver.mipdata_->workers.size() == 2) {
                HighsMipWorker& worker = solver.mipdata_->workers[0];
                worker.addIncumbent(kInjected, kInjectedObjective, kSolutionSourceEvaluateNode);
                buffered = worker.solutions_.size();
                injected_at = reports.size();
            }
        };
        for (const int type : {kCallbackMipUserSolution, kCallbackMipImprovingSolution,
                               kCallbackMipLogging, kCallbackMipInterrupt}) {
            callback.active[type] = true;
        }
        solver.run();
        status = solver.modelstatus_;
        objective = solver.solution_objective_;
        if (!solver.mipdata_->workers.empty()) {
            HighsMipWorker& worker = solver.mipdata_->workers[0];
            worker_infeasible = worker.getGlobalDomain().infeasible();
            worker_terminated = worker.early_termination;
        }
    }).join();

    REQUIRE(status == HighsModelStatus::kOptimal);
    CHECK(objective == Catch::Approx(kKnapsackOptimum));
    for (const Report& report : reports) {
        CAPTURE(report.type, report.objective, report.dual_bound);
        CHECK(report.dual_bound <= kKnapsackOptimum + 1e-6);
    }
    for (const int type : {kCallbackMipUserSolution, kCallbackMipImprovingSolution,
                           kCallbackMipLogging, kCallbackMipInterrupt}) {
        CAPTURE(type);
        CHECK(std::ranges::any_of(reports,
                                  [&](const Report& report) { return report.type == type; }));
    }
    // The premise: the round after the injection was the last, the worker's
    // domain was empty after it, and both solutions were added after it.
    const auto added = [&](double value) {
        return std::any_of(reports.begin() + static_cast<std::ptrdiff_t>(injected_at),
                           reports.end(), [&](const Report& report) {
                               return report.type == kCallbackMipImprovingSolution &&
                                      std::abs(report.objective - value) < 1e-6;
                           });
    };
    const bool ended_infeasible = buffered == 1 && queries_after == 0 && worker_infeasible &&
                                  worker_terminated && added(kInjectedObjective) &&
                                  added(kKnapsackOptimum);
#ifdef __APPLE__
    // Linux is the reference platform, where the premise always holds.
    if (!ended_infeasible) {
        SKIP("HiGHS's search did not end on an infeasible worker (macOS)");
    }
#endif
    CAPTURE(buffered, queries_after, worker_infeasible, worker_terminated);
    REQUIRE(ended_infeasible);
}
