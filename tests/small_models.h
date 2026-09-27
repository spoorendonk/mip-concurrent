#pragma once

// Hand-built models for tests that need a model smaller or more specific
// than HiGHS's bundled instances.

#include "Highs.h"

// Two integer columns in [0, upper] with objective x + y and one row
// row_lower <= x + y <= row_upper.
inline HighsLp two_integer_mip(ObjSense sense, double row_lower, double row_upper, double upper) {
    HighsLp model;
    model.num_col_ = 2;
    model.num_row_ = 1;
    model.sense_ = sense;
    model.col_cost_ = {1.0, 1.0};
    model.col_lower_ = {0.0, 0.0};
    model.col_upper_ = {upper, upper};
    model.row_lower_ = {row_lower};
    model.row_upper_ = {row_upper};
    model.a_matrix_.format_ = MatrixFormat::kColwise;
    model.a_matrix_.num_col_ = 2;
    model.a_matrix_.num_row_ = 1;
    model.a_matrix_.start_ = {0, 1, 2};
    model.a_matrix_.index_ = {0, 0};
    model.a_matrix_.value_ = {1.0, 1.0};
    model.integrality_ = {HighsVarType::kInteger, HighsVarType::kInteger};
    return model;
}
