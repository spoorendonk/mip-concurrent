// The built-in portfolio against the linked HiGHS: every seat's options exist
// and take their values, the mip-heuristics chain runs in three seats only,
// and eight workers on the eight seats each solve a bundled model.

#include "feasibility.h"
#include "Highs.h"
#include "highs_portfolio.h"
#include "highs_worker.h"
#include "instances.h"
#include "portfolio.h"
#include "race.h"

#include <algorithm>
#include <array>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using mip_concurrent::OptionSetting;
using mip_concurrent::Portfolio;
using mip_concurrent::WorkerConfig;
using mip_concurrent::WorkerResult;
using mip_concurrent::WorkerStatus;

namespace {

const std::string kInstancesDir = kInstancesPath;

// flugpl's optimal objective (MIPLIB 3).
constexpr double kFlugplOptimum = 1201500.0;

// The mip-heuristics presolve chain's effort options that ship above zero.
constexpr std::array<std::string_view, 3> kChainEfforts = {
    "mip_heuristic_fj_effort", "mip_heuristic_fpr_effort", "mip_heuristic_local_mip_effort"};

Portfolio built_in() {
    auto portfolio = mip_concurrent::parse_portfolio(mip_concurrent::kDefaultPortfolio);
    REQUIRE(portfolio.has_value());
    return *portfolio;
}

// A seat runs the chain unless it sets every chain effort to 0.
bool runs_chain(const WorkerConfig& seat) {
    return !std::ranges::all_of(kChainEfforts, [&](std::string_view effort) {
        return std::ranges::any_of(seat.options, [&](const OptionSetting& option) {
            return option.name == effort && option.value == "0";
        });
    });
}

}  // namespace

TEST_CASE("the built-in portfolio's eight seats are valid HiGHS options", "[portfolio][highs]") {
    const Portfolio portfolio = built_in();
    // FJ and LocalMIP at every seat's roots (#66).
    REQUIRE(portfolio.common.size() == 1);
    CHECK(portfolio.common[0].name == "mip_local_search_freq");
    CHECK(portfolio.common[0].value == "0");
    CHECK(mip_concurrent::check_options(portfolio.common).has_value());
    std::vector<std::string> names;
    for (const WorkerConfig& seat : portfolio.seats) {
        INFO(seat.name);
        names.push_back(seat.name);
        const auto checked = mip_concurrent::check_options(seat.options);
        INFO((checked ? std::string() : checked.error()));
        CHECK(checked.has_value());
    }
    CHECK(names == std::vector<std::string>{"default", "feasibility", "no-presolve", "default-2",
                                            "light-separation", "feasibility-2", "heuristic-heavy",
                                            "fast-branching"});
}

TEST_CASE("the built-in seats set exactly their documented options", "[portfolio][highs]") {
    using Options = std::vector<std::pair<std::string, std::string>>;
    const Options chain_off = {{"mip_heuristic_fj_effort", "0"},
                               {"mip_heuristic_fpr_effort", "0"},
                               {"mip_heuristic_local_mip_effort", "0"}};
    const auto with_chain_off = [&](Options options) {
        options.insert(options.end(), chain_off.begin(), chain_off.end());
        return options;
    };
    const Options feasibility = {{"mip_heuristic_effort", "0.2"},
                                 {"mip_allow_cut_separation_at_nodes", "false"},
                                 {"mip_pscost_minreliable", "0"},
                                 {"mip_local_search_freq", "20"}};
    const std::vector<std::pair<std::string, Options>> expected = {
        {"default", {}},
        {"feasibility", feasibility},
        {"no-presolve", with_chain_off({{"presolve", "off"}})},
        {"default-2", chain_off},
        {"light-separation", with_chain_off({{"mip_allow_cut_separation_at_nodes", "false"},
                                             {"presolve_rule_off", "114688"},
                                             {"mip_allow_restart", "false"}})},
        {"feasibility-2", feasibility},
        {"heuristic-heavy", with_chain_off({{"mip_heuristic_effort", "0.5"},
                                            {"mip_heuristic_run_zi_round", "true"},
                                            {"mip_heuristic_run_shifting", "true"}})},
        {"fast-branching",
         with_chain_off({{"mip_pscost_minreliable", "0"}, {"mip_detect_symmetry", "false"}})},
    };
    const Portfolio portfolio = built_in();
    REQUIRE(portfolio.seats.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const WorkerConfig& seat = portfolio.seats[i];
        INFO(seat.name);
        CHECK(seat.name == expected[i].first);
        CHECK(std::cmp_equal(seat.seed, i));
        Options actual;
        actual.reserve(seat.options.size());
        for (const OptionSetting& option : seat.options) {
            actual.emplace_back(option.name, option.value);
        }
        CHECK(actual == expected[i].second);
    }
}

