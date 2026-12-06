// The built-in portfolio against the linked HiGHS: every seat's options exist
// and take their values, the first 10, 16 and 24 entries are #67's plan, the
// mip-heuristics chain runs in the default and feasibility seats only, and
// eight workers on the first eight entries each solve a bundled model.

#include "feasibility.h"
#include "Highs.h"
#include "highs_portfolio.h"
#include "highs_run.h"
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
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using mip_concurrent::OptionSetting;
using mip_concurrent::Portfolio;
using mip_concurrent::WorkerConfig;
using mip_concurrent::WorkerKind;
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

TEST_CASE("the built-in portfolio's seats are valid HiGHS options", "[portfolio][highs]") {
    const Portfolio portfolio = built_in();
    // FJ and LocalMIP at every seat's roots (#66).
    REQUIRE(portfolio.common.size() == 1);
    CHECK(portfolio.common[0].name == "mip_local_search_freq");
    CHECK(portfolio.common[0].value == "0");
    CHECK(mip_concurrent::check_options(portfolio.common).has_value());
    for (const WorkerConfig& seat : portfolio.seats) {
        INFO(seat.name);
        const auto checked = mip_concurrent::check_options(seat.options);
        INFO((checked ? std::string() : checked.error()));
        CHECK(checked.has_value());
        if (seat.kind != WorkerKind::kMip) {
            CHECK(seat.options.empty());
        }
    }
}

namespace {

std::string_view kind_name(WorkerKind kind) {
    switch (kind) {
        case WorkerKind::kMip:
            return "highs";
        case WorkerKind::kLns:
            return "lns";
        case WorkerKind::kLocalMip:
            return "local-mip";
        case WorkerKind::kFj:
            return "fj";
    }
    return "?";
}

// The first `threads` entries of the built-in list, as "name/kind".
std::vector<std::string> first_entries(std::size_t threads) {
    std::vector<std::string> entries;
    for (const WorkerConfig& config : mip_concurrent::assign_seats(built_in(), threads, 0)) {
        entries.push_back(config.name + "/" + std::string(kind_name(config.kind)));
    }
    return entries;
}

// The confirmed plan of mip-concurrent #67, by thread count.
const std::vector<std::string> kPaperTen = {"default/highs",       "light-separation/highs",
                                            "feasibility/highs",   "feasibility-2/highs",
                                            "no-presolve/highs",   "periodic-fj/highs",
                                            "periodic-ls/highs",   "heuristic-heavy/highs",
                                            "local-mip/local-mip", "lns/lns"};
const std::vector<std::string> kScipSix = {
    "fast-branching/highs",   "default-2/highs", "lns-improver/highs",
    "heavy-separation/highs", "lns-2/lns",       "local-mip-2/local-mip"};
const std::vector<std::string> kCopiesEight = {
    "default-3/highs",         "feasibility-3/highs",
    "no-presolve-2/highs",     "light-separation-2/highs",
    "periodic-fj-2/highs",     "periodic-ls-2/highs",
    "heuristic-heavy-2/highs", "lns-3/lns"};

}  // namespace

TEST_CASE("10 threads: the paper's eight seats, ReXiLS and ReXiLNS", "[portfolio][highs]") {
    CHECK(first_entries(10) == kPaperTen);
}

TEST_CASE("16 threads add SCIP's extra seats, a second LNS and LocalMIP", "[portfolio][highs]") {
    std::vector<std::string> expected = kPaperTen;
    expected.insert(expected.end(), kScipSix.begin(), kScipSix.end());
    CHECK(first_entries(16) == expected);
}

