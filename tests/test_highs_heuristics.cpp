// The heuristic workers against a real pool: what they publish is checked
// and feasible, the race's stop ends them and nothing is published after
// it, FJ hands over to LocalMIP once the pool has a solution, results are
// in the model's own sense, and the race's FJ takes equality rows as HiGHS's
// option default has it.  Stops are requested from the worker's own
// `on_new_best` hook or before it starts, never after a sleep, so no case
// depends on the clock.

#include "exchange_pool.h"
#include "feasibility.h"
#include "fj_worker.h"
#include "heuristic_context.h"
#include "Highs.h"
#include "highs_heuristic_worker.h"
#include "highs_lns_worker.h"
#include "highs_local_search.h"
#include "highs_original_model.h"
#include "highs_run.h"
#include "highs_worker.h"
#include "instances.h"
#include "least_violated.h"
#include "race.h"
#include "race_board.h"
#include "rng.h"
#include "small_models.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using mip_concurrent::ExchangePool;
using mip_concurrent::HeuristicModel;
using mip_concurrent::OriginalModel;
using mip_concurrent::RaceBoard;
using mip_concurrent::WorkerConfig;
using mip_concurrent::WorkerKind;
using mip_concurrent::WorkerResult;
using mip_concurrent::WorkerStatus;

namespace {

const std::string kInstancesDir = kInstancesPath;
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kSmallMatrixValue = 1e-9;
constexpr int kPoolCapacity = 10;

HighsLp read(const std::string& path) {
    Highs highs;
    highs.setOptionValue("output_flag", false);
    REQUIRE(highs.readModel(path) == HighsStatus::kOk);
    return highs.getLp();
}

// A model, the pool over it and the heuristics' view of it, as a race
// builds them.
struct Race {
    explicit Race(HighsLp lp_in)
        : lp(std::move(lp_in)),
          original(*mip_concurrent::to_original_model(lp, kFeasTol)),
          pool(original, kPoolCapacity),
          heuristics(lp, kFeasTol, kSmallMatrixValue) {}

    HighsLp lp;
    OriginalModel original;
    ExchangePool pool;
    HeuristicModel heuristics;
};

WorkerConfig heuristic(WorkerKind kind) {
    WorkerConfig config;
    config.kind = kind;
    return config;
}

// The worker on a thread of its own, as the race runs it, with its stop
// requested from its own first new-best publish, on its own thread.  Returns
// the result and the pool's version at the moment of the stop.
struct StoppedRun {
    WorkerResult result;
    std::uint64_t version_at_stop = 0;
};

StoppedRun run_until_first_new_best(Race& race, const WorkerConfig& config) {
    StoppedRun run;
    std::stop_source stop;
    std::jthread([&] {
        run.result = mip_concurrent::run_heuristic_worker(
            race.heuristics, config, stop.get_token(), race.pool, /*worker=*/0, [&] {
                if (!stop.stop_requested()) {
                    run.version_at_stop = race.pool.version();
                    stop.request_stop();
                }
            });
    }).join();
    return run;
}

}  // namespace

// The stop is requested on the worker's own thread from its first new-best
// publish, and the run returns: LocalMIP on egout does not end on its own,
// so this shows the stop ending it (a hang would fail on the ctest
// timeout).  How soon a stop ends LocalMIP, at most one of its own polls
// after the flag is set, is mip-heuristics' `run_until_stopped` contract,
// tested there with its poll counters; they are compiled out here
// (MIP_HEURISTICS_INSTRUMENT is off, to leave the solver binary as
// benchmarked), and the effort the runner returns stays inside the worker.
TEST_CASE("a LocalMIP worker publishes a checked solution and stops", "[heuristics][race]") {
    Race race(read(kInstancesDir + "/egout.mps"));
    const StoppedRun run = run_until_first_new_best(race, heuristic(WorkerKind::kLocalMip));
    INFO(run.result.detail);
    CHECK(run.result.status == WorkerStatus::kStopped);
    CHECK(run.result.kind == WorkerKind::kLocalMip);
    CHECK(run.result.detail == "local-mip");
    CHECK(run.version_at_stop >= 1);
    CHECK(is_feasible(race.lp, run.result.solution));
    // Its own best is the pool's: it is the only publisher.
    CHECK(run.result.primal_bound == Catch::Approx(race.pool.best_objective()));
    CHECK(run.result.dual_bound == -kInf);
    CHECK(run.result.run_time_s > 0.0);
    // Its publish was timed, and a heuristic's exchange is its publishes and
    // pool reads alone.
    const mip_concurrent::ExchangeCounts& exchange = run.result.exchange;
    CHECK(exchange.publish_s > 0.0);
    CHECK(exchange.total_s() == exchange.publish_s + exchange.pool_read_s);
}