TEST_CASE("the built-in portfolio runs the chain in three seats", "[portfolio][highs]") {
    std::vector<std::string> chain;
    for (const WorkerConfig& seat : built_in().seats) {
        if (runs_chain(seat)) {
            chain.push_back(seat.name);
        }
    }
    CHECK(chain == std::vector<std::string>{"default", "feasibility", "feasibility-2"});
    // The first seat is the single-thread baseline: HiGHS's defaults.
    CHECK(built_in().seats.front().options.empty());
}

TEST_CASE("eight workers on the built-in seats race flugpl to optimality",
          "[portfolio][highs][race]") {
    const auto model = mip_concurrent::read_model(kInstancesDir + "/flugpl.mps");
    REQUIRE(model.has_value());
    const std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(built_in(), 8, 0);
    const mip_concurrent::RaceResult race =
        mip_concurrent::race_highs(*model, configs, std::numeric_limits<double>::infinity(), {});
    CHECK(race.status == mip_concurrent::RaceStatus::kOptimal);
    CHECK(race.objective == Catch::Approx(kFlugplOptimum));
    const std::vector<WorkerResult>& results = race.workers;
    REQUIRE(results.size() == 8);
    // Every seat runs: each proved the optimum or was stopped by a proof.
    for (std::size_t i = 0; i < results.size(); ++i) {
        INFO(configs[i].name << ": " << results[i].detail);
        CHECK((results[i].status == WorkerStatus::kOptimal ||
               results[i].status == WorkerStatus::kStopped));
        if (!results[i].solution.empty()) {
            CHECK(is_feasible(*model, results[i].solution));
        }
    }
}

TEST_CASE("check_portfolio checks every seat, not only the first K", "[portfolio][highs]") {
    CHECK(mip_concurrent::check_portfolio(built_in()).has_value());

    const auto check = [](std::string_view text) {
        const auto portfolio = mip_concurrent::parse_portfolio(text);
        REQUIRE(portfolio.has_value());
        const auto checked = mip_concurrent::check_portfolio(*portfolio);
        INFO((checked ? std::string() : checked.error()));
        return checked.has_value();
    };
    CHECK(check("mip_heuristic_effort = 0.1\n[a]\n[b]\npresolve = off\n"));
    // A refused option in the last seat, and an unknown one in the second:
    // a race of K = 1 would take neither seat.
    CHECK_FALSE(check("[a]\n[b]\n[c]\nthreads = 4\n"));
    CHECK_FALSE(check("[a]\n[b]\nno_such_option = 1\n"));
    // The race's gaps and a pruning bound, which would fake a proof.
    CHECK_FALSE(check("[a]\nmip_rel_gap = 0.1\n"));
    CHECK_FALSE(check("[a]\nobjective_bound = 0\n"));
    CHECK_FALSE(check("[a]\nsolve_relaxation = true\n"));
    CHECK_FALSE(check("[a]\nuser_objective_scale = 2\n"));
    CHECK_FALSE(check("[a]\nuser_bound_scale = 2\n"));
    // Options that change the model HiGHS solves.
    CHECK_FALSE(check("[a]\ninfinite_cost = 1e10\n"));
    CHECK_FALSE(check("[a]\ninfinite_bound = 1e10\n"));
    CHECK_FALSE(check("[a]\nsmall_matrix_value = 1e-3\n"));
    CHECK_FALSE(check("[a]\nlarge_matrix_value = 1e6\n"));
    // A refused common option, which every seat runs with.
    CHECK_FALSE(check("solution_file = x.sol\n[a]\n"));
    // A portfolio without seats.
    CHECK_FALSE(check("threads = 4\n"));
    CHECK(check("presolve = off\n"));
}
