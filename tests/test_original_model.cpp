// The publisher-side check and the HiGHS adapter's conversion.  The check is
// exercised on hand-made models whose answers are known exactly; the
// conversion on a HighsLp built here and on a bundled instance.

#include "Highs.h"
#include "highs_original_model.h"
#include "instances.h"
#include "original_model.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

namespace {

using Catch::Matchers::WithinAbs;
using mip_concurrent::OriginalModel;
using mip_concurrent::to_original_model;

const std::string kInstancesDir = kInstancesPath;
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// min 2x + 3y + 1  s.t.  1 <= x + y <= 4,  x in [0, 3] integer,  y in [0, 2].
OriginalModel small_model() {
    return {.num_col = 2,
            .num_row = 1,
            .sense = OriginalModel::Sense::kMinimize,
            .offset = 1.0,
            .col_cost = {2.0, 3.0},
            .col_lower = {0.0, 0.0},
            .col_upper = {3.0, 2.0},
            .row_lower = {1.0},
            .row_upper = {4.0},
            .row_start = {0, 2},
            .col_index = {0, 1},
            .value = {1.0, 1.0},
            .is_integer = {true, false},
            .feasibility_tolerance = 1e-6};
}

}  // namespace

TEST_CASE("the check accepts a feasible vector and returns its objective", "[model]") {
    const OriginalModel model = small_model();
    REQUIRE(model.is_consistent());
    // NaN, and so a failed match, when the check refuses the vector.
    const double objective = model.checked_objective(std::vector<double>{1.0, 0.5}).value_or(kNaN);
    REQUIRE_THAT(objective, WithinAbs(1.0 + 2.0 + 1.5, 1e-12));
    // Violations within the tolerance are feasible, as in HiGHS.
    REQUIRE(model.checked_objective(std::vector<double>{3.0 + 5e-7, 0.0}).has_value());
    REQUIRE(model.checked_objective(std::vector<double>{1.0 - 5e-7, 0.0}).has_value());
}

TEST_CASE("the check rejects each kind of violation", "[model]") {
    const OriginalModel model = small_model();
    SECTION("column bound") {
        REQUIRE_FALSE(model.checked_objective(std::vector<double>{4.0, 0.0}));
        REQUIRE_FALSE(model.checked_objective(std::vector<double>{1.0, -1e-3}));
    }
    SECTION("row bound") {
        REQUIRE_FALSE(model.checked_objective(std::vector<double>{0.0, 0.5}));
        REQUIRE_FALSE(model.checked_objective(std::vector<double>{3.0, 2.0}));
    }
    SECTION("integrality") {
        REQUIRE_FALSE(model.checked_objective(std::vector<double>{1.5, 0.0}));
    }
    SECTION("length and non-finite entries") {
        REQUIRE_FALSE(model.checked_objective(std::vector<double>{1.0}));
        REQUIRE_FALSE(model.checked_objective(std::vector<double>{1.0, 0.0, 0.0}));
        REQUIRE_FALSE(model.checked_objective(std::vector<double>{kNaN, 0.0}));
        OriginalModel free_x = model;
        free_x.col_upper[1] = kInf;
        free_x.row_upper[0] = kInf;
        REQUIRE_FALSE(free_x.checked_objective(std::vector<double>{1.0, kInf}));
    }
}

TEST_CASE("an inconsistent model is detected", "[model]") {
    OriginalModel model = small_model();
    model.col_index[1] = 2;
    REQUIRE_FALSE(model.is_consistent());
    model = small_model();
    model.row_start = {0};
    REQUIRE_FALSE(model.is_consistent());
    model = small_model();
    model.is_integer = {true};
    REQUIRE_FALSE(model.is_consistent());
}

TEST_CASE("a HighsLp converts to a row-wise original model", "[model]") {
    // max x0 + 2 x1 - x2 + 5  s.t.  r0: x0 + x2 <= 3,  r1: x1 + 2 x2 >= 1,
    // x0 integer, x1 implicit integer, x2 continuous; column-wise as read.
    HighsLp lp;
    lp.num_col_ = 3;
    lp.num_row_ = 2;
    lp.sense_ = ObjSense::kMaximize;
    lp.offset_ = 5.0;
    lp.col_cost_ = {1.0, 2.0, -1.0};
    lp.col_lower_ = {0.0, 0.0, 0.0};
    lp.col_upper_ = {2.0, 1.0, 4.0};
    lp.row_lower_ = {-kInf, 1.0};
    lp.row_upper_ = {3.0, kInf};
    lp.a_matrix_.num_col_ = 3;
    lp.a_matrix_.num_row_ = 2;
    lp.a_matrix_.start_ = {0, 1, 2, 4};
    lp.a_matrix_.index_ = {0, 1, 0, 1};
    lp.a_matrix_.value_ = {1.0, 1.0, 1.0, 2.0};
    lp.integrality_ = {HighsVarType::kInteger, HighsVarType::kImplicitInteger,
                       HighsVarType::kContinuous};

    const auto made = to_original_model(lp, 1e-7);
    REQUIRE(made.has_value());
    const OriginalModel& model = *made;
    // The analyzer loses the value of libc++'s `std::expected` (macOS).
    // NOLINTNEXTLINE(clang-analyzer-core.UndefinedBinaryOperatorResult)
    REQUIRE(model.sense == OriginalModel::Sense::kMaximize);
    REQUIRE(model.offset == 5.0);
    REQUIRE(model.feasibility_tolerance == 1e-7);
    REQUIRE(model.row_start == std::vector<int>{0, 2, 4});
    REQUIRE(model.col_index == std::vector<int>{0, 2, 1, 2});
    REQUIRE(model.value == std::vector<double>{1.0, 1.0, 1.0, 2.0});
    // Only kInteger is checked for integrality, as in HiGHS.
    REQUIRE(model.is_integer == std::vector<bool>{true, false, false});

    // The objective stays in the model's own (maximisation) sense.
    const double objective =
        model.checked_objective(std::vector<double>{2.0, 0.5, 0.5}).value_or(kNaN);
    REQUIRE_THAT(objective, WithinAbs(2.0 + 1.0 - 0.5 + 5.0, 1e-12));
    REQUIRE_FALSE(model.checked_objective(std::vector<double>{2.0, 0.0, 1.5}));  // r0
    REQUIRE_FALSE(model.checked_objective(std::vector<double>{0.0, 0.0, 0.0}));  // r1

    lp.integrality_[2] = HighsVarType::kSemiContinuous;
    REQUIRE_FALSE(to_original_model(lp, 1e-6).has_value());
}

TEST_CASE("a bundled instance converts consistently", "[model]") {
    Highs highs;
    highs.setOptionValue("output_flag", false);
    REQUIRE(highs.readModel(kInstancesDir + "/egout.mps") == HighsStatus::kOk);
    const HighsLp& lp = highs.getLp();
    const auto made = to_original_model(lp, 1e-6);
    REQUIRE(made.has_value());
    REQUIRE(made->num_col == lp.num_col_);
    REQUIRE(made->num_row == lp.num_row_);
    REQUIRE(made->value.size() == static_cast<size_t>(lp.a_matrix_.numNz()));
    // The all-lower-bounds point is infeasible for egout (its flow rows need
    // positive flow); the check must say so rather than accept it.
    REQUIRE_FALSE(made->checked_objective(lp.col_lower_));
}
