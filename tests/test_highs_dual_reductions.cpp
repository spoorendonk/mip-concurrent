// Dual reductions confined to one worker (#26): HiGHS's dual presolve rules,
// switchable through this repository's patch, fire with their bits clear and
// not with them set; `confine_dual_reductions` sets them, keeping a seat's
// own bits, in every MIP worker but the dual worker.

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
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstddef>
#include <ranges>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using mip_concurrent::kDualPresolveRules;
using mip_concurrent::OptionSetting;
using mip_concurrent::WorkerConfig;
using mip_concurrent::WorkerKind;

namespace {

const std::string kInstancesDir = kInstancesPath;

constexpr int rule_bit(PresolveRuleType rule) {
    return 1 << rule;
}

struct Presolved {
    HighsInt cols = 0;
    HighsInt rows = 0;
    HighsPresolveStatus status = HighsPresolveStatus::kNotPresolved;
    HighsPresolveLog log;
};

// HiGHS's presolve of `model` (its MIP presolve for a MIP) with the rules of
// `rule_off` switched off.
Presolved run_presolve(const HighsLp& model, int rule_off) {
    Highs highs;
    highs.setOptionValue("output_flag", false);
    REQUIRE(highs.setOptionValue("presolve_rule_off", rule_off) == HighsStatus::kOk);
    highs.setOptionValue("presolve_rule_logging", true);
    REQUIRE(highs.passModel(model) == HighsStatus::kOk);
    REQUIRE(highs.presolve() != HighsStatus::kError);
    return {.cols = highs.getPresolvedLp().num_col_,
            .rows = highs.getPresolvedLp().num_row_,
            .status = highs.getModelPresolveStatus(),
            .log = highs.getPresolveLog()};
}

// A minimisation over binary columns, `columns[j]` holding column j's
// coefficient in every row.
HighsLp binary_mip(const std::vector<double>& cost, const std::vector<double>& row_lower,
                   const std::vector<double>& row_upper,
                   const std::vector<std::vector<double>>& columns) {
    HighsLp model;
    model.num_col_ = static_cast<HighsInt>(cost.size());
    model.num_row_ = static_cast<HighsInt>(row_lower.size());
    model.col_cost_ = cost;
    model.col_lower_.assign(cost.size(), 0.0);
    model.col_upper_.assign(cost.size(), 1.0);
    model.row_lower_ = row_lower;
    model.row_upper_ = row_upper;
    model.a_matrix_.format_ = MatrixFormat::kColwise;
    model.a_matrix_.num_col_ = model.num_col_;
    model.a_matrix_.num_row_ = model.num_row_;
    model.a_matrix_.start_ = {0};
    for (const std::vector<double>& column : columns) {
        for (HighsInt row = 0; row < model.num_row_; ++row) {
            if (column[row] != 0.0) {
                model.a_matrix_.index_.push_back(row);
                model.a_matrix_.value_.push_back(column[row]);
            }
        }
        model.a_matrix_.start_.push_back(static_cast<HighsInt>(model.a_matrix_.index_.size()));
    }
    model.integrality_.assign(cost.size(), HighsVarType::kInteger);
    return model;
}

// x + y + z >= 1 and x + y + w <= 2, every cost 1.  No primal argument
// removes a column; w, in the second row only with a positive cost, is
// dominated (its reduced cost is positive in every dual solution) and dual
// fixing fixes it at 0, which leaves the second row redundant.
HighsLp singleton_dominated() {
    return binary_mip({1, 1, 1, 1}, {1, -kHighsInf}, {kHighsInf, 2},
                      {{1, 1}, {1, 1}, {1, 0}, {0, 1}});
}

// x + y + z >= 1 and x + y - z <= 1 with costs 1, 2, 1: x dominates y, the
// same column at a lower cost.
HighsLp pairwise_dominated() {
    return binary_mip({1, 2, 1}, {1, -kHighsInf}, {kHighsInf, 1}, {{1, 1}, {1, 1}, {1, -1}});
}

// The last value `name` takes in `options`; empty if it is not set.
std::string last_value(const std::vector<OptionSetting>& options, std::string_view name) {
    std::string value;
    for (const OptionSetting& option : options) {
        if (option.name == name) {
            value = option.value;
        }
    }
    return value;
}

std::vector<WorkerConfig> built_in_race(std::size_t workers, std::size_t lns) {
    auto portfolio = mip_concurrent::parse_portfolio(mip_concurrent::kDefaultPortfolio);
    REQUIRE(portfolio.has_value());
    std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(*portfolio, workers, 0);
    mip_concurrent::add_lns_workers(configs, lns);
    mip_concurrent::add_heuristic_workers(configs, 1, 1, 0);
    return configs;
}

}  // namespace

