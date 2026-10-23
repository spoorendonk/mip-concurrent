// The heuristic workers' minimal presolve (#69): fixed columns out, empty
// rows dropped, singleton rows turned into bounds, and the round trip
// between the view and the original model exact.  Every point is checked
// against the original `HighsLp` itself.

#include "exchange_pool.h"
#include "feasibility.h"
#include "heuristic_context.h"
#include "Highs.h"
#include "highs_heuristic_worker.h"
#include "highs_original_model.h"
#include "least_violated.h"
#include "race.h"
#include "rng.h"

#include <algorithm>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

using mip_concurrent::ExchangePool;
using mip_concurrent::HeuristicModel;
using mip_concurrent::OriginalModel;
using mip_concurrent::WorkerConfig;
using mip_concurrent::WorkerKind;
using mip_concurrent::WorkerResult;

namespace {

constexpr double kSmallMatrixValue = 1e-9;

// Columns: x0 integer fixed at 3, x1 binary, x2 integer in [0, 10], x3
// continuous in [0, 5], x4 integer in [0, 10], all of cost 1 but x4's 2.
// Rows:
//   r0: x0 + x1 + x2 + x4 >= 4
//   r1: 2 x2           <= 9     singleton: x2 <= 4
//   r2: x0             <= 5     empty once x0 is out
//   r3: x1 + x3        =  2
//   r4: 4 x1           >= 4     singleton: x1 = 1, so r3 is x3 = 1
//   r5: x2 + x4        <= 7
// After the reductions only x2 and x4 are left, with r0 (x2 + x4 >= 0) and
// r5; x0, x1 and x3 are fixed at 3, 1 and 1.
HighsLp cascade(ObjSense sense) {
    HighsLp lp;
    lp.num_col_ = 5;
    lp.num_row_ = 6;
    lp.sense_ = sense;
    lp.offset_ = 0.5;
    lp.col_cost_ = {1.0, 1.0, 1.0, 1.0, 2.0};
    lp.col_lower_ = {3.0, 0.0, 0.0, 0.0, 0.0};
    lp.col_upper_ = {3.0, 1.0, 10.0, 5.0, 10.0};
    lp.row_lower_ = {4.0, -kHighsInf, -kHighsInf, 2.0, 4.0, -kHighsInf};
    lp.row_upper_ = {kHighsInf, 9.0, 5.0, 2.0, kHighsInf, 7.0};
    lp.a_matrix_.format_ = MatrixFormat::kColwise;
    lp.a_matrix_.num_col_ = 5;
    lp.a_matrix_.num_row_ = 6;
    // x0: r0, r2; x1: r0, r3, r4; x2: r0, r1, r5; x3: r3; x4: r0, r5.
    lp.a_matrix_.start_ = {0, 2, 5, 8, 9, 11};
    lp.a_matrix_.index_ = {0, 2, 0, 3, 4, 0, 1, 5, 3, 0, 5};
    lp.a_matrix_.value_ = {1.0, 1.0, 1.0, 1.0, 4.0, 1.0, 2.0, 1.0, 1.0, 1.0, 1.0};
    lp.integrality_ = {HighsVarType::kInteger, HighsVarType::kInteger, HighsVarType::kInteger,
                       HighsVarType::kContinuous, HighsVarType::kInteger};
    return lp;
}

double objective(const HighsLp& lp, const std::vector<double>& x) {
    double value = lp.offset_;
    for (HighsInt j = 0; j < lp.num_col_; ++j) {
        value += lp.col_cost_[j] * x[j];
    }
    return value;
}

}  // namespace

TEST_CASE("the minimal presolve removes fixed columns and empty and singleton rows",
          "[heuristics][presolve]") {
    const HighsLp lp = cascade(ObjSense::kMinimize);
    const HeuristicModel model(lp, kFeasTol, kSmallMatrixValue);
    const ProblemView& view = model.view();
    CHECK(model.removed_columns() == 3);
    REQUIRE(view.ncol == 2);
    CHECK(view.nrow == 2);
    // x2's bound from r1, rounded inward: 4.5 becomes 4.
    CHECK((*view.col_lower)[0] == 0.0);
    CHECK((*view.col_upper)[0] == 4.0);
    CHECK((*view.col_upper)[1] == 10.0);

    // Every point of the view's box is one of the original model's once put
    // back, feasible exactly when the view's rows hold, at the same
    // objective.
    std::vector<double> original;
    std::vector<double> back;
    for (int i2 = 0; i2 <= 4; ++i2) {
        for (int i4 = 0; i4 <= 10; ++i4) {
            const double x2 = i2;
            const double x4 = i4;
            const std::vector<double> point = {x2, x4};
            model.to_original(point, original);
            REQUIRE(original.size() == 5);
            CHECK(original[0] == 3.0);
            CHECK(original[1] == 1.0);
            CHECK(original[3] == 1.0);
            CHECK(is_feasible(lp, original) == (x2 + x4 <= 7.0));
            CHECK(view.objective(point) == objective(lp, original));
            model.to_view(original, back);
            CHECK(back == point);
        }
    }
}