TEST_CASE("an FJ worker publishes nothing after the stop", "[heuristics][race]") {
    Race race(read(kInstancesDir + "/egout.mps"));
    const StoppedRun run = run_until_first_new_best(race, heuristic(WorkerKind::kFj));
    INFO(run.result.detail);
    CHECK(run.result.status == WorkerStatus::kStopped);
    // Nothing is published after the publish that requested the stop, and
    // LocalMIP never starts.  FJ's own hand-over to LocalMIP, once the pool
    // holds a solution, would end its FJ phase here too; the pre-start case
    // below is the one that shows the stop alone ending FJ.
    CHECK(run.version_at_stop == 1);
    CHECK(race.pool.version() == run.version_at_stop);
    CHECK(run.result.kind == WorkerKind::kFj);
    CHECK(run.result.detail == "fj");
    CHECK(is_feasible(race.lp, run.result.solution));
}

TEST_CASE("an FJ worker hands over to LocalMIP once the pool has a solution",
          "[heuristics][race]") {
    Race race(read(kInstancesDir + "/egout.mps"));
    // A feasible but poor solution from another worker: HiGHS's first
    // incumbent with presolve and its own heuristics off.
    std::vector<double> first;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        mip_concurrent::cpu_long_lived(highs).value();
        highs.setOptionValue("threads", 1);
        highs.setOptionValue("mip_max_improving_sols", 1);
        highs.setOptionValue("presolve", "off");
        highs.setOptionValue("mip_heuristic_effort", 0.0);
        highs.setOptionValue("mip_heuristic_fj_effort", 0.0);
        highs.setOptionValue("mip_heuristic_fpr_effort", 0.0);
        highs.setOptionValue("mip_heuristic_local_mip_effort", 0.0);
        REQUIRE(highs.passModel(race.lp) == HighsStatus::kOk);
        highs.run();
        first = highs.getSolution().col_value;
    }).join();
    REQUIRE(race.pool.publish(/*worker=*/1, first) != mip_concurrent::PublishResult::kInvalid);
    const double first_objective = race.pool.best_objective();

    const StoppedRun run = run_until_first_new_best(race, heuristic(WorkerKind::kFj));
    INFO(run.result.detail);
    CHECK(run.result.status == WorkerStatus::kStopped);
    CHECK(run.result.detail == "fj, then local-mip");
    // The stop came from a publish that beat the other worker's solution.
    CHECK(race.pool.best_objective() < first_objective);
}

TEST_CASE("an FJ worker that does not read the pool hands over on its own solution",
          "[heuristics][race]") {
    // mip-concurrent #68's ablation: the FJ phase ends on FJ's own first
    // solution, not on the pool's, and LocalMIP restarts from the worker's
    // own best.  The stop comes from the worker's third new best, which only
    // LocalMIP can publish: FJ publishes at most two.  An FJ attempt ends at
    // the first callback past its cap, each FJ find is a callback, and an FJ
    // effort of about ten units on egout's nonzeros (`nnz << 10` times the
    // effort) gives a cap of one unit, so an attempt finds at most once; the
    // hand-over is polled every other attempt, so at most one more attempt
    // runs after FJ's first find.  At the default cap FJ can find any number
    // of times before the hand-over.  Two outcomes assumed, either of which a
    // pin could break, showing as a hang at ctest's timeout: FJ finds within
    // one callback period of a fresh start (the tiny effort clamps its
    // patience too, so a worker that has not found by its first callback is
    // rebuilt), and LocalMIP improves twice on egout from FJ's point, far
    // above egout's optimum.
    Race race(read(kInstancesDir + "/egout.mps"));
    WorkerConfig config = heuristic(WorkerKind::kFj);
    config.reads_pool = false;
    mip_concurrent::HeuristicSettings settings;
    const auto nnz = static_cast<double>(race.heuristics.view().model->a_matrix_.numNz());
    settings.fj_effort = 10.0 / (nnz * 1024.0);
    std::stop_source stop;
    int new_bests = 0;
    WorkerResult result;
    std::jthread([&] {
        result = mip_concurrent::run_heuristic_worker(
            race.heuristics, config, stop.get_token(), race.pool, /*worker=*/0,
            [&] {
                if (++new_bests == 3) {
                    stop.request_stop();
                }
            },
            settings);
    }).join();
    INFO(result.detail);
    CHECK(result.status == WorkerStatus::kStopped);
    CHECK(result.detail == "fj, then local-mip");
    CHECK(result.exchange.pool_read_s == 0.0);
    CHECK(is_feasible(race.lp, result.solution));
}

TEST_CASE("a stop requested before the start ends a heuristic worker at once",
          "[heuristics][race]") {
    Race race(read(kInstancesDir + "/egout.mps"));
    for (const WorkerKind kind : {WorkerKind::kLocalMip, WorkerKind::kFj}) {
        std::stop_source stop;
        stop.request_stop();
        WorkerResult result;
        std::jthread([&] {
            result = mip_concurrent::run_heuristic_worker(race.heuristics, heuristic(kind),
                                                          stop.get_token(), race.pool, 0);
        }).join();
        INFO(result.detail);
        CHECK(result.status == WorkerStatus::kStopped);
        CHECK(result.kind == kind);
        // Neither FJ nor, after it, LocalMIP gets to run an attempt: nothing
        // is published.  Without the stop, FJ would run until the pool held
        // a solution, its own.
        CHECK(result.detail == (kind == WorkerKind::kFj ? "fj" : "local-mip"));
        CHECK(race.pool.version() == 0);
    }
}

