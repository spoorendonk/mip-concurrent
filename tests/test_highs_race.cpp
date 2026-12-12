// HiGHS workers in the race: each solves its own copy of a bundled model to a
// valid status with a feasible solution, the shared stop signal ends every one
// of them, config options and log files reach each worker, and bounds follow
// the model's sense.  Outcomes are fixed by the model and the seeds, not by the
// clock: HiGHS is deterministic single-threaded.

#include "exchange_pool.h"
#include "feasibility.h"
#include "Highs.h"
#include "highs_portfolio.h"
#include "highs_worker.h"
#include "incumbent_trace.h"
#include "instances.h"
#include "live_table.h"
#include "portfolio.h"
#include "race.h"
#include "small_models.h"

#include <algorithm>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <latch>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

using mip_concurrent::OptionSetting;
using mip_concurrent::RaceResult;
using mip_concurrent::RaceStatus;
using mip_concurrent::WorkerConfig;
using mip_concurrent::WorkerResult;
using mip_concurrent::WorkerStatus;

namespace {

const std::string kInstancesDir = kInstancesPath;
constexpr double kUnlimited = std::numeric_limits<double>::infinity();
constexpr double kInf = std::numeric_limits<double>::infinity();

// flugpl's optimal objective (MIPLIB 3).
constexpr double kFlugplOptimum = 1201500.0;

// bell5 is not solved by presolve or at the root, so its workers reach HiGHS's
// MIP limit checks before they could finish.
const std::string kBranchingModel = kInstancesDir + "/bell5.mps";

HighsLp read(const std::string& path) {
    auto model = mip_concurrent::read_model(path);
    REQUIRE(model.has_value());
    return *model;
}

std::vector<WorkerConfig> seeded_configs(std::size_t workers) {
    std::vector<WorkerConfig> configs(workers);
    for (std::size_t i = 0; i < workers; ++i) {
        configs[i].seed = static_cast<int>(i);
    }
    return configs;
}

constexpr auto kNoDeadline = std::chrono::steady_clock::time_point::max();

// A worker run on a thread of its own, as the race runs it.  Catch2's main
// thread may already hold a HiGHS scheduler of another size from an earlier
// test case, which a worker cannot run on (see `run_highs_worker`).
WorkerResult solve_on_fresh_thread(const HighsLp& model, std::stop_token stop,
                                   std::chrono::steady_clock::time_point deadline,
                                   const WorkerConfig& config = {}) {
    WorkerResult result;
    std::jthread([&] {
        result = mip_concurrent::run_highs_worker(model, config, std::move(stop), deadline);
    }).join();
    return result;
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream file(path);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

}  // namespace

TEST_CASE("four HiGHS workers race flugpl to optimality", "[highs][race]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const RaceResult race = mip_concurrent::race_highs(model, seeded_configs(4), kUnlimited, {});
    CHECK(race.status == RaceStatus::kOptimal);
    CHECK(race.objective == Catch::Approx(kFlugplOptimum));
    CHECK(is_feasible(model, race.solution));
    REQUIRE(race.workers.size() == 4);
    // The first proof stops the others, so each either proved it too or was
    // stopped; whatever solution it holds is feasible.
    for (const WorkerResult& result : race.workers) {
        INFO(result.detail);
        CHECK((result.status == WorkerStatus::kOptimal || result.status == WorkerStatus::kStopped));
        if (result.status == WorkerStatus::kOptimal) {
            CHECK(result.primal_bound == Catch::Approx(kFlugplOptimum));
        }
        // Up to rounding: once imported bounds fix its domain, a worker's dual
        // bound comes from those bounds and its primal one from its solution,
        // by different arithmetic that can differ by an ulp.
        CHECK(result.dual_bound <=
              result.primal_bound + (1e-12 * std::max(1.0, std::abs(result.primal_bound))));
        CHECK(result.run_time_s > 0.0);
        if (!result.solution.empty()) {
            CHECK(is_feasible(model, result.solution));
        }
    }
}

namespace {

// Each row's activity at a fixed point, with its bounds, sorted: equal for
// two models whose rows are the same up to their order.
std::vector<std::tuple<double, double, double>> rows_up_to_order(const HighsLp& lp) {
    REQUIRE(lp.a_matrix_.isColwise());
    std::vector<double> activity(static_cast<std::size_t>(lp.num_row_), 0.0);
    for (HighsInt j = 0; j < lp.num_col_; ++j) {
        for (HighsInt k = lp.a_matrix_.start_[j]; k < lp.a_matrix_.start_[j + 1]; ++k) {
            activity[lp.a_matrix_.index_[k]] += lp.a_matrix_.value_[k] * (j + 1);
        }
    }
    std::vector<std::tuple<double, double, double>> rows;
    rows.reserve(activity.size());
    for (HighsInt i = 0; i < lp.num_row_; ++i) {
        rows.emplace_back(lp.row_lower_[i], lp.row_upper_[i], activity[i]);
    }
    std::ranges::sort(rows);
    return rows;
}

}  // namespace

TEST_CASE("permute_rows reorders the rows alone, by its seed", "[highs]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    CHECK(mip_concurrent::permute_rows(model, 0) == model);
    const HighsLp permuted = mip_concurrent::permute_rows(model, 3);
    CHECK(mip_concurrent::permute_rows(model, 3) == permuted);
    CHECK(mip_concurrent::permute_rows(model, 4) != permuted);
    CHECK(permuted.row_lower_ != model.row_lower_);
    CHECK(rows_up_to_order(permuted) == rows_up_to_order(model));
    CHECK(permuted.col_cost_ == model.col_cost_);
    CHECK(permuted.col_lower_ == model.col_lower_);
    CHECK(permuted.col_upper_ == model.col_upper_);
    CHECK(permuted.integrality_ == model.integrality_);
    for (HighsInt j = 0; j < permuted.num_col_; ++j) {
        const auto begin = permuted.a_matrix_.index_.begin() + permuted.a_matrix_.start_[j];
        const auto end = permuted.a_matrix_.index_.begin() + permuted.a_matrix_.start_[j + 1];
        CHECK(std::is_sorted(begin, end));
    }
}

TEST_CASE("a worker with permuted rows solves the model as read", "[highs]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    WorkerConfig config;
    config.row_permutation = 5;
    const WorkerResult result = solve_on_fresh_thread(model, {}, kNoDeadline, config);
    INFO(result.detail);
    CHECK(result.status == WorkerStatus::kOptimal);
    CHECK(result.primal_bound == Catch::Approx(kFlugplOptimum));
    CHECK(is_feasible(model, result.solution));
}

TEST_CASE("a race's live rows are its trace, its bound and nodes never falling", "[highs][race]") {
    const HighsLp model = read(kBranchingModel);
    const std::vector<WorkerConfig> configs = seeded_configs(4);
    std::string text;
    mip_concurrent::LiveTable live([&text](std::string_view lines) { text += lines; });
    live.header({}, {}, configs);
    text.clear();
    const RaceResult race = mip_concurrent::race_highs(
        model, configs, kUnlimited, {}, /*exchange=*/true, {}, mip_concurrent::BoundSharing::kAll,
        {}, mip_concurrent::DualConfinement::kStrong, {}, &live);
    REQUIRE(!race.trace.empty());
    CHECK(live.rows() == race.trace.size());

    std::istringstream lines(text);
    std::string line;
    std::size_t i = 0;
    double last_dual = -std::numeric_limits<double>::infinity();
    std::int64_t last_nodes = 0;
    while (std::getline(lines, line)) {
        INFO(line);
        // A heartbeat, on a machine slow enough for one.
        const bool heartbeat = line.starts_with(' ');
        std::istringstream row(line);
        std::string letter;
        std::string time;
        std::string objective;
        std::string dual;
        std::string gap;
        std::int64_t nodes = -1;
        if (!heartbeat) {
            row >> letter;
        }
        row >> time >> objective >> dual >> gap >> nodes;
        REQUIRE(row);
        const double dual_bound =
            dual == "-" ? -std::numeric_limits<double>::infinity() : std::stod(dual);
        CHECK(dual_bound >= last_dual);
        CHECK(nodes >= last_nodes);
        last_dual = dual_bound;
        last_nodes = nodes;
        if (heartbeat) {
            continue;
        }
        std::size_t worker = configs.size();
        row >> worker;
        REQUIRE(i < race.trace.size());
        CHECK(letter == std::string(1, race.trace[i].source));
        CHECK(letter != "*");
        CHECK(time == std::format("{:.3f}", race.trace[i].time_s));
        CHECK(std::stod(objective) == race.trace[i].objective);
        CHECK(worker == race.trace[i].worker);
        ++i;
    }
    CHECK(i == race.trace.size());
    // bell5 is not solved at the root, so the seats counted nodes; the rows
    // need not show them, if the last incumbent came at the root.
    CHECK(race.trace.back().objective == Catch::Approx(race.objective));
}

namespace {

std::string lower(std::string text) {
    std::ranges::transform(text, text.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

}  // namespace

TEST_CASE("a seat's row has the letter HiGHS's log gives its solution", "[highs][race]") {
    const HighsLp model = read(kBranchingModel);
    // With the exchange the seat's solutions reach the trace through the pool,
    // without it straight from the callback.
    const bool exchange = GENERATE(true, false);
    const std::filesystem::path log_path =
        std::filesystem::temp_directory_path() /
        std::format("mip_concurrent_letters_{}_{}.log", ::getpid(), exchange);
    std::vector<WorkerConfig> configs = seeded_configs(1);
    configs[0].log_file = log_path.string();
    configs[0].options = {{.name = "mip_max_nodes", .value = "200"}};
    std::string text;
    mip_concurrent::LiveTable live([&text](std::string_view lines) { text += lines; });
    live.header({}, {}, configs);
    const std::string header = text;
    text.clear();
    const RaceResult race = mip_concurrent::race_highs(
        model, configs, kUnlimited, {}, exchange, {}, mip_concurrent::BoundSharing::kAll, {},
        mip_concurrent::DualConfinement::kStrong, {}, &live);
    const std::string log = read_file(log_path);
    std::filesystem::remove(log_path);
    INFO(log);
    INFO(text);

    // The log's lettered lines: `<letter> <nodes> <queue> <leaves> <explored>
    // <best bound> <best solution> ...`.
    std::vector<std::pair<char, double>> logged;
    std::istringstream log_lines(log);
    for (std::string line; std::getline(log_lines, line);) {
        std::istringstream fields(line);
        std::string letter;
        std::string skipped;
        double nodes = 0.0;
        double objective = 0.0;
        if (line.size() > 2 && line[0] == ' ' && line[1] != ' ' && line[2] == ' ' &&
            fields >> letter >> nodes >> skipped >> skipped >> skipped >> skipped >> objective) {
            logged.emplace_back(letter[0], objective);
        }
    }
    std::vector<std::pair<char, double>> rows;
    std::istringstream row_lines(text);
    for (std::string line; std::getline(row_lines, line);) {
        std::istringstream fields(line.substr(1));
        double time = 0.0;
        double objective = 0.0;
        if (!line.starts_with(' ') && fields >> time >> objective) {
            rows.emplace_back(line[0], objective);
        }
    }
    REQUIRE(rows.size() == logged.size());
    std::set<char> letters;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        CHECK(rows[i].first == logged[i].first);
        CHECK(rows[i].second == Catch::Approx(logged[i].second).epsilon(1e-6));
        letters.insert(rows[i].first);
    }
    CHECK(letters.size() > 1);

    // The header lists every source of the log's key, `<letter> => <name>;`.
    std::size_t sources = 0;
    for (std::size_t at = log.find(" => "); at != std::string::npos;
         at = log.find(" => ", at + 1)) {
        const std::string name = log.substr(at + 4, log.find_first_of(";\n", at) - at - 4);
        ++sources;
        // mip-heuristics' second name for feasibility jump, with its letter.
        if (name == "FJ") {
            continue;
        }
        INFO(name);
        const std::size_t listed = lower(header).find(" " + lower(name));
        REQUIRE(listed != std::string::npos);
        CHECK(header[listed - 1] == log[at - 1]);
    }
    CHECK(sources > 20);
}

TEST_CASE("a requested stop ends every HiGHS worker", "[highs][race]") {
    const HighsLp model = read(kBranchingModel);
    std::stop_source stop;
    stop.request_stop();
    const std::vector<WorkerResult> results =
        mip_concurrent::race_highs(model, seeded_configs(4), kUnlimited, stop).workers;
    for (const WorkerResult& result : results) {
        INFO(result.detail);
        CHECK(result.status == WorkerStatus::kStopped);
    }
}

TEST_CASE("a stop requested mid-solve ends every HiGHS worker", "[highs][race]") {
    // dcmulti takes seconds per worker; the stop comes once every worker has
    // entered its solve.  A worker that still finished first reports optimal,
    // so the check is one-sided: the point is that the race returns and, under
    // ThreadSanitizer, that the stop crosses threads without a race.
    const HighsLp model = read(kInstancesDir + "/dcmulti.mps");
    const std::vector<WorkerConfig> configs = seeded_configs(4);
    std::stop_source stop;
    std::latch started(static_cast<std::ptrdiff_t>(configs.size()));
    const std::jthread requester([&] {
        started.wait();
        stop.request_stop();
    });
    const std::vector<WorkerResult> results =
        mip_concurrent::race(configs.size(), kUnlimited, stop,
                             [&](std::size_t worker, std::stop_token token) {
                                 started.count_down();
                                 return mip_concurrent::run_highs_worker(
                                     model, configs[worker], std::move(token), kNoDeadline);
                             })
            .workers;
    for (const WorkerResult& result : results) {
        INFO(result.detail);
        CHECK((result.status == WorkerStatus::kStopped || result.status == WorkerStatus::kOptimal));
    }
}

TEST_CASE("the race's time limit ends every HiGHS worker", "[highs][race]") {
    const HighsLp model = read(kBranchingModel);
    // So small that the time left at each worker's start is nothing: HiGHS's
    // own limit then ends the run at its first check, whatever the load.
    const std::vector<WorkerResult> results =
        mip_concurrent::race_highs(model, seeded_configs(4), 1e-9, {}).workers;
    for (const WorkerResult& result : results) {
        INFO(result.detail);
        CHECK(result.status == WorkerStatus::kStopped);
    }
}

TEST_CASE("config options reach every HiGHS worker", "[highs][race]") {
    const HighsLp model = read(kBranchingModel);
    std::vector<WorkerConfig> configs = seeded_configs(2);
    for (WorkerConfig& config : configs) {
        config.options = {{.name = "mip_max_nodes", .value = "0"}};
    }
    const std::vector<WorkerResult> results =
        mip_concurrent::race_highs(model, configs, kUnlimited, {}).workers;
    for (const WorkerResult& result : results) {
        INFO(result.detail);
        CHECK(result.status == WorkerStatus::kOtherLimit);
    }
}

TEST_CASE("each HiGHS worker logs to its own file", "[highs][race]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / std::format("mip_concurrent_logs_{}", ::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    std::vector<WorkerConfig> configs = seeded_configs(2);
    for (std::size_t i = 0; i < configs.size(); ++i) {
        configs[i].log_file = (dir / std::format("worker_{}.log", i)).string();
        // A previous run's log, which HiGHS alone would append to.
        std::ofstream(configs[i].log_file) << "Running HiGHS from an earlier run\n";
    }
    const std::vector<WorkerResult> results =
        mip_concurrent::race_highs(model, configs, kUnlimited, {}).workers;
    for (std::size_t i = 0; i < configs.size(); ++i) {
        CHECK((results[i].status == WorkerStatus::kOptimal ||
               results[i].status == WorkerStatus::kStopped));
        const std::string log = read_file(configs[i].log_file);
        INFO(log);
        // The earlier run's log is gone, and no worker writes to another's
        // file.  HiGHS's banner tells nothing here: it logs it once per
        // process, so only the first worker's file has it.
        CHECK_FALSE(log.contains("from an earlier run"));
        // The worker's exchange counts close its log, once.
        const std::string own = std::format("mip-concurrent worker {} exchange: published", i);
        const std::size_t first = log.find(own);
        CHECK(first != std::string::npos);
        CHECK(log.find(own, first + 1) == std::string::npos);
        CHECK_FALSE(
            log.contains(std::format("mip-concurrent worker {} exchange: published", 1 - i)));
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("an unwritable log file is a worker error", "[highs][race]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    WorkerConfig config;
    config.log_file = "/nonexistent_mip_concurrent_dir/worker_0.log";
    const std::vector<WorkerConfig> configs = {config};
    const std::vector<WorkerResult> results =
        mip_concurrent::race_highs(model, configs, kUnlimited, {}).workers;
    INFO(results[0].detail);
    CHECK(results[0].status == WorkerStatus::kError);
    CHECK(results[0].detail.contains("cannot write log file"));
}

TEST_CASE("race_highs gives every worker the race's deadline", "[highs][race]") {
    // Presolve solves this model before HiGHS first polls the interrupt, so
    // the race's own stop cannot end it; only a worker time limit taken from
    // the race's deadline can.
    const HighsLp model = two_integer_mip(ObjSense::kMaximize, -kInf, 1.5, 1.0);
    const std::vector<WorkerResult> results =
        mip_concurrent::race_highs(model, seeded_configs(2), 1e-9, {}).workers;
    for (const WorkerResult& result : results) {
        INFO(result.detail);
        CHECK(result.status == WorkerStatus::kStopped);
    }
}

TEST_CASE("a maximization's bounds are in its own sense", "[highs][race]") {
    // max x + y  s.t.  x + y <= 1.5,  x, y binary: optimum 1.
    const HighsLp model = two_integer_mip(ObjSense::kMaximize, -kInf, 1.5, 1.0);

    const WorkerResult solved = solve_on_fresh_thread(model, {}, kNoDeadline);
    INFO(solved.detail);
    CHECK(solved.status == WorkerStatus::kOptimal);
    CHECK(solved.primal_bound == Catch::Approx(1.0));
    CHECK(solved.dual_bound >= solved.primal_bound - 1e-9);

    // No solution and no bound: the infinities are the maximization's worst.
    const WorkerResult stopped = solve_on_fresh_thread(
        model, {}, std::chrono::steady_clock::now() - std::chrono::seconds(1));
    CHECK(stopped.status == WorkerStatus::kStopped);
    CHECK(stopped.primal_bound == -kInf);
    CHECK(stopped.dual_bound == kInf);
}

TEST_CASE("an infeasible MIP reports infeasible", "[highs][race]") {
    // x + y >= 3 with x, y binary.
    const WorkerResult result = solve_on_fresh_thread(
        two_integer_mip(ObjSense::kMinimize, 3.0, kInf, 1.0), {}, kNoDeadline);
    INFO(result.detail);
    CHECK(result.status == WorkerStatus::kInfeasible);
    CHECK(result.solution.empty());
}

TEST_CASE("an unbounded MIP reports unbounded", "[highs][race]") {
    // max x + y  s.t.  x + y >= 0,  x, y non-negative integers.  HiGHS says
    // unbounded, not unbounded-or-infeasible, only when it holds a solution
    // as the root LP proves unbounded: presolve off keeps it from concluding
    // earlier, and x = y = 0 is found before the root LP.
    WorkerConfig config;
    config.options = {{.name = "presolve", .value = "off"}};
    const WorkerResult result = solve_on_fresh_thread(
        two_integer_mip(ObjSense::kMaximize, 0.0, kInf, kInf), {}, kNoDeadline, config);
    INFO(result.detail);
    CHECK(result.status == WorkerStatus::kUnbounded);
}

TEST_CASE("an expired deadline stops a HiGHS worker before it solves", "[highs][race]") {
    // flugpl solves in well under a second, so only a limit taken from the
    // deadline, not the race's full limit or none, stops it.
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const WorkerResult result = solve_on_fresh_thread(
        model, {}, std::chrono::steady_clock::now() - std::chrono::seconds(1));
    INFO(result.detail);
    CHECK(result.status == WorkerStatus::kStopped);
    CHECK(result.solution.empty());
}

TEST_CASE("read_model takes MIPs only", "[highs]") {
    CHECK(mip_concurrent::read_model(kInstancesDir + "/flugpl.mps").has_value());
    CHECK_FALSE(mip_concurrent::read_model(kInstancesDir + "/afiro.mps").has_value());
    CHECK_FALSE(mip_concurrent::read_model(kInstancesDir + "/no_such_model.mps").has_value());
}

TEST_CASE("check_options accepts HiGHS options and refuses the rest", "[highs]") {
    const auto check = [](const std::string& name, const std::string& value) {
        const std::vector<OptionSetting> options = {{.name = name, .value = value}};
        return mip_concurrent::check_options(options).has_value();
    };
    CHECK(check("mip_heuristic_effort", "0.1"));
    CHECK(check("presolve", "off"));
    CHECK(check("mip_detect_symmetry", "false"));
    CHECK_FALSE(check("no_such_option", "1"));
    CHECK_FALSE(check("mip_heuristic_effort", "high"));
    // A valid value, refused: the reduced column it adds maps to no original.
    CHECK_FALSE(check("presolve_fm_obj_reformulation", "true"));
    // Set by the worker itself, or would make every worker write one file.
    for (const std::string_view name : mip_concurrent::kRefusedOptions) {
        INFO(name);
        CHECK_FALSE(check(std::string(name), "1"));
    }
}

TEST_CASE("race_highs refuses a heuristic worker without the solution pool", "[highs]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    std::vector<WorkerConfig> configs = seeded_configs(2);
    configs[1].kind = mip_concurrent::WorkerKind::kLocalMip;
    CHECK_THROWS_AS(mip_concurrent::race_highs(model, configs, kUnlimited, {}, /*exchange=*/false),
                    std::invalid_argument);
}

TEST_CASE("race_highs refuses an LNS worker without the pool or a limit", "[highs]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    std::vector<WorkerConfig> configs = seeded_configs(2);
    configs[1].kind = mip_concurrent::WorkerKind::kLns;
    CHECK_THROWS_AS(mip_concurrent::race_highs(model, configs, kUnlimited, {}, /*exchange=*/false),
                    std::invalid_argument);
    // Alone, it returns only on the race's stop, and nothing else ends it.
    const std::vector<WorkerConfig> alone(configs.begin() + 1, configs.end());
    CHECK_THROWS_AS(mip_concurrent::race_highs(model, alone, kUnlimited, {}),
                    std::invalid_argument);
}

// What an LNS worker returns, whatever it found, never decides the race: a
// MIP worker's proof does, and a race without MIP workers has neither a proof
// nor a dual bound.
TEST_CASE("an LNS worker is no MIP worker to the race", "[highs][race]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    std::vector<WorkerConfig> configs = seeded_configs(2);
    configs[1].kind = mip_concurrent::WorkerKind::kLns;
    const RaceResult race = mip_concurrent::race_highs(model, configs, kUnlimited, {});
    CHECK(race.status == RaceStatus::kOptimal);
    CHECK(race.objective == Catch::Approx(kFlugplOptimum));
    REQUIRE(race.workers.size() == 2);
    CHECK(race.workers[0].kind == mip_concurrent::WorkerKind::kMip);
    CHECK(race.workers[1].kind == mip_concurrent::WorkerKind::kLns);
    CHECK_FALSE(mip_concurrent::all_mip_workers_failed(configs, race.workers));

    std::stop_source stop;
    stop.request_stop();
    const std::vector<WorkerConfig> alone(configs.begin() + 1, configs.end());
    const RaceResult lns_only = mip_concurrent::race_highs(model, alone, 60.0, stop);
    CHECK(lns_only.status != RaceStatus::kError);
    CHECK(lns_only.status != RaceStatus::kOptimal);
    CHECK(lns_only.dual_bound == -kInf);
}

namespace {

// The trace's mechanism, whatever the race found: strictly improving in the
// model's sense, times non-decreasing, ending at the reported objective, and
// empty exactly when there is no solution.
void check_trace(const RaceResult& race, ObjSense sense) {
    const double s = sense == ObjSense::kMinimize ? 1.0 : -1.0;
    if (race.solution.empty()) {
        CHECK(race.trace.empty());
        return;
    }
    REQUIRE(!race.trace.empty());
    for (std::size_t i = 1; i < race.trace.size(); ++i) {
        INFO("entry " << i);
        CHECK(s * race.trace[i].objective < s * race.trace[i - 1].objective);
        CHECK(race.trace[i].time_s >= race.trace[i - 1].time_s);
    }
    CHECK(race.trace.front().time_s >= 0.0);
    CHECK(race.trace.back().time_s <= race.run_time_s);
    // The reported objective, up to the margin (every worker's solution here
    // passes the race's check): within it, the reported solution can be the
    // last entry's found again by another worker, an ulp better in its
    // arithmetic, and the win stays with the entry's finder.
    CHECK(std::abs(race.trace.back().objective - race.objective) <=
          mip_concurrent::kImportMargin * std::max(1.0, std::abs(race.objective)));
    CHECK(race.winner == race.trace.back().worker);
    for (const mip_concurrent::Incumbent& entry : race.trace) {
        CHECK(entry.worker < race.workers.size());
    }
}

// When the race's HiGHS workers began their search: on bell5, which
// presolve does not solve, some worker did, and each that did, after the
// race's setup and before its end.  Which of the others a proof stopped
// first is the scheduler's business.
void check_search_started(const RaceResult& race) {
    bool any = false;
    for (const WorkerResult& result : race.workers) {
        if (const auto& started = result.search_started) {
            any = true;
            const double searching = std::chrono::duration<double>(*started - race.start).count();
            CHECK(searching >= race.setup_time_s);
            CHECK(searching <= race.run_time_s);
        }
    }
    CHECK(any);
}

}  // namespace

TEST_CASE("the race's incumbent trace, with and without exchange", "[highs][race]") {
    const HighsLp model = read(kBranchingModel);
    const bool exchange = GENERATE(true, false);
    INFO("exchange " << exchange);
    const RaceResult race =
        mip_concurrent::race_highs(model, seeded_configs(3), kUnlimited, {}, exchange);
    REQUIRE(!race.solution.empty());
    check_trace(race, model.sense_);
    // The user-solution query that stamps it is on with or without exchange.
    check_search_started(race);
}

TEST_CASE("heuristic workers' improvements reach the trace", "[highs][race]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    std::vector<WorkerConfig> configs = seeded_configs(3);
    configs[1].kind = mip_concurrent::WorkerKind::kLocalMip;
    configs[2].kind = mip_concurrent::WorkerKind::kFj;
    const RaceResult race = mip_concurrent::race_highs(model, configs, kUnlimited, {});
    CHECK(race.objective == Catch::Approx(kFlugplOptimum));
    check_trace(race, model.sense_);
}

TEST_CASE("a maximising race's trace rises", "[highs][race]") {
    const HighsLp model = two_integer_mip(ObjSense::kMaximize, -kInf, 1.5, 1.0);
    const RaceResult race = mip_concurrent::race_highs(model, seeded_configs(2), kUnlimited, {});
    CHECK(race.objective == Catch::Approx(1.0));
    check_trace(race, model.sense_);
}

TEST_CASE("a race without a solution has an empty trace", "[highs][race]") {
    const HighsLp model = two_integer_mip(ObjSense::kMinimize, 3.0, kInf, 1.0);
    const bool exchange = GENERATE(true, false);
    INFO("exchange " << exchange);
    const RaceResult race =
        mip_concurrent::race_highs(model, seeded_configs(2), kUnlimited, {}, exchange);
    CHECK(race.status == RaceStatus::kInfeasible);
    CHECK(race.trace.empty());
}

TEST_CASE("a race sharing bounds keeps bell5's optimum", "[highs][race][bounds]") {
    // bell5's optimal objective (MIPLIB 3).
    constexpr double kBell5Optimum = 8966406.49152;
    const HighsLp model = read(kBranchingModel);
    const auto portfolio = mip_concurrent::parse_portfolio(mip_concurrent::kDefaultPortfolio);
    REQUIRE(portfolio.has_value());
    const std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(*portfolio, 6, 0);
    REQUIRE(configs.front().dual_worker);

    const bool sharing = GENERATE(true, false);
    const mip_concurrent::BoundSharing bounds =
        sharing ? mip_concurrent::BoundSharing::kIntegers : mip_concurrent::BoundSharing::kOff;
    INFO("bound sharing " << sharing);
    // A zero relative gap, so the race proves the optimum rather than stop
    // within the default 1e-4 of it, which it reaches at an objective that
    // depends on the threads' timing.
    const RaceResult race =
        mip_concurrent::race_highs(model, configs, kUnlimited, {},
                                   /*exchange=*/true, {.relative = 0.0}, bounds);
    CHECK(race.status == RaceStatus::kOptimal);
    CHECK(race.objective == Catch::Approx(kBell5Optimum).epsilon(1e-6));
    CHECK(is_feasible(model, race.solution));
    REQUIRE(race.workers.size() == configs.size());
    CHECK(race.bound_pool.has_value() == sharing);
    // The dual worker exports, as SCIP's first concurrent solver does (#44):
    // bell5 is not solved at any seat's root, so its root runs to its end.
    // Without sharing, nobody does anything with bounds.
    if (sharing) {
        CHECK(race.workers.front().exchange.root_bounds_exported > 0);
    }
    for (const WorkerResult& result : race.workers) {
        if (!sharing) {
            CHECK(result.exchange.bounds_exported == 0);
            CHECK(result.exchange.bounds_imported == 0);
        }
    }
    if (const auto& pool = race.bound_pool; pool) {
        CHECK(pool->blocked_seconds >= 0.0);
        CHECK(pool->lock_waits <= pool->shard_locks);
    }
}

TEST_CASE("multi-threaded seats share bounds and keep bell5's optimum", "[highs][race][bounds]") {
    // #118: HiGHS seats at two threads each (its parallel tree search) beside
    // single-threaded heuristic workers, every exchange on.
    constexpr double kBell5Optimum = 8966406.49152;
    const HighsLp model = read(kBranchingModel);
    const auto portfolio = mip_concurrent::parse_portfolio(mip_concurrent::kDefaultPortfolio);
    REQUIRE(portfolio.has_value());
    std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(*portfolio, 6, 0);
    mip_concurrent::share_seat_threads(configs, 2);
    REQUIRE(configs.front().dual_worker);
    REQUIRE(configs.front().threads == 2);
    std::size_t threads = 0;
    for (const WorkerConfig& config : configs) {
        threads += config.threads;
    }
    REQUIRE(threads == 6);

    const RaceResult race = mip_concurrent::race_highs(model, configs, kUnlimited, {},
                                                       /*exchange=*/true, {.relative = 0.0},
                                                       mip_concurrent::BoundSharing::kIntegers);
    // What separates the ways a race without a limit can end unproved (#128).
    CAPTURE(to_string(race.reason), race.objective, race.dual_bound, race.gap);
    std::string ends;
    for (const WorkerResult& result : race.workers) {
        ends +=
            std::format("{}: primal {:.17g} dual {:.17g} refused {}\n", result.detail,
                        result.primal_bound, result.dual_bound, result.exchange.publish_refused);
    }
    INFO(ends);
    CHECK(race.status == RaceStatus::kOptimal);
    CHECK(race.objective == Catch::Approx(kBell5Optimum).epsilon(1e-6));
    CHECK(is_feasible(model, race.solution));
    REQUIRE(race.workers.size() == configs.size());
    double workers_cpu_s = 0.0;
    for (const WorkerResult& result : race.workers) {
        INFO(result.detail);
        CHECK(result.status != WorkerStatus::kError);
        if (!result.solution.empty()) {
            CHECK(is_feasible(model, result.solution));
        }
        workers_cpu_s += result.cpu_time_s;
    }
    CHECK(race.workers.front().exchange.root_bounds_exported > 0);
    // The race's CPU is the process's over it, so it holds every worker
    // thread's and the seats' engine threads' besides.
    CHECK(race.cpu_time_s >= workers_cpu_s);
}

TEST_CASE("a thread runs a two-thread worker, then a one-thread one", "[highs]") {
    // A multi-threaded run joins its scheduler's pool when it ends, so the
    // thread it ran on may run HiGHS at another size after it (#118).
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    WorkerConfig wide;
    wide.threads = 2;
    WorkerResult first;
    WorkerResult second;
    std::jthread([&] {
        first = mip_concurrent::run_highs_worker(model, wide, {}, kNoDeadline);
        second = mip_concurrent::run_highs_worker(model, WorkerConfig{}, {}, kNoDeadline);
    }).join();
    for (const WorkerResult* result : {&first, &second}) {
        INFO(result->detail);
        CHECK(result->status == WorkerStatus::kOptimal);
        CHECK(result->primal_bound == Catch::Approx(kFlugplOptimum));
        CHECK(is_feasible(model, result->solution));
    }
}

TEST_CASE("a race without solution exchange only records the workers' solutions", "[highs][race]") {
    // mip-concurrent #68, the paper's ablation: every worker publishes to the
    // pool, so the race still reports its best and stops on its gap, but no
    // HiGHS worker imports a solution or a cutoff, and the heuristic workers
    // restart from their own best.
    const std::string name = GENERATE("flugpl", "egout");
    INFO(name);
    const HighsLp model = read(kInstancesDir + "/" + name + ".mps");
    std::vector<WorkerConfig> configs = seeded_configs(3);
    configs.push_back(
        {.name = "local-mip", .kind = mip_concurrent::WorkerKind::kLocalMip, .seed = 3});
    configs.push_back({.name = "fj", .kind = mip_concurrent::WorkerKind::kFj, .seed = 4});
    for (WorkerConfig& config : configs) {
        config.reads_pool = false;
    }
    const RaceResult race = mip_concurrent::race_highs(model, configs, 30.0, {});
    CHECK(race.status == RaceStatus::kOptimal);
    CHECK(is_feasible(model, race.solution));
    CHECK_FALSE(race.trace.empty());
    for (const WorkerResult& result : race.workers) {
        INFO(result.detail);
        CHECK(result.exchange.imported == 0);
        CHECK(result.exchange.import_rejected == 0);
        CHECK(result.exchange.cutoffs == 0);
        CHECK(result.exchange.polls == 0);
        CHECK(result.exchange.pool_read_s == 0.0);
    }
}

TEST_CASE("a race without exchange shares no bounds", "[highs][race][bounds]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const RaceResult race =
        mip_concurrent::race_highs(model, seeded_configs(2), kUnlimited, {},
                                   /*exchange=*/false, {}, mip_concurrent::BoundSharing::kIntegers);
    CHECK(race.status == RaceStatus::kOptimal);
    CHECK_FALSE(race.bound_pool.has_value());
}