TEST_CASE("the minimal presolve keeps a maximisation's objective in the view's form",
          "[heuristics][presolve]") {
    const HighsLp lp = cascade(ObjSense::kMaximize);
    const HeuristicModel model(lp, kFeasTol, kSmallMatrixValue);
    CHECK(model.sense() == -1.0);
    std::vector<double> original;
    const std::vector<double> point = {2.0, 3.0};
    model.to_original(point, original);
    CHECK(model.sense() * model.view().objective(point) == objective(lp, original));
}

TEST_CASE("the minimal presolve rounds a singleton row's bound at the row's tolerance",
          "[heuristics][presolve]") {
    // 1000 x <= 1999.9995 over an integer x in [0, 5]: x <= 1.9999995, which
    // rounded at the column's tolerance alone would be 2, violating the row
    // by 5e-4.
    HighsLp lp;
    lp.num_col_ = 2;
    lp.num_row_ = 2;
    lp.col_cost_ = {1.0, 1.0};
    lp.col_lower_ = {0.0, 0.0};
    lp.col_upper_ = {5.0, 5.0};
    lp.row_lower_ = {-kHighsInf, 1.0};
    lp.row_upper_ = {1999.9995, kHighsInf};
    lp.a_matrix_.format_ = MatrixFormat::kColwise;
    lp.a_matrix_.num_col_ = 2;
    lp.a_matrix_.num_row_ = 2;
    lp.a_matrix_.start_ = {0, 2, 3};
    lp.a_matrix_.index_ = {0, 1, 1};
    lp.a_matrix_.value_ = {1000.0, 1.0, 1.0};
    lp.integrality_ = {HighsVarType::kInteger, HighsVarType::kInteger};
    const HeuristicModel model(lp, kFeasTol, kSmallMatrixValue);
    REQUIRE(model.view().ncol == 2);
    CHECK((*model.view().col_upper)[0] == 1.0);
}

TEST_CASE("the minimal presolve refuses a model it proves infeasible", "[heuristics][presolve]") {
    HighsLp lp = cascade(ObjSense::kMinimize);
    // r2: x0 <= 2 with x0 fixed at 3.
    lp.row_upper_[2] = 2.0;
    try {
        const HeuristicModel model(lp, kFeasTol, kSmallMatrixValue);
        FAIL("an infeasible model was accepted");
    } catch (const std::invalid_argument& refused) {
        CHECK(std::string(refused.what()).contains("cannot search this model"));
    }
    // The same model unreduced is left to the heuristics.
    const HeuristicModel unreduced(lp, kFeasTol, kSmallMatrixValue, /*presolve=*/false);
    CHECK(unreduced.removed_columns() == 0);
    CHECK(unreduced.view().ncol == lp.num_col_);
}

namespace {

// x and y continuous in [0, 10], rows x + y <= 5 and two singleton rows on
// x, `upper_row` 1000 x <= `scaled_upper` and `lower_row` x >= `lower`, in
// the order `upper_first` gives: the two bounds cross by
// `lower - scaled_upper / 1000`, on x's scale.
HighsLp crossing(double scaled_upper, double lower, bool upper_first) {
    HighsLp lp;
    lp.num_col_ = 2;
    lp.num_row_ = 3;
    lp.col_cost_ = {1.0, 1.0};
    lp.col_lower_ = {0.0, 0.0};
    lp.col_upper_ = {10.0, 10.0};
    const HighsInt up = upper_first ? 1 : 2;
    const HighsInt low = upper_first ? 2 : 1;
    lp.row_lower_.assign(3, -kHighsInf);
    lp.row_upper_.assign(3, kHighsInf);
    lp.row_upper_[0] = 5.0;
    lp.row_upper_[up] = scaled_upper;
    lp.row_lower_[low] = lower;
    lp.a_matrix_.format_ = MatrixFormat::kColwise;
    lp.a_matrix_.num_col_ = 2;
    lp.a_matrix_.num_row_ = 3;
    // x: r0, r1, r2; y: r0.
    lp.a_matrix_.start_ = {0, 3, 4};
    lp.a_matrix_.index_ = {0, 1, 2, 0};
    lp.a_matrix_.value_ = {1.0, upper_first ? 1000.0 : 1.0, upper_first ? 1.0 : 1000.0, 1.0};
    lp.integrality_ = {HighsVarType::kContinuous, HighsVarType::kContinuous};
    return lp;
}

}  // namespace