TEST_CASE("a heuristic worker reports a maximization in its own sense", "[heuristics][race]") {
    // max x + y  s.t.  x + y <= 1.5,  x, y binary: optimum 1.
    Race race(two_integer_mip(ObjSense::kMaximize, -kInf, 1.5, 1.0));
    const StoppedRun run = run_until_first_new_best(race, heuristic(WorkerKind::kLocalMip));
    INFO(run.result.detail);
    REQUIRE_FALSE(run.result.solution.empty());
    CHECK(run.result.primal_bound == Catch::Approx(race.pool.best_objective()));
    CHECK(run.result.primal_bound >= 0.0);
    CHECK(run.result.dual_bound == kInf);
}

namespace {

// The constraint sides FJ was last handed, through `FjWorker`'s test
// observer: side 2r is row r's lower side, or the whole of an equality row
// taken whole, and 2r + 1 its upper side.  The observer runs on the worker's
// thread, which each case starts and joins inside the observer's lifetime.
class FjSides {
public:
    FjSides() {
        FjWorker::set_weights_observer_for_test([this](const FjAppliedWeightsForTest& applied) {
            const std::scoped_lock lock(mutex_);
            sides_.assign(applied.constraint_side.begin(), applied.constraint_side.end());
        });
    }
    FjSides(const FjSides&) = delete;
    FjSides& operator=(const FjSides&) = delete;
    ~FjSides() { FjWorker::set_weights_observer_for_test({}); }

    [[nodiscard]] std::vector<std::int32_t> sides() {
        const std::scoped_lock lock(mutex_);
        return sides_;
    }

private:
    std::mutex mutex_;
    std::vector<std::int32_t> sides_;
};

}  // namespace

// The race's own FJ hands FJ each equality row as HiGHS's
// `mip_heuristic_fj_native_equal` has it, not as the core's own default
// (the split): the FJ worker, which takes no seat options, at the option's
// default, so a pin that moves the default moves the worker; a seat's local
// search at the seat's own option, as its presolve and long-lived FJ.
TEST_CASE("the race's FJ takes equality rows as HiGHS's FJ option has them", "[heuristics][race]") {
    // min x + y  s.t.  x + y = 3,  x, y integer in [0, 5]: one equality row.
    const HighsLp lp = two_integer_mip(ObjSense::kMinimize, 3.0, 3.0, 5.0);
    const bool whole = HighsOptions{}.mip_heuristic_fj_native_equal;
    const auto sides = [](bool native) {
        return native ? std::vector<std::int32_t>{0} : std::vector<std::int32_t>{0, 1};
    };
    FjSides observed;
    SECTION("the FJ worker") {
        Race race(lp);
        const StoppedRun run = run_until_first_new_best(race, heuristic(WorkerKind::kFj));
        REQUIRE(run.result.detail == "fj");
        CHECK(observed.sides() == sides(whole));
    }
    // A seat's own option, as `run_highs_worker` hands it over, either way.
    for (const bool native : {whole, !whole}) {
        DYNAMIC_SECTION("the seats' local search, its option " << native) {
            const std::function<bool(const std::vector<double>&, bool)> keep =
                [](const std::vector<double>& /*x*/, bool /*local_mip*/) { return true; };
            const std::function<bool()> never = [] { return false; };
            std::jthread([&] {
                mip_concurrent::SeatLocalSearch search(0, kFeasTol, kSmallMatrixValue,
                                                       mip_concurrent::TreeLocalSearch::kFj,
                                                       /*violations=*/true, native);
                search.run(lp, lp.col_lower_, lp.col_upper_, {}, /*depth=*/1, never, keep);
            }).join();
            CHECK(observed.sides() == sides(native));
        }
    }
}

// Until held-out tuning gives the race defaults of its own, its budgets and
// restarts are mip-heuristics' presolve defaults at the pin: a pin bump that
// changes them changes the race, and must change these defaults (and the
// usage) on purpose.
TEST_CASE("the heuristic workers' default budgets are mip-heuristics' at the pin", "[heuristics]") {
    const mip_concurrent::HeuristicSettings race;
    const HighsOptions engine;
    CHECK(race.fj_effort == engine.mip_heuristic_fj_effort);
    CHECK(race.fj_patience == engine.mip_heuristic_fj_patience);
    CHECK(race.local_mip_effort == engine.mip_heuristic_local_mip_effort);
    CHECK(race.local_mip_patience == engine.mip_heuristic_local_mip_patience);
    // Read as mip-heuristics' dispatch reads the option; the adapter maps
    // `HeuristicRestart` onto `RestartPoint` by name.
    CHECK(static_cast<RestartPoint>(engine.mip_heuristic_local_mip_restart) ==
          RestartPoint::kDefault);
    CHECK(race.local_mip_restart == mip_concurrent::HeuristicRestart::kDefault);
    CHECK(race.local_mip_restart_weights == engine.mip_heuristic_local_mip_restart_weights);
}

