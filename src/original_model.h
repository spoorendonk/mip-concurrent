#pragma once

#include <optional>
#include <span>
#include <vector>

namespace mip_concurrent {

// The model every exchanged solution lives in: the original one, before any
// worker's presolve.  Owned by the driver, built once from whatever the
// engine read (the HiGHS adapter's `to_original_model`), and read-only from
// then on, so any thread may read it without synchronisation.  Deliberately
// free of engine types: the pool checks solutions against it without
// depending on HiGHS.
//
// The matrix is row-wise, so a feasibility check walks one row at a time and
// needs no scratch activity vector.
//
// The analyzer takes a copy out of libc++'s `std::expected` (macOS) as
// reading uninitialized fields.  It reports that on this line, on every
// platform's behalf, so the NOLINT also hides a real case: every field must
// keep its default member initializer.
// NOLINTNEXTLINE(clang-analyzer-core.uninitialized.Assign)
struct OriginalModel {
    // Values are HiGHS's `ObjSense`, so the adapter can convert by cast.
    enum class Sense : int { kMinimize = 1, kMaximize = -1 };

    int num_col = 0;
    int num_row = 0;
    Sense sense = Sense::kMinimize;
    double offset = 0.0;
    std::vector<double> col_cost;
    std::vector<double> col_lower;
    std::vector<double> col_upper;
    std::vector<double> row_lower;
    std::vector<double> row_upper;
    // Row-wise sparse matrix: row i's entries are [row_start[i], row_start[i+1]).
    std::vector<int> row_start;
    std::vector<int> col_index;
    std::vector<double> value;
    // Columns whose integrality is checked; empty means none.
    std::vector<bool> is_integer;
    // Absolute tolerance on bounds, rows and fractionality, as HiGHS's
    // `mip_feasibility_tolerance`.
    double feasibility_tolerance = 1e-6;

    // Whether every array has the length the counts say; a model that is not
    // would make `checked_objective` read out of bounds.
    [[nodiscard]] bool is_consistent() const;

    // Objective of `x` in the model's own sense, offset included, when `x` is
    // feasible; nullopt when it is not, or when it has the wrong length or a
    // non-finite entry.
    //
    // Mirrors HiGHS's `HighsMipSolver::solutionFeasible`, the check HiGHS
    // applies in the original space to every new incumbent, imports
    // included, so a solution this accepts is one a HiGHS worker's import
    // accepts, unless the worker's presolve has cut it off.  Two
    // readings where the reference is not reproducible without HiGHS types:
    // row activities and the objective are summed in `long double` rather
    // than HiGHS's double-double `HighsCDouble`, which can only differ within
    // rounding of the tolerance edge; and non-finite entries are rejected
    // outright, where HiGHS's comparisons would let a NaN through.
    [[nodiscard]] std::optional<double> checked_objective(std::span<const double> x) const;

    // `checked_objective(x)`, refusing also an `x` whose `reported` objective
    // (a caller's, model sense, offset included) is not finite or lies more
    // than `kObjectiveAgreement` from the computed one, relative to
    // max(1, |reported|): a number given in the wrong sense, without the
    // offset or for another point does not stand for `x`.
    [[nodiscard]] std::optional<double> checked_objective(std::span<const double> x,
                                                          double reported) const;

    // Loose enough for HiGHS's double-double sum against this `long double`
    // one; tight enough that a wrong sense or offset cannot pass.
    static constexpr double kObjectiveAgreement = 1e-6;
};

}  // namespace mip_concurrent