TEST_CASE("the dual rule mask is HiGHS's dual presolve rules, all switchable",
          "[highs][presolve]") {
    CHECK(kDualPresolveRules ==
          (rule_bit(kPresolveRuleDominatedCol) | rule_bit(kPresolveRuleForcingCol) |
           rule_bit(kPresolveRuleDependentFreeCols) | rule_bit(kPresolveRuleParallelRowsAndCols) |
           rule_bit(kPresolveRuleDualFixing) | rule_bit(kPresolveRuleColStuffing)));
    CHECK(kPresolveRuleDominatedCol >= kPresolveRuleFirstAllowOff);
    // The patch moves no rule: the light-separation seat's 114688 is still
    // sparsify, probing and enumeration.
    CHECK(rule_bit(kPresolveRuleSparsify) + rule_bit(kPresolveRuleProbing) +
              rule_bit(kPresolveRuleEnumeration) ==
          114688);
}

TEST_CASE("switched off, the dual presolve rules reduce nothing", "[highs][presolve]") {
    SECTION("a dominated singleton column") {
        const HighsLp model = singleton_dominated();
        CHECK(run_presolve(model, 0).cols < model.num_col_);
        const Presolved off = run_presolve(model, kDualPresolveRules);
        CHECK(off.status == HighsPresolveStatus::kNotReduced);
        CHECK(off.cols == model.num_col_);
        CHECK(off.rows == model.num_row_);
        // Each of the two upstream-ungated rules fixes it on its own.
        CHECK(run_presolve(model, kDualPresolveRules & ~rule_bit(kPresolveRuleDominatedCol)).cols <
              model.num_col_);
        CHECK(run_presolve(model, kDualPresolveRules & ~rule_bit(kPresolveRuleDualFixing)).cols <
              model.num_col_);
    }
    SECTION("a column dominated by another") {
        const HighsLp model = pairwise_dominated();
        CHECK(run_presolve(model, 0).cols < model.num_col_);
        const Presolved off = run_presolve(model, kDualPresolveRules);
        CHECK(off.status == HighsPresolveStatus::kNotReduced);
        CHECK(off.cols == model.num_col_);
        CHECK(run_presolve(model, kDualPresolveRules & ~rule_bit(kPresolveRuleDominatedCol)).cols <
              model.num_col_);
    }
}

TEST_CASE("switched off, no dual presolve rule is logged on bundled LPs", "[highs][presolve]") {
    // HiGHS logs presolve rules for LPs only, and logs neither dual fixing
    // nor column stuffing (they log as fixed columns): this covers the other
    // four dual rules, the MIP test above the rest.
    constexpr std::array kLogged = {kPresolveRuleDominatedCol, kPresolveRuleForcingCol,
                                    kPresolveRuleDependentFreeCols,
                                    kPresolveRuleParallelRowsAndCols};
    HighsInt fired = 0;
    for (const std::string_view name : {"afiro", "adlittle", "25fv47", "e226"}) {
        INFO(name);
        Highs reader;
        reader.setOptionValue("output_flag", false);
        REQUIRE(reader.readModel(kInstancesDir + "/" + std::string(name) + ".mps") ==
                HighsStatus::kOk);
        const Presolved on = run_presolve(reader.getLp(), 0);
        const Presolved off = run_presolve(reader.getLp(), kDualPresolveRules);
        for (const PresolveRuleType rule : kLogged) {
            fired += on.log.rule[rule].call;
            CHECK(off.log.rule[rule].call == 0);
        }
    }
    // The instances exercise the rules: the check above is not vacuous.
    CHECK(fired > 0);
}