TEST_CASE("an effort that comes to no work on the model is refused before the search",
          "[heuristics]") {
    // egout's nonzeros << 10 times 1e-12 truncates to a budget of 0; without
    // the refusal the worker would end at once as if it could not search.
    Race race(read(kInstancesDir + "/egout.mps"));
    for (const WorkerKind kind : {WorkerKind::kLocalMip, WorkerKind::kFj}) {
        for (const bool fj_tiny : {false, true}) {
            if (kind == WorkerKind::kLocalMip && fj_tiny) {
                continue;  // a LocalMIP worker reads no FJ budget
            }
            mip_concurrent::HeuristicSettings settings;
            (fj_tiny ? settings.fj_effort : settings.local_mip_effort) = 1e-12;
            const WorkerResult result = mip_concurrent::run_heuristic_worker(
                race.heuristics, heuristic(kind), {}, race.pool, /*worker=*/0, {}, settings);
            INFO(result.detail);
            CHECK(result.status == WorkerStatus::kError);
            CHECK(result.detail.contains(fj_tiny ? "FJ effort 1e-12" : "LocalMIP effort 1e-12"));
            CHECK(race.pool.version() == 0);
        }
    }
}

TEST_CASE("a model without nonzeros ends a heuristic worker blaming no effort", "[heuristics]") {
    // Two integer columns and no row: every effort's budget is no work.
    HighsLp lp = two_integer_mip(ObjSense::kMinimize, 0.0, kInf, 1.0);
    lp.num_row_ = 0;
    lp.row_lower_.clear();
    lp.row_upper_.clear();
    lp.a_matrix_.num_row_ = 0;
    lp.a_matrix_.start_ = {0, 0, 0};
    lp.a_matrix_.index_.clear();
    lp.a_matrix_.value_.clear();
    Race race(lp);
    for (const WorkerKind kind : {WorkerKind::kLocalMip, WorkerKind::kFj}) {
        const WorkerResult result = mip_concurrent::run_heuristic_worker(
            race.heuristics, heuristic(kind), {}, race.pool, /*worker=*/0);
        INFO(result.detail);
        CHECK(result.status == WorkerStatus::kOtherLimit);
        CHECK_FALSE(result.detail.contains("effort"));
    }
}

TEST_CASE("race_highs hands its heuristic settings to the LNS and heuristic workers",
          "[heuristics][race]") {
    // Both effects are timeless: the LNS worker writes its neighbourhood
    // limit before it looks at the pool, and the LocalMIP worker refuses
    // its effort before it searches.  The race ends when its HiGHS worker
    // has solved flugpl.
    const HighsLp lp = read(kInstancesDir + "/flugpl.mps");
    const std::filesystem::path log = std::filesystem::temp_directory_path() /
                                      std::format("mip_concurrent_lns_{}.log", ::getpid());
    std::vector<WorkerConfig> configs(3);
    configs[1].kind = WorkerKind::kLns;
    configs[1].log_file = log.string();
    configs[2].kind = WorkerKind::kLocalMip;
    mip_concurrent::HeuristicSettings settings;
    settings.lns_time_limit_s = 7.25;
    settings.local_mip_effort = 1e-12;
    const std::vector<WorkerResult> results =
        mip_concurrent::race_highs(lp, configs, kInf, {}, true, {},
                                   mip_concurrent::BoundSharing::kIntegers, settings)
            .workers;
    REQUIRE(results.size() == 3);
    std::ifstream in(log);
    std::string first;
    std::getline(in, first);
    std::filesystem::remove(log);
    CHECK(first == "# time_limit_s 7.25");
    INFO(results[2].detail);
    CHECK(results[2].status == WorkerStatus::kError);
    CHECK(results[2].detail.contains("LocalMIP effort 1e-12"));
}

TEST_CASE("the heuristic model refuses what mip-heuristics cannot search", "[heuristics]") {
    HighsLp lp = two_integer_mip(ObjSense::kMinimize, 0.0, kInf, 1.0);
    lp.integrality_[0] = HighsVarType::kSemiContinuous;
    CHECK_THROWS_AS(HeuristicModel(lp, kFeasTol, kSmallMatrixValue), std::invalid_argument);
}

