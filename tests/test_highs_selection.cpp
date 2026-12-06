// Child and node selection (#53): this repository's HiGHS patch exposes the
// top-level search's child rule (mip_child_selection) and how often the node
// queue hands out its best-bound node (mip_best_bound_interval).  HiGHS's
// search is deterministic under a fixed seed on one thread, so a changed
// order shows as a changed node count, and an option at HiGHS's own choice
// as the same count.  Every run must still prove the optimum.

#include "Highs.h"
#include "highs_portfolio.h"
#include "highs_run.h"
#include "highs_worker.h"
#include "instances.h"
#include "portfolio.h"
#include "race.h"

#include <algorithm>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using mip_concurrent::WorkerConfig;
using mip_concurrent::WorkerKind;

namespace {

const std::string kInstancesDir = kInstancesPath;

// MIPLIB 3's optimum of bell5.
constexpr double kBell5Optimum = 8966406.49;

struct Solve {
    bool options_set = true;
    HighsModelStatus status = HighsModelStatus::kNotset;
    double objective = 0.0;
    std::int64_t nodes = 0;
};

// One plain single-threaded run of bell5 under `options`, on a thread of its
// own, as `run_highs_worker` requires; asserted after the join, since a
// failed assertion thrown on that thread would terminate the run.
Solve solve_bell5(const std::vector<std::pair<std::string, HighsInt>>& options) {
    Solve solve;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        highs.setOptionValue("threads", HighsInt{1});
        highs.setOptionValue("random_seed", HighsInt{0});
        solve.options_set = mip_concurrent::cpu_long_lived(highs).has_value();
        for (const auto& [name, value] : options) {
            solve.options_set =
                solve.options_set && highs.setOptionValue(name, value) == HighsStatus::kOk;
        }
        if (!solve.options_set ||
            highs.readModel(kInstancesDir + "/bell5.mps") == HighsStatus::kError ||
            highs.run() == HighsStatus::kError) {
            return;
        }
        solve.status = highs.getModelStatus();
        solve.objective = highs.getInfo().objective_function_value;
        solve.nodes = highs.getInfo().mip_node_count;
    }).join();
    REQUIRE(solve.options_set);
    REQUIRE(solve.status == HighsModelStatus::kOptimal);
    CHECK(solve.objective == Catch::Approx(kBell5Optimum).epsilon(1e-6));
    return solve;
}

}  // namespace

TEST_CASE("mip_child_selection changes the top-level child order", "[highs][selection]") {
    const Solve upstream = solve_bell5({});
    // 2 is the root-solution rule, HiGHS's own at the top level: the same
    // search, which pins the option's numbering to the enum's.
    CHECK(solve_bell5({{"mip_child_selection", 2}}).nodes == upstream.nodes);
    CHECK(solve_bell5({{"mip_child_selection", 1}}).nodes != upstream.nodes);
}

TEST_CASE("mip_best_bound_interval changes the node order", "[highs][selection]") {
    // 1, a best-bound node at every leaf: on HiGHS v1.16.1 bell5's search
    // never reaches the default interval of 10, so 0 runs its same search.
    const Solve upstream = solve_bell5({});
    CHECK(solve_bell5({{"mip_best_bound_interval", 1}}).nodes != upstream.nodes);
}

TEST_CASE("use_dfs_seats sets the selection options on its seats only", "[highs][selection]") {
    auto portfolio = mip_concurrent::parse_portfolio(mip_concurrent::kDefaultPortfolio);
    REQUIRE(portfolio.has_value());
    // Two cycles, so the copies of a cycled seat are covered too.
    const std::size_t threads = 2 * portfolio->seats.size();
    const std::vector<WorkerConfig> before = mip_concurrent::assign_seats(*portfolio, threads, 0);
    std::vector<WorkerConfig> configs = before;
    mip_concurrent::use_dfs_seats(configs);
    std::size_t changed = 0;
    for (std::size_t i = 0; i < configs.size(); ++i) {
        INFO(configs[i].name);
        const auto* const seat = std::ranges::find(mip_concurrent::kDfsSeats, configs[i].name,
                                                   &mip_concurrent::DfsSeat::name);
        if (seat == mip_concurrent::kDfsSeats.end()) {
            CHECK(configs[i].options.size() == before[i].options.size());
            continue;
        }
        ++changed;
        REQUIRE(configs[i].kind == WorkerKind::kMip);
        REQUIRE(configs[i].options.size() == before[i].options.size() + 2);
        const auto& child = configs[i].options[configs[i].options.size() - 2];
        const auto& interval = configs[i].options.back();
        CHECK(child.name == "mip_child_selection");
        CHECK(child.value == seat->child_selection);
        CHECK(interval.name == "mip_best_bound_interval");
        CHECK(interval.value == "0");
        CHECK(mip_concurrent::check_options(configs[i].options).has_value());
    }
    // Every seat it names is in the built-in portfolio, once per cycle.
    CHECK(changed == 2 * mip_concurrent::kDfsSeats.size());
}