TEST_CASE("only the first worker is the dual worker", "[portfolio][highs]") {
    for (std::size_t workers = 1; workers <= 10; ++workers) {
        for (const std::size_t lns : {std::size_t{0}, std::size_t{1}, workers}) {
            INFO("workers " << workers << ", lns " << lns);
            const std::vector<WorkerConfig> configs = built_in_race(workers, lns);
            const auto dual = std::ranges::count_if(configs, &WorkerConfig::dual_worker);
            if (lns < workers) {
                CHECK(dual == 1);
                CHECK(configs.front().dual_worker);
                CHECK(configs.front().kind == WorkerKind::kMip);
                CHECK(configs.front().name == "default");
            } else {
                CHECK(dual == 0);
            }
        }
    }
}

TEST_CASE("confined workers keep their own presolve rules off and lose symmetry",
          "[portfolio][highs]") {
    std::vector<WorkerConfig> configs = built_in_race(8, 1);
    const std::vector<WorkerConfig> seats = configs;
    mip_concurrent::confine_dual_reductions(configs, mip_concurrent::DualConfinement::kAll);
    REQUIRE(configs.size() == seats.size());
    std::size_t confined = 0;
    for (std::size_t i = 0; i < configs.size(); ++i) {
        INFO(configs[i].name);
        CHECK(mip_concurrent::check_options(configs[i].options).has_value());
        if (configs[i].kind != WorkerKind::kMip || configs[i].dual_worker) {
            CHECK(configs[i].options.size() == seats[i].options.size());
            continue;
        }
        ++confined;
        const std::string own = last_value(seats[i].options, "presolve_rule_off");
        const int expected = (own.empty() ? 0 : std::stoi(own)) | kDualPresolveRules;
        CHECK(last_value(configs[i].options, "presolve_rule_off") == std::to_string(expected));
        CHECK(last_value(configs[i].options, "mip_detect_symmetry") == "false");
        if (configs[i].name == "light-separation") {
            CHECK(expected == (114688 | kDualPresolveRules));
        }
    }
    // Seven seats are MIP workers and one of them the dual worker.
    CHECK(confined == 6);

    // The value a seat runs with is its last, and a common one counts too.
    std::vector<WorkerConfig> twice(2);
    twice[1].options = {{"presolve_rule_off", "1"}, {"presolve_rule_off", "4"}};
    mip_concurrent::confine_dual_reductions(twice, mip_concurrent::DualConfinement::kAll);
    CHECK(twice[0].options.size() == 2);
    CHECK(last_value(twice[1].options, "presolve_rule_off") ==
          std::to_string(4 | kDualPresolveRules));
}

TEST_CASE("a confined worker solves bundled MIPs to their optimum", "[highs][presolve]") {
    const auto [name, optimum] = GENERATE(table<std::string, double>({
        {"flugpl", 1201500.0},
        {"egout", 568.1007},
        {"bell5", 8966406.49},
    }));
    INFO(name);
    const auto model = mip_concurrent::read_model(kInstancesDir + "/" + name + ".mps");
    REQUIRE(model.has_value());
    std::vector<WorkerConfig> configs(2);
    mip_concurrent::confine_dual_reductions(configs, mip_concurrent::DualConfinement::kAll);
    // On a fresh thread: this one may have run HiGHS at another `threads`.
    mip_concurrent::WorkerResult result;
    std::jthread([&] {
        result = mip_concurrent::run_highs_worker(*model, configs[1], std::stop_token{},
                                                  std::chrono::steady_clock::time_point::max());
    }).join();
    INFO(result.detail);
    CHECK(result.status == mip_concurrent::WorkerStatus::kOptimal);
    CHECK(result.primal_bound == Catch::Approx(optimum).epsilon(1e-6));
}