TEST_CASE("a HiGHS worker imports what a LocalMIP worker published", "[heuristics][race]") {
    // Worker 0 is LocalMIP; worker 1, HiGHS, starts once the pool holds
    // LocalMIP's first solution.  Its first user-solution poll comes after
    // setup, before HiGHS has an incumbent of its own, so it must supply that
    // solution, and HiGHS adopts it.  The pool never offers a worker its own
    // entries, and LocalMIP is the only other publisher, so every import is
    // LocalMIP's.  The HiGHS body then requests the stop, as the race's
    // termination does once its last MIP worker returns.
    Race race(read(kInstancesDir + "/egout.mps"));
    std::stop_source stop;
    const std::vector<WorkerResult> results =
        mip_concurrent::race(2, mip_concurrent::kNoTimeLimit, stop,
                             [&](std::size_t worker, std::stop_token token) {
                                 if (worker == 0) {
                                     return mip_concurrent::run_heuristic_worker(
                                         race.heuristics, heuristic(WorkerKind::kLocalMip), token,
                                         race.pool, 0);
                                 }
                                 while (race.pool.version() == 0) {
                                     std::this_thread::yield();
                                 }
                                 WorkerResult highs = mip_concurrent::run_highs_worker(
                                     race.lp, WorkerConfig{}, std::move(token),
                                     std::chrono::steady_clock::time_point::max(), &race.pool, 1);
                                 stop.request_stop();
                                 return highs;
                             })
            .workers;
    const WorkerResult& local_mip = results[0];
    const WorkerResult& highs = results[1];
    INFO(local_mip.detail << " / " << highs.detail);
    CHECK(local_mip.status == WorkerStatus::kStopped);
    CHECK(local_mip.exchange.published >= 1);
    CHECK(local_mip.exchange.imported == 0);
    CHECK(highs.status == WorkerStatus::kOptimal);
    CHECK(highs.exchange.imported >= 1);
}

TEST_CASE("race_highs races heuristic workers beside HiGHS workers", "[heuristics][race]") {
    // The race ends at its time limit: the heuristic workers return only on
    // the stop.  The outcome asserted is the mechanism, not what the limit
    // allowed each worker to find.
    const HighsLp lp = read(kInstancesDir + "/flugpl.mps");
    // Without bound sharing: its confinement of dual presolve reductions
    // changes how HiGHS ends flugpl (the board's gap check comes first).
    std::vector<WorkerConfig> configs(3);
    configs[1].kind = WorkerKind::kLocalMip;
    configs[2].kind = WorkerKind::kFj;
    const std::vector<WorkerResult> results =
        mip_concurrent::race_highs(lp, configs, /*time_limit_s=*/0.5, {}).workers;
    REQUIRE(results.size() == 3);
    INFO(results[0].detail);
    CHECK((results[0].status == WorkerStatus::kOptimal ||
           results[0].status == WorkerStatus::kStopped));
    for (std::size_t i = 1; i < results.size(); ++i) {
        INFO(results[i].detail);
        CHECK(results[i].status == WorkerStatus::kStopped);
        CHECK(results[i].dual_bound == -kInf);
        if (!results[i].solution.empty()) {
            CHECK(is_feasible(lp, results[i].solution));
        }
    }
}

TEST_CASE("heuristic workers search to the tightest HiGHS tolerance", "[heuristics]") {
    std::vector<WorkerConfig> configs(3);
    configs[0].options = {{.name = "mip_feasibility_tolerance", .value = "1e-5"}};
    configs[1].options = {{.name = "mip_feasibility_tolerance", .value = "1e-7"}};
    // A heuristic worker's options are not read, so its tolerance is none.
    configs[2].kind = WorkerKind::kLocalMip;
    configs[2].options = {{.name = "mip_feasibility_tolerance", .value = "1e-9"}};
    CHECK(mip_concurrent::heuristic_tolerance(configs) == 1e-7);
    CHECK(mip_concurrent::exchange_tolerance(configs) == 1e-5);
    // Every MIP worker tighter than HiGHS's default: the race's tolerances
    // are theirs, whatever a heuristic config's entry says.
    std::vector<WorkerConfig> tighter(2);
    tighter[0].options = {{.name = "mip_feasibility_tolerance", .value = "1e-7"}};
    tighter[1].kind = WorkerKind::kLocalMip;
    CHECK(mip_concurrent::exchange_tolerance(tighter) == 1e-7);
    CHECK(mip_concurrent::heuristic_tolerance(tighter) == 1e-7);
    // No HiGHS worker at all: HiGHS's default.
    const std::vector<WorkerConfig> heuristics_only(1, heuristic(WorkerKind::kFj));
    CHECK(mip_concurrent::heuristic_tolerance(heuristics_only) == 1e-6);
}

TEST_CASE("a model the heuristics refuse is raced by the HiGHS workers alone",
          "[heuristics][race]") {
    // An integer column bounded [0.3, 0.7] holds no integer: mip-heuristics
    // refuses the model, which HiGHS solves as infeasible.
    HighsLp lp = two_integer_mip(ObjSense::kMinimize, -kInf, kInf, 1.0);
    lp.col_lower_[0] = 0.3;
    lp.col_upper_[0] = 0.7;
    // Without bound sharing: its confinement of dual presolve reductions
    // changes how HiGHS ends flugpl (the board's gap check comes first).
    std::vector<WorkerConfig> configs(3);
    configs[1].kind = WorkerKind::kLocalMip;
    configs[2].kind = WorkerKind::kFj;
    const mip_concurrent::RaceResult race =
        mip_concurrent::race_highs(lp, configs, mip_concurrent::kNoTimeLimit, {});
    const std::vector<WorkerResult>& results = race.workers;
    INFO(results[0].detail);
    CHECK(race.reason == mip_concurrent::StopReason::kInfeasible);
    CHECK(results[0].status == WorkerStatus::kInfeasible);
    for (std::size_t i = 1; i < results.size(); ++i) {
        INFO(results[i].detail);
        CHECK(results[i].status == WorkerStatus::kError);
        CHECK(results[i].kind == configs[i].kind);
        CHECK(results[i].detail.contains("cannot search this model"));
    }
}