TEST_CASE("24 threads add copies of the paper's seats and a third LNS", "[portfolio][highs]") {
    std::vector<std::string> expected = kPaperTen;
    expected.insert(expected.end(), kScipSix.begin(), kScipSix.end());
    expected.insert(expected.end(), kCopiesEight.begin(), kCopiesEight.end());
    CHECK(first_entries(24) == expected);
    CHECK(built_in().seats.size() == 24);
    // Past the list, the cycle starts again with the default seat.
    CHECK(first_entries(25).back() == "default/highs");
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
    const Options light_separation = with_chain_off({{"mip_allow_cut_separation_at_nodes", "false"},
                                                     {"presolve_rule_off", "114688"},
                                                     {"mip_allow_restart", "false"}});
    const Options no_presolve = with_chain_off({{"presolve", "off"}});
    const Options periodic = with_chain_off({{"mip_local_search_freq", "20"}});
    const Options heuristic_heavy = with_chain_off({{"mip_heuristic_effort", "0.5"},
                                                    {"mip_heuristic_run_zi_round", "true"},
                                                    {"mip_heuristic_run_shifting", "true"}});
    using mip_concurrent::TreeLocalSearch;
    struct Seat {
        std::string name;
        Options options;
        TreeLocalSearch tree = TreeLocalSearch::kBoth;
    };
    const std::vector<Seat> expected = {
        {"default", {}},
        {"light-separation", light_separation},
        {"feasibility", feasibility},
        {"feasibility-2", feasibility},
        {"no-presolve", no_presolve},
        {"periodic-fj", periodic, TreeLocalSearch::kFj},
        {"periodic-ls", periodic, TreeLocalSearch::kLocalMip},
        {"heuristic-heavy", heuristic_heavy},
        {"local-mip", {}},
        {"lns", {}},
        {"fast-branching",
         with_chain_off({{"mip_pscost_minreliable", "0"}, {"mip_detect_symmetry", "false"}})},
        {"default-2", chain_off},
        {"lns-improver", with_chain_off({{"mip_heuristic_effort", "0.25"},
                                         {"mip_allow_cut_separation_at_nodes", "false"}})},
        {"heavy-separation", with_chain_off({{"mip_pscost_minreliable", "16"},
                                             {"mip_lp_age_limit", "20"},
                                             {"mip_pool_age_limit", "60"},
                                             {"mip_pool_soft_limit", "20000"}})},
        {"lns-2", {}},
        {"local-mip-2", {}},
        {"default-3", {}},
        {"feasibility-3", feasibility},
        {"no-presolve-2", no_presolve},
        {"light-separation-2", light_separation},
        {"periodic-fj-2", periodic, TreeLocalSearch::kFj},
        {"periodic-ls-2", periodic, TreeLocalSearch::kLocalMip},
        {"heuristic-heavy-2", heuristic_heavy},
        {"lns-3", {}},
    };
    const Portfolio portfolio = built_in();
    REQUIRE(portfolio.seats.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const WorkerConfig& seat = portfolio.seats[i];
        INFO(seat.name);
        CHECK(seat.name == expected[i].name);
        CHECK(std::cmp_equal(seat.seed, i));
        CHECK(seat.tree_local_search == expected[i].tree);
        Options actual;
        actual.reserve(seat.options.size());
        for (const OptionSetting& option : seat.options) {
            actual.emplace_back(option.name, option.value);
        }
        CHECK(actual == expected[i].options);
    }
}

TEST_CASE("the built-in portfolio runs the chain in the default and feasibility seats",
          "[portfolio][highs]") {
    std::vector<std::string> chain;
    for (const WorkerConfig& seat : built_in().seats) {
        if (seat.kind == WorkerKind::kMip && runs_chain(seat)) {
            chain.push_back(seat.name);
        }
    }
    CHECK(chain == std::vector<std::string>{"default", "feasibility", "feasibility-2", "default-3",
                                            "feasibility-3"});
    // The first seat is the single-thread baseline: HiGHS's defaults.
    CHECK(built_in().seats.front().options.empty());
}

TEST_CASE("eight workers on the built-in list's first entries race flugpl to optimality",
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

TEST_CASE("confine_gpu_arm leaves the long-lived GPU arm to the first MIP worker",
          "[highs][portfolio]") {
    std::vector<WorkerConfig> configs(5);
    configs[0].kind = WorkerKind::kLocalMip;
    configs[2].options.push_back({.name = "mip_heuristic_fj_gpu", .value = "true"});
    configs[3].kind = WorkerKind::kLns;
    mip_concurrent::confine_gpu_arm(configs);
    CHECK(configs[0].options.empty());
    CHECK(configs[3].options.empty());
    // A worker's long-lived switch, slot threads and GPU race, as its options
    // leave them in the linked HiGHS, from the CPU defaults every worker
    // starts from (`cpu_long_lived`), or from the build's with `build`.
    const auto arm = [](std::span<const OptionSetting> options, bool build = false) {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        if (!build) {
            mip_concurrent::cpu_long_lived(highs).value();
        }
        for (const OptionSetting& option : options) {
            REQUIRE(highs.setOptionValue(option.name, option.value) == HighsStatus::kOk);
        }
        bool long_lived = false;
        HighsInt threads = -1;
        bool fj_gpu = false;
        REQUIRE(highs.getOptionValue("mip_heuristic_long_lived", long_lived) == HighsStatus::kOk);
        REQUIRE(highs.getOptionValue("mip_heuristic_long_lived_threads", threads) ==
                HighsStatus::kOk);
        REQUIRE(highs.getOptionValue("mip_heuristic_fj_gpu", fj_gpu) == HighsStatus::kOk);
        return std::tuple{long_lived, threads, fj_gpu};
    };
    const auto defaults = arm({}, true);
    // The first MIP worker keeps the build's defaults, less the CPU threads.
    CHECK(arm(configs[1].options) ==
          std::tuple{std::get<0>(defaults), HighsInt{0}, std::get<2>(defaults)});
    // Every other one runs none of it, unless its own options say otherwise.
    CHECK(arm(configs[4].options) == std::tuple{false, HighsInt{0}, false});
    CHECK(arm(configs[2].options) == std::tuple{false, HighsInt{0}, true});
    CHECK(configs[4].options.empty());
    const bool gpu = heuristics::long_lived_gpu_default();
    CHECK(configs[1].options.size() == (gpu ? 2U : 0U));
    CHECK(mip_concurrent::check_options(configs[1].options).has_value());
    // The first MIP worker's own setting wins over what it is given.
    std::vector<WorkerConfig> own(2);
    own[0].options.push_back({.name = "mip_heuristic_fj_gpu", .value = "false"});
    mip_concurrent::confine_gpu_arm(own);
    CHECK(own[0].options.size() == (gpu ? 3U : 1U));
    CHECK(arm(own[0].options) == std::tuple{std::get<0>(defaults), HighsInt{0}, false});
    CHECK(own[1].options.empty());
}
