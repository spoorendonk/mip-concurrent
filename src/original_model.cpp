#include "original_model.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <span>
#include <utility>

namespace mip_concurrent {

namespace {

// HiGHS's test, spelled as it is there: a value is out when it lies beyond
// a bound by more than the tolerance.
bool outside(double value, double lower, double upper, double tol) {
    return value < lower - tol || value > upper + tol;
}

}  // namespace

bool OriginalModel::is_consistent() const {
    const auto cols = static_cast<size_t>(num_col);
    const auto rows = static_cast<size_t>(num_row);
    if (num_col < 0 || num_row < 0 || col_cost.size() != cols || col_lower.size() != cols ||
        col_upper.size() != cols || row_lower.size() != rows || row_upper.size() != rows ||
        row_start.size() != rows + 1 || (!is_integer.empty() && is_integer.size() != cols)) {
        return false;
    }
    const auto nnz = static_cast<size_t>(row_start.back());
    if (row_start.front() != 0 || col_index.size() != nnz || value.size() != nnz) {
        return false;
    }
    return std::ranges::is_sorted(row_start) &&
           std::ranges::all_of(col_index, [this](int j) { return j >= 0 && j < num_col; });
}

std::optional<double> OriginalModel::checked_objective(std::span<const double> x) const {
    if (std::cmp_not_equal(x.size(), num_col)) {
        return std::nullopt;
    }
    const double tol = feasibility_tolerance;
    long double objective = offset;
    for (size_t j = 0; j < x.size(); ++j) {
        if (!std::isfinite(x[j]) || outside(x[j], col_lower[j], col_upper[j], tol)) {
            return std::nullopt;
        }
        if (!is_integer.empty() && is_integer[j] && std::abs(x[j] - std::round(x[j])) > tol) {
            return std::nullopt;
        }
        objective += static_cast<long double>(col_cost[j]) * x[j];
    }
    for (int i = 0; i < num_row; ++i) {
        long double activity = 0.0L;
        for (int k = row_start[i]; k < row_start[i + 1]; ++k) {
            activity += static_cast<long double>(value[k]) * x[col_index[k]];
        }
        if (outside(static_cast<double>(activity), row_lower[i], row_upper[i], tol)) {
            return std::nullopt;
        }
    }
    return static_cast<double>(objective);
}

std::optional<double> OriginalModel::checked_objective(std::span<const double> x,
                                                       double reported) const {
    const std::optional<double> computed = checked_objective(x);
    if (!computed || !std::isfinite(reported) ||
        std::abs(*computed - reported) > kObjectiveAgreement * std::max(1.0, std::abs(reported))) {
        return std::nullopt;
    }
    return computed;
}

}  // namespace mip_concurrent