TEST_CASE("the restart source hands out the pool's solutions", "[heuristics]") {
    Race race(two_integer_mip(ObjSense::kMinimize, 1.0, kInf, 1.0));
    double seconds = 0.0;
    const RestartSource source =
        mip_concurrent::pool_restart_source(race.heuristics, race.pool, seconds, false);
    Rng rng(1);
    std::vector<double> out;
    CHECK_FALSE(source(rng, out));  // an empty pool

    const std::vector<double> pooled = {1.0, 0.0};
    REQUIRE(race.pool.publish(/*worker=*/1, pooled) != mip_concurrent::PublishResult::kInvalid);
    REQUIRE(source(rng, out));
    CHECK(out == pooled);  // the one entry, copied
    // Each call's time, the pool's lock and the copy, adds to the caller's.
    CHECK(seconds > 0.0);
}

TEST_CASE("the best-only restart source hands out the pool's best alone", "[heuristics]") {
    Race race(two_integer_mip(ObjSense::kMinimize, 1.0, kInf, 1.0));
    double seconds = 0.0;
    const RestartSource source =
        mip_concurrent::pool_restart_source(race.heuristics, race.pool, seconds, true);
    Rng rng(1);
    std::vector<double> out;
    CHECK_FALSE(source(rng, out));  // an empty pool

    // Two entries from two workers: the mixed draw could cross them over or
    // copy the worse one, the best-only source never does.
    const std::vector<double> worse = {1.0, 1.0};
    const std::vector<double> best = {1.0, 0.0};
    REQUIRE(race.pool.publish(/*worker=*/1, worse) != mip_concurrent::PublishResult::kInvalid);
    REQUIRE(race.pool.publish(/*worker=*/2, best) == mip_concurrent::PublishResult::kNewBest);
    for (int draw = 0; draw < 20; ++draw) {
        REQUIRE(source(rng, out));
        CHECK(out == best);
    }
    CHECK(seconds > 0.0);
}

TEST_CASE("the LNS worker searches around LocalMIP's least-violated point", "[heuristics][race]") {
    // x + y >= 3 over binaries: infeasible, so LocalMIP never publishes and
    // the pool stays empty, and every point it holds violates the row.  The
    // LocalMIP worker retains its least-violated one; the test thread waits
    // for it, then stops the worker.  The guard only keeps a broken run from
    // hanging the suite.
    Race race(two_integer_mip(ObjSense::kMinimize, 3.0, kInf, 1.0));
    LeastViolatedPoint retained;
    std::stop_source stop_local;
    std::jthread local([&] {
        static_cast<void>(mip_concurrent::run_heuristic_worker(
            race.heuristics, heuristic(WorkerKind::kLocalMip), stop_local.get_token(), race.pool,
            /*worker=*/0, {}, {}, &retained));
    });
    const auto guard = std::chrono::steady_clock::now() + std::chrono::minutes(1);
    while (!retained.best() && std::chrono::steady_clock::now() < guard) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    stop_local.request_stop();
    local.join();
    REQUIRE(retained.best().has_value());
    const LeastViolatedPoint::Point point = retained.best().value_or(LeastViolatedPoint::Point{});
    CHECK(point.violation > 0.0);

    // The LNS worker, from that point through the race's start, mutates it
    // while the pool is empty.  The start's second call requests its stop,
    // so it has run at least the first neighbourhood: infeasible, as every
    // one of this model is.
    const auto from_point = mip_concurrent::least_violated_start(race.heuristics, retained);
    std::stop_source stop_lns;
    int starts = 0;
    std::vector<double> first;
    const auto start = [&](std::vector<double>& out) {
        if (++starts == 2) {
            stop_lns.request_stop();
        }
        const bool given = from_point(out);
        if (starts == 1) {
            first = out;
        }
        return given;
    };
    const WorkerConfig config{.kind = WorkerKind::kLns};
    const WorkerResult result = mip_concurrent::run_lns_worker(
        race.lp, config, stop_lns.get_token(), std::chrono::steady_clock::time_point::max(),
        race.pool, /*worker=*/1, kFeasTol, {}, {}, nullptr, nullptr, start);
    CHECK(first == *point.x);  // the view is the model here: nothing to presolve
    CHECK(result.lns[0].tried >= 1);
    CHECK(race.pool.version() == 0);
}