TEST_CASE("the minimal presolve meets crossed bounds within their rows' tolerances",
          "[heuristics][presolve]") {
    // x <= 1 at the tolerance 1e-9 of 1000 x <= 1000 and x >= 1 + 5e-7 at
    // 1e-6: x = 1 holds both, at either queue order.
    for (const bool upper_first : {true, false}) {
        INFO(upper_first);
        const HighsLp lp = crossing(1000.0, 1.0000005, upper_first);
        const HeuristicModel model(lp, kFeasTol, kSmallMatrixValue);
        CHECK(model.removed_columns() == 1);
        REQUIRE(model.view().ncol == 1);
        std::vector<double> original;
        model.to_original(std::vector<double>{0.0}, original);
        CHECK(original[0] == 1.0);
        CHECK(is_feasible(lp, original));
    }
}

TEST_CASE("the minimal presolve refuses bounds crossed beyond their tolerances",
          "[heuristics][presolve]") {
    for (const bool upper_first : {true, false}) {
        INFO(upper_first);
        try {
            const HeuristicModel model(crossing(1000.0, 1.001, upper_first), kFeasTol,
                                       kSmallMatrixValue);
            FAIL("crossed bounds were accepted");
        } catch (const std::invalid_argument& refused) {
            CHECK(std::string(refused.what()).contains("bounds crossed"));
        }
    }
}

TEST_CASE("the minimal presolve keeps every source of a bound it meets crossed bounds with",
          "[heuristics][presolve]") {
    // x continuous in [lower, 10] with the rows of `rows`, each `coef x`
    // against its bounds, plus x + y <= 5; every queue order of the rows.
    struct Row {
        double coef;
        double lower;
        double upper;
    };
    const auto model = [](double col_lower, const std::vector<Row>& rows) {
        HighsLp lp;
        lp.num_col_ = 2;
        lp.num_row_ = static_cast<HighsInt>(rows.size()) + 1;
        lp.col_cost_ = {1.0, 1.0};
        lp.col_lower_ = {col_lower, 0.0};
        lp.col_upper_ = {10.0, 10.0};
        lp.row_lower_ = {-kHighsInf};
        lp.row_upper_ = {5.0};
        lp.a_matrix_.format_ = MatrixFormat::kColwise;
        lp.a_matrix_.num_col_ = 2;
        lp.a_matrix_.num_row_ = lp.num_row_;
        lp.a_matrix_.start_ = {0};
        lp.a_matrix_.index_ = {0};
        lp.a_matrix_.value_ = {1.0};
        for (std::size_t r = 0; r < rows.size(); ++r) {
            lp.row_lower_.push_back(rows[r].lower);
            lp.row_upper_.push_back(rows[r].upper);
            lp.a_matrix_.index_.push_back(static_cast<HighsInt>(r) + 1);
            lp.a_matrix_.value_.push_back(rows[r].coef);
        }
        lp.a_matrix_.start_.push_back(static_cast<HighsInt>(lp.a_matrix_.index_.size()));
        lp.a_matrix_.index_.push_back(0);
        lp.a_matrix_.value_.push_back(1.0);
        lp.a_matrix_.start_.push_back(static_cast<HighsInt>(lp.a_matrix_.index_.size()));
        lp.integrality_ = {HighsVarType::kContinuous, HighsVarType::kContinuous};
        return lp;
    };
    const auto refused = [](const HighsLp& lp) {
        try {
            const HeuristicModel reduced(lp, kFeasTol, kSmallMatrixValue);
            return false;
        } catch (const std::invalid_argument&) {
            return true;
        }
    };
    // 1000 x >= 1000 (allowance 1e-9), then x >= 1 + 1e-10, a tighter bound
    // with a looser tolerance: 1000 x <= 999.9995 crosses it by 5e-7, which
    // the first row does not allow.
    std::vector<Row> tightened = {{1000.0, 1000.0, kHighsInf},
                                  {1.0, 1.0000000001, kHighsInf},
                                  {1000.0, -kHighsInf, 999.9995}};
    // x >= 1 (allowance 1e-6) and a looser 1000 x >= 999.9999 that does
    // not bind but leaves it 1e-7 + 1e-9, crossed by 5e-7 by 1000 x <=
    // 999.9995 (allowance 1e-9): x = 0.9999995 would break the looser row.
    std::vector<Row> slack = {{1000.0, 999.9999, kHighsInf}, {1000.0, -kHighsInf, 999.9995}};
    for (std::vector<Row>* rows : {&tightened, &slack}) {
        std::ranges::sort(*rows, {}, &Row::lower);
        const double col_lower = rows == &slack ? 1.0 : 0.0;
        do {
            CHECK(refused(model(col_lower, *rows)));
        } while (std::ranges::next_permutation(*rows, {}, &Row::lower).found);
    }
}

