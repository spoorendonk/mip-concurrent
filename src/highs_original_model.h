#pragma once

// Worker-adapter side: includes HiGHS, so only targets that link it may
// include this.  The `mip_concurrent` library itself never does.

#include "lp_data/HConst.h"
#include "lp_data/HighsLp.h"
#include "original_model.h"
#include "util/HighsInt.h"
#include "util/HighsSparseMatrix.h"

#include <algorithm>
#include <expected>
#include <string>
#include <utility>

namespace mip_concurrent {

// `OriginalModel` indexes with `int`; a HIGHSINT64 build would narrow here.
static_assert(sizeof(HighsInt) == sizeof(int), "OriginalModel assumes 32-bit HighsInt");

// The HiGHS-free copy of `lp` the exchange pool checks solutions against.
// `mip_feasibility_tolerance` is the HiGHS option of that name, the
// tolerance HiGHS checks an imported solution with.
//
// Integrality is checked for `kInteger` columns only, as HiGHS's own check
// does.  Semi-continuous and semi-integer columns are refused: HiGHS's MIP
// solver runs on a reformulation without them, whose solutions do not have
// the original model's columns.
inline std::expected<OriginalModel, std::string> to_original_model(
    const HighsLp& lp, double mip_feasibility_tolerance) {
    const bool has_semi = std::ranges::any_of(lp.integrality_, [](HighsVarType t) {
        return t == HighsVarType::kSemiContinuous || t == HighsVarType::kSemiInteger;
    });
    if (has_semi) {
        return std::unexpected("semi-continuous and semi-integer columns are not supported");
    }

    HighsSparseMatrix rowwise = lp.a_matrix_;
    rowwise.ensureRowwise();

    OriginalModel model{
        .num_col = static_cast<int>(lp.num_col_),
        .num_row = static_cast<int>(lp.num_row_),
        .sense = static_cast<OriginalModel::Sense>(lp.sense_),
        .offset = lp.offset_,
        .col_cost = lp.col_cost_,
        .col_lower = lp.col_lower_,
        .col_upper = lp.col_upper_,
        .row_lower = lp.row_lower_,
        .row_upper = lp.row_upper_,
        .row_start = {rowwise.start_.begin(), rowwise.start_.end()},
        .col_index = {rowwise.index_.begin(), rowwise.index_.end()},
        .value = std::move(rowwise.value_),
        .is_integer = {},
        .feasibility_tolerance = mip_feasibility_tolerance,
    };
    if (std::ranges::contains(lp.integrality_, HighsVarType::kInteger)) {
        model.is_integer.resize(lp.integrality_.size());
        std::ranges::transform(lp.integrality_, model.is_integer.begin(),
                               [](HighsVarType t) { return t == HighsVarType::kInteger; });
    }
    if (!model.is_consistent()) {
        return std::unexpected("the model's arrays do not match its dimensions");
    }
    return model;
}

}  // namespace mip_concurrent