TEST_CASE("a LocalMIP worker's first start is the pooled point", "[heuristics][race]") {
    // x + y >= 1 over binaries, minimising x + y, and a continuous column z
    // in no row and with no cost: no search ever moves it, so every solution
    // the worker finds keeps the z it started from.  The pool holds the poor
    // point (1, 1) with z = 7.25; slot 0 takes its first start from the
    // restart source unperturbed, so the improvement it publishes, and the
    // stop with it, carries z = 7.25.  A start of its own would not.
    HighsLp lp;
    lp.num_col_ = 3;
    lp.num_row_ = 1;
    lp.sense_ = ObjSense::kMinimize;
    lp.col_cost_ = {1.0, 1.0, 0.0};
    lp.col_lower_ = {0.0, 0.0, 0.0};
    lp.col_upper_ = {1.0, 1.0, 10.0};
    lp.row_lower_ = {1.0};
    lp.row_upper_ = {kInf};
    lp.a_matrix_.format_ = MatrixFormat::kColwise;
    lp.a_matrix_.num_col_ = 3;
    lp.a_matrix_.num_row_ = 1;
    lp.a_matrix_.start_ = {0, 1, 2, 2};
    lp.a_matrix_.index_ = {0, 0};
    lp.a_matrix_.value_ = {1.0, 1.0};
    lp.integrality_ = {HighsVarType::kInteger, HighsVarType::kInteger, HighsVarType::kContinuous};
    Race race(std::move(lp));
    constexpr double kMarker = 7.25;
    REQUIRE(race.pool.publish(/*worker=*/1, {1.0, 1.0, kMarker}) ==
            mip_concurrent::PublishResult::kNewBest);

    const StoppedRun run = run_until_first_new_best(race, heuristic(WorkerKind::kLocalMip));
    INFO(run.result.detail);
    REQUIRE(run.result.solution.size() == 3);
    CHECK(run.result.primal_bound == Catch::Approx(1.0));
    CHECK(run.result.solution[2] == kMarker);
}

TEST_CASE("a heuristic worker publishes only what beats the pool's best", "[heuristics]") {
    Race race(two_integer_mip(ObjSense::kMinimize, 1.0, kInf, 1.0));
    constexpr double kMin = 1.0;
    CHECK(mip_concurrent::improves_on_pool(race.pool, kMin, 5.0));  // an empty pool
    REQUIRE(race.pool.publish(/*worker=*/1, {1.0, 1.0}) == mip_concurrent::PublishResult::kNewBest);
    CHECK(mip_concurrent::improves_on_pool(race.pool, kMin, 1.0));
    CHECK_FALSE(mip_concurrent::improves_on_pool(race.pool, kMin, 2.0));  // equal
    // The pool's best found again, an ulp or so lower.
    CHECK_FALSE(mip_concurrent::improves_on_pool(race.pool, kMin, 2.0 - 1e-12));
    CHECK_FALSE(mip_concurrent::improves_on_pool(race.pool, kMin, 3.0));

    // A maximisation: the view's objective is the negated original one.
    Race max_race(two_integer_mip(ObjSense::kMaximize, -kInf, 1.5, 1.0));
    constexpr double kMax = -1.0;
    CHECK(mip_concurrent::improves_on_pool(max_race.pool, kMax, 0.0));  // an empty pool
    REQUIRE(max_race.pool.publish(/*worker=*/1, {0.0, 0.0}) ==
            mip_concurrent::PublishResult::kNewBest);
    CHECK(mip_concurrent::improves_on_pool(max_race.pool, kMax, -1.0));  // x + y = 1
    CHECK_FALSE(mip_concurrent::improves_on_pool(max_race.pool, kMax, 0.0));
}

TEST_CASE("a LocalMIP worker does not publish a solution the pool already beats",
          "[heuristics][race]") {
    // The pool already holds the optimum of p0548, a pure binary model, so
    // no point within the feasibility tolerance beats it either.  The race's
    // time limit ends the worker, whatever it found: nothing it finds can
    // beat the pool, so it publishes nothing.  Without the filter it would
    // publish what it finds, and the pool, not yet full, would admit it.
    Race race(read(kInstancesDir + "/p0548.mps"));
    std::vector<double> optimum;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        mip_concurrent::cpu_long_lived(highs).value();
        highs.setOptionValue("threads", 1);
        REQUIRE(highs.passModel(race.lp) == HighsStatus::kOk);
        REQUIRE(highs.run() == HighsStatus::kOk);
        optimum = highs.getSolution().col_value;
    }).join();
    REQUIRE(race.pool.publish(/*worker=*/1, optimum) == mip_concurrent::PublishResult::kNewBest);
    const std::uint64_t version = race.pool.version();

    const std::vector<WorkerResult> results =
        mip_concurrent::race(1, /*time_limit_s=*/0.2, {},
                             [&](std::size_t, const std::stop_token& token) {
                                 return mip_concurrent::run_heuristic_worker(
                                     race.heuristics, heuristic(WorkerKind::kLocalMip), token,
                                     race.pool, 0);
                             })
            .workers;
    CHECK(results[0].exchange.published == 0);
    CHECK(results[0].exchange.publish_refused == 0);
    CHECK(race.pool.version() == version);
}