TEST_CASE("without the minimal presolve the view is the original model", "[heuristics][presolve]") {
    const HighsLp lp = cascade(ObjSense::kMinimize);
    const HeuristicModel model(lp, kFeasTol, kSmallMatrixValue, /*presolve=*/false);
    CHECK(model.removed_columns() == 0);
    CHECK(model.view().ncol == lp.num_col_);
    CHECK(model.view().nrow == lp.num_row_);
    const std::vector<double> point = {3.0, 1.0, 2.0, 1.0, 1.0};
    std::vector<double> round_trip;
    model.to_original(point, round_trip);
    CHECK(round_trip == point);
    model.to_view(point, round_trip);
    CHECK(round_trip == point);
}

TEST_CASE("the restart source maps a pooled point into the reduced view",
          "[heuristics][presolve]") {
    const HighsLp lp = cascade(ObjSense::kMinimize);
    const OriginalModel original = *mip_concurrent::to_original_model(lp, kFeasTol);
    ExchangePool pool(original, 10);
    const HeuristicModel model(lp, kFeasTol, kSmallMatrixValue);
    double seconds = 0.0;
    const RestartSource source = mip_concurrent::pool_restart_source(model, pool, seconds, false);
    const std::vector<double> pooled = {3.0, 1.0, 2.0, 1.0, 1.0};
    REQUIRE(is_feasible(lp, pooled));
    REQUIRE(pool.publish(/*worker=*/1, pooled) != mip_concurrent::PublishResult::kInvalid);
    Rng rng(1);
    std::vector<double> out;
    REQUIRE(source(rng, out));
    CHECK(out == std::vector<double>{2.0, 1.0});
}

TEST_CASE("the LNS start maps the retained point out of the reduced view",
          "[heuristics][presolve]") {
    const HighsLp lp = cascade(ObjSense::kMinimize);
    const HeuristicModel model(lp, kFeasTol, kSmallMatrixValue);
    LeastViolatedPoint retained;
    const auto start = mip_concurrent::least_violated_start(model, retained);
    std::vector<double> out;
    CHECK_FALSE(start(out));  // nothing retained yet
    CHECK(out.empty());
    // A point of the view, as a LocalMIP search would offer it: the removed
    // columns come back at their fixed values.
    REQUIRE(retained.offer(0.5, {2.0, 1.0}));
    REQUIRE(start(out));
    CHECK(out == std::vector<double>{3.0, 1.0, 2.0, 1.0, 1.0});
}

TEST_CASE("a LocalMIP worker on the reduced view publishes the original model's points",
          "[heuristics][presolve][race]") {
    const HighsLp lp = cascade(ObjSense::kMinimize);
    const OriginalModel original = *mip_concurrent::to_original_model(lp, kFeasTol);
    ExchangePool pool(original, 10);
    const HeuristicModel model(lp, kFeasTol, kSmallMatrixValue);
    REQUIRE(model.removed_columns() == 3);
    WorkerConfig config;
    config.kind = WorkerKind::kLocalMip;
    WorkerResult result;
    std::stop_source stop;
    // Stopped from its own first new-best publish, on its own thread.
    std::jthread([&] {
        result = mip_concurrent::run_heuristic_worker(model, config, stop.get_token(), pool,
                                                      /*worker=*/0, [&] { stop.request_stop(); });
    }).join();
    INFO(result.detail);
    REQUIRE(result.solution.size() == 5);
    CHECK(is_feasible(lp, result.solution));
    CHECK(result.primal_bound == Catch::Approx(objective(lp, result.solution)));
    CHECK(pool.best_objective() == Catch::Approx(result.primal_bound));
}
