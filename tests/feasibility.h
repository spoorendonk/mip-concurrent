#pragma once

// The tests' own feasibility check: a solution is judged against the model's
// own column-wise matrix, never against a view a solver searched.

#include "Highs.h"

#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstddef>
#include <vector>

inline constexpr double kFeasTol = 1e-6;

// Bounds, integrality (unless `!integral`: the LP relaxation) and every
// row, from `lp`'s own column-wise matrix.
inline bool is_feasible(const HighsLp& lp, const std::vector<double>& x, bool integral = true) {
    REQUIRE(lp.a_matrix_.isColwise());  // the loop below walks columns
    if (x.size() != static_cast<size_t>(lp.num_col_)) {
        return false;
    }
    std::vector<double> activity(static_cast<size_t>(lp.num_row_), 0.0);
    for (HighsInt j = 0; j < lp.num_col_; ++j) {
        if (x[j] < lp.col_lower_[j] - kFeasTol || x[j] > lp.col_upper_[j] + kFeasTol) {
            return false;
        }
        const bool integer =
            !lp.integrality_.empty() && lp.integrality_[j] != HighsVarType::kContinuous;
        if (integral && integer && std::abs(x[j] - std::round(x[j])) > kFeasTol) {
            return false;
        }
        for (HighsInt k = lp.a_matrix_.start_[j]; k < lp.a_matrix_.start_[j + 1]; ++k) {
            activity[lp.a_matrix_.index_[k]] += lp.a_matrix_.value_[k] * x[j];
        }
    }
    for (HighsInt i = 0; i < lp.num_row_; ++i) {
        if (activity[i] < lp.row_lower_[i] - kFeasTol ||
            activity[i] > lp.row_upper_[i] + kFeasTol) {
            return false;
        }
    }
    return true;
}