TEST_CASE("a race with heuristic workers ends when its MIP workers do", "[heuristics][race]") {
    // No time limit: the heuristic workers return only on the race's stop,
    // which the race board requests once the MIP workers are done.
    // Without bound sharing: its confinement of dual presolve reductions
    // changes how HiGHS ends flugpl, which this test does not cover.
    std::vector<WorkerConfig> configs(3);
    configs[1].kind = WorkerKind::kLocalMip;
    configs[2].kind = WorkerKind::kFj;

    SECTION("on a proof") {
        const mip_concurrent::RaceResult race = mip_concurrent::race_highs(
            read(kInstancesDir + "/flugpl.mps"), configs, mip_concurrent::kNoTimeLimit, {},
            /*exchange=*/true, {}, mip_concurrent::BoundSharing::kOff);
        INFO(to_string(race.reason) << ", worker 0 " << to_string(race.workers[0].status));
        CHECK(race.status == mip_concurrent::RaceStatus::kOptimal);
        // HiGHS's own proof, or the board's gap check when the pool's best and
        // the worker's dual bound close the gap before HiGHS returns, which
        // stops the worker: which comes first is scheduling.
        CHECK((race.reason == mip_concurrent::StopReason::kOptimal ||
               race.reason == mip_concurrent::StopReason::kGapLimit));
        CHECK((race.workers[0].status == WorkerStatus::kOptimal ||
               race.workers[0].status == WorkerStatus::kStopped));
        CHECK(race.workers[1].status == WorkerStatus::kStopped);
        CHECK(race.workers[2].status == WorkerStatus::kStopped);
    }
    SECTION("without one, when the last MIP worker returns") {
        configs[0].options = {{.name = "mip_max_nodes", .value = "0"}};
        const mip_concurrent::RaceResult race = mip_concurrent::race_highs(
            read(kInstancesDir + "/bell5.mps"), configs, mip_concurrent::kNoTimeLimit, {},
            /*exchange=*/true, {}, mip_concurrent::BoundSharing::kOff);
        CHECK(race.reason == mip_concurrent::StopReason::kWorkersDone);
        CHECK(race.workers[0].status == WorkerStatus::kOtherLimit);
        CHECK(race.workers[1].status == WorkerStatus::kStopped);
        CHECK(race.workers[2].status == WorkerStatus::kStopped);
    }
}

TEST_CASE("a heuristic worker's new best that closes the gap stops the race",
          "[heuristics][race][board]") {
    // A MIP worker has proved a dual bound of 1 on x + y >= 1 over binaries,
    // minimising x + y; the heuristic worker's publish of the optimum closes
    // the gap, and the board's stop ends it.  It only returns on that stop.
    Race race(two_integer_mip(ObjSense::kMinimize, 1.0, kInf, 1.0));
    std::stop_source stop;
    RaceBoard board(&race.pool, race.original.sense, stop, mip_concurrent::GapLimits{},
                    /*mip_workers=*/1);
    board.report_dual(1.0);
    WorkerResult result;
    std::jthread([&] {
        result = mip_concurrent::run_heuristic_worker(
            race.heuristics, heuristic(WorkerKind::kLocalMip), stop.get_token(), race.pool, 0,
            [&board] { board.check_gap(); });
    }).join();
    CHECK(board.reason() == mip_concurrent::StopReason::kGapLimit);
    CHECK(result.status == WorkerStatus::kStopped);
    CHECK(race.pool.best_objective() == Catch::Approx(1.0));
}

TEST_CASE("a race at a tighter tolerance than the default proves beside heuristic workers",
          "[heuristics][race]") {
    // The only MIP worker runs at 1e-7.  The race's tolerance is its, not
    // the default a heuristic config's entry would bring, so its proof of
    // optimality counts.  Without bound sharing, as above.
    std::vector<WorkerConfig> configs(2);
    configs[0].options = {{.name = "mip_feasibility_tolerance", .value = "1e-7"}};
    configs[1].kind = WorkerKind::kLocalMip;
    const mip_concurrent::RaceResult race = mip_concurrent::race_highs(
        read(kInstancesDir + "/flugpl.mps"), configs, mip_concurrent::kNoTimeLimit, {},
        /*exchange=*/true, {}, mip_concurrent::BoundSharing::kOff);
    INFO(race.workers[0].detail);
    INFO(to_string(race.reason) << ", worker 0 " << to_string(race.workers[0].status));
    CHECK(race.workers[0].at_race_tolerance);
    CHECK(race.status == mip_concurrent::RaceStatus::kOptimal);
    // HiGHS's own proof, or the board's gap check when the pool's best and
    // the worker's dual bound close the gap before HiGHS returns: the board
    // counts either only at the race's tolerance, and which comes first is
    // scheduling.
    CHECK((race.reason == mip_concurrent::StopReason::kOptimal ||
           race.reason == mip_concurrent::StopReason::kGapLimit));
}

TEST_CASE("a race of heuristic workers alone needs a time limit", "[heuristics][race]") {
    const HighsLp lp = read(kInstancesDir + "/flugpl.mps");
    const std::vector<WorkerConfig> configs(1, heuristic(WorkerKind::kLocalMip));
    CHECK_THROWS_AS(mip_concurrent::race_highs(lp, configs, mip_concurrent::kNoTimeLimit, {}),
                    std::invalid_argument);
    const mip_concurrent::RaceResult race =
        mip_concurrent::race_highs(lp, configs, /*time_limit_s=*/0.2, {});
    CHECK(race.workers[0].status == WorkerStatus::kStopped);
}
