// Weak dual reductions on every seat (#46): with
// `presolve_strong_dual_reductions` off (this repository's HiGHS patch),
// presolve keeps every optimal solution, which is what lets the race's
// confined seats run it and still share bounds.  "Keeps" is checked as the
// bound exchange relies on it: every optimum's image in the reduced space
// is feasible there and optimal (a column presolve removed carries no bound
// the exchange shares).  The optima are enumerated on small seeded models
// full of ties, where HiGHS's strong dual reductions do cut some off.

#include "Highs.h"
#include "highs_portfolio.h"
#include "highs_worker.h"
#include "instances.h"
#include "original_model.h"
#include "portfolio.h"
#include "race.h"
#include "race_board.h"

#include <algorithm>
#include <array>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <random>
#include <ranges>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using mip_concurrent::DualConfinement;
using mip_concurrent::kDualPresolveRules;
using mip_concurrent::WorkerConfig;

namespace {

const std::string kInstancesDir = kInstancesPath;
constexpr double kTol = 1e-6;

// Which dual reductions a presolve runs: HiGHS's all, the weak ones only, or
// none (Stage 4's confinement).  `rule_off` switches further rules off.
enum class Reductions { kAll, kWeak, kNone };

struct Presolved {
    // Whether HiGHS took the options and the model and presolved it.
    bool ran = false;
    HighsPresolveStatus status = HighsPresolveStatus::kNotPresolved;
    HighsLp reduced;
    presolve::HighsPostsolveStack stack;
};

// HiGHS's MIP presolve of `model`, as a seat runs it, on a fresh thread:
// this one may have run HiGHS at another `threads`.  The caller checks
// `ran`: a failed assertion must not throw on that thread.
Presolved presolve_model(const HighsLp& model, Reductions reductions, HighsInt rule_off = 0) {
    Presolved presolved;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        highs.setOptionValue("threads", HighsInt{1});
        highs.setOptionValue("random_seed", HighsInt{0});
        if (reductions == Reductions::kNone) {
            rule_off |= kDualPresolveRules;
        }
        presolved.ran = highs.setOptionValue("presolve_strong_dual_reductions",
                                             reductions != Reductions::kWeak) == HighsStatus::kOk &&
                        highs.setOptionValue("presolve_rule_off", rule_off) == HighsStatus::kOk &&
                        highs.passModel(model) != HighsStatus::kError &&
                        highs.presolve() != HighsStatus::kError;
        presolved.status = highs.getModelPresolveStatus();
        presolved.reduced = highs.getPresolvedLp();
        presolved.reduced.a_matrix_.ensureColwise();
        presolved.stack = highs.getPresolvePostsolveStack();
    }).join();
    REQUIRE(presolved.ran);
    return presolved;
}

// Why `point`, an optimum of objective `optimum`, is not kept by
// `presolved`: its image is infeasible in the reduced model (bounds,
// integrality, rows, within kTol relative) or not optimal there; empty if it
// is kept.
std::string lost(Presolved& presolved, const std::vector<double>& point, double optimum) {
    if (presolved.status == HighsPresolveStatus::kNotReduced) {
        return {};
    }
    if (presolved.status != HighsPresolveStatus::kReduced &&
        presolved.status != HighsPresolveStatus::kReducedToEmpty) {
        return std::format("presolve status {}", static_cast<int>(presolved.status));
    }
    const HighsLp& reduced = presolved.reduced;
    const std::vector<double> image = presolved.stack.getReducedPrimalSolution(point);
    if (std::cmp_not_equal(image.size(), reduced.num_col_)) {
        return "image size";
    }
    const auto off = [](double value, double lower, double upper) {
        const double slack = kTol * std::max(1.0, std::abs(value));
        return value < lower - slack || value > upper + slack;
    };
    double objective = reduced.offset_;
    std::vector<double> activity(reduced.num_row_, 0.0);
    for (HighsInt col = 0; col < reduced.num_col_; ++col) {
        const double value = image[col];
        if (off(value, reduced.col_lower_[col], reduced.col_upper_[col])) {
            return std::format("column {} at {} outside [{}, {}]", col, value,
                               reduced.col_lower_[col], reduced.col_upper_[col]);
        }
        if (!reduced.integrality_.empty() &&
            reduced.integrality_[col] != HighsVarType::kContinuous &&
            std::abs(value - std::round(value)) > kTol) {
            return std::format("column {} at {} fractional", col, value);
        }
        objective += reduced.col_cost_[col] * value;
        for (HighsInt k = reduced.a_matrix_.start_[col]; k < reduced.a_matrix_.start_[col + 1];
             ++k) {
            activity[reduced.a_matrix_.index_[k]] += reduced.a_matrix_.value_[k] * value;
        }
    }
    for (HighsInt row = 0; row < reduced.num_row_; ++row) {
        if (off(activity[row], reduced.row_lower_[row], reduced.row_upper_[row])) {
            return std::format("row {} at {} outside [{}, {}]", row, activity[row],
                               reduced.row_lower_[row], reduced.row_upper_[row]);
        }
    }
    if (std::abs(objective - optimum) > kTol * std::max(1.0, std::abs(optimum))) {
        return std::format("objective {} in the reduced model, not {}", objective, optimum);
    }
    return {};
}

std::mt19937 seeded(std::uint32_t seed) {
    return std::mt19937(seed);
}

// A draw from 0 to `n` - 1.  mt19937's output is fixed by the standard, the
// standard distributions' mapping of it is not (libstdc++ and libc++ differ),
// so the models are drawn without them: the same on every platform.
std::size_t below(std::mt19937& rng, std::size_t n) {
    return static_cast<std::size_t>(rng()) % n;
}

// A small minimisation full of ties: `integers` integer columns, mostly
// binary, then `continuous` continuous ones, costs and coefficients small
// integers, two to four rows of every kind built around a random point, so
// the model is feasible.  Every column has a nonzero.
HighsLp random_mip(std::mt19937& rng, HighsInt integers, HighsInt continuous) {
    const auto pick = [&rng](std::initializer_list<double> values) {
        return *(values.begin() + below(rng, values.size()));
    };
    HighsLp model;
    model.num_col_ = integers + continuous;
    model.num_row_ = static_cast<HighsInt>(pick({2, 3, 3, 4}));
    std::vector<double> point(model.num_col_);
    for (HighsInt col = 0; col < model.num_col_; ++col) {
        const bool integer = col < integers;
        // Wide continuous bounds leave room for rows to imply them, which
        // HiGHS's row-dual arguments start from.
        const double width = integer ? 0.0 : pick({1.0, 2.0, 20.0, 20.0});
        model.col_lower_.push_back(integer ? 0.0 : pick({0.0, -width}));
        model.col_upper_.push_back(integer ? pick({1.0, 1.0, 1.0, 2.0, 3.0}) : width);
        model.col_cost_.push_back(pick({-1.0, 0.0, 0.0, 1.0, 1.0, 2.0}));
        model.integrality_.push_back(integer ? HighsVarType::kInteger : HighsVarType::kContinuous);
        if (integer) {
            point[col] = static_cast<double>(
                below(rng, static_cast<std::size_t>(model.col_upper_[col]) + 1));
        } else {
            point[col] = pick({model.col_lower_[col], model.col_upper_[col],
                               0.5 * (model.col_lower_[col] + model.col_upper_[col])});
        }
    }
    std::vector<std::vector<double>> rows(model.num_row_, std::vector<double>(model.num_col_));
    for (HighsInt col = 0; col < model.num_col_; ++col) {
        bool any = false;
        for (std::vector<double>& row : rows) {
            row[col] = pick({-2.0, -1.0, 0.0, 0.0, 0.0, 1.0, 1.0, 2.0});
            any = any || row[col] != 0.0;
        }
        if (!any) {
            rows[below(rng, rows.size())][col] = 1.0;
        }
    }
    for (const std::vector<double>& row : rows) {
        double activity = 0.0;
        for (HighsInt col = 0; col < model.num_col_; ++col) {
            activity += row[col] * point[col];
        }
        const double kind = pick({0.0, 0.0, 1.0, 1.0, 2.0, 3.0});
        const double slack_below = pick({0.0, 1.0});
        const double slack_above = pick({0.0, 1.0});
        // Kinds 0 to 3: <=, >=, an equation, a ranged row.
        double row_lower = activity - slack_below;
        double row_upper = activity + slack_above;
        if (kind == 0.0) {
            row_lower = -kHighsInf;
        } else if (kind == 1.0) {
            row_upper = kHighsInf;
        } else if (kind == 2.0) {
            row_lower = activity;
            row_upper = activity;
        }
        model.row_lower_.push_back(row_lower);
        model.row_upper_.push_back(row_upper);
    }
    model.a_matrix_.format_ = MatrixFormat::kColwise;
    model.a_matrix_.num_col_ = model.num_col_;
    model.a_matrix_.num_row_ = model.num_row_;
    model.a_matrix_.start_ = {0};
    for (HighsInt col = 0; col < model.num_col_; ++col) {
        for (HighsInt row = 0; row < model.num_row_; ++row) {
            if (rows[row][col] != 0.0) {
                model.a_matrix_.index_.push_back(row);
                model.a_matrix_.value_.push_back(rows[row][col]);
            }
        }
        model.a_matrix_.start_.push_back(static_cast<HighsInt>(model.a_matrix_.index_.size()));
    }
    return model;
}

struct Optima {
    double objective = kHighsInf;
    // Every optimum of a pure integer model; for a mixed one, the vertices of
    // each optimal integer assignment's optimal face over the continuous
    // columns, which keep the whole face: the image map is affine and the
    // reduced model's rows linear.
    std::vector<std::vector<double>> points;
};

constexpr double kExact = 1e-9;

// The vertices of {y : lower <= y <= upper, row_lower <= rows y <= row_upper}
// for one or two continuous columns y (`rows[i]` their coefficients in row
// i): every point where as many of those hyperplanes as there are columns
// meet in one point that satisfies the rest.  The set is bounded, so they
// span it.
std::vector<std::vector<double>> vertices(const std::vector<std::vector<double>>& rows,
                                          const std::vector<double>& row_lower,
                                          const std::vector<double>& row_upper,
                                          const std::vector<double>& lower,
                                          const std::vector<double>& upper) {
    const std::size_t k = lower.size();
    struct Plane {
        std::vector<double> a;
        double b = 0.0;
    };
    std::vector<Plane> planes;
    for (std::size_t j = 0; j < k; ++j) {
        std::vector<double> unit(k, 0.0);
        unit[j] = 1.0;
        planes.push_back({unit, lower[j]});
        planes.push_back({unit, upper[j]});
    }
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (std::ranges::all_of(rows[i], [](double a) { return a == 0.0; })) {
            continue;
        }
        for (const double b : {row_lower[i], row_upper[i]}) {
            if (std::isfinite(b)) {
                planes.push_back({rows[i], b});
            }
        }
    }
    const auto feasible = [&](const std::vector<double>& y) {
        for (std::size_t j = 0; j < k; ++j) {
            if (y[j] < lower[j] - kExact || y[j] > upper[j] + kExact) {
                return false;
            }
        }
        for (std::size_t i = 0; i < rows.size(); ++i) {
            double activity = 0.0;
            for (std::size_t j = 0; j < k; ++j) {
                activity += rows[i][j] * y[j];
            }
            if (activity < row_lower[i] - kExact || activity > row_upper[i] + kExact) {
                return false;
            }
        }
        return true;
    };
    std::vector<std::vector<double>> out;
    for (std::size_t p = 0; p < planes.size(); ++p) {
        if (k == 1) {
            if (planes[p].a[0] != 0.0) {
                std::vector<double> y = {planes[p].b / planes[p].a[0]};
                if (feasible(y)) {
                    out.push_back(std::move(y));
                }
            }
            continue;
        }
        for (std::size_t q = p + 1; q < planes.size(); ++q) {
            const std::vector<double>& a = planes[p].a;
            const std::vector<double>& c = planes[q].a;
            const double det = (a[0] * c[1]) - (a[1] * c[0]);
            if (det == 0.0) {
                continue;
            }
            std::vector<double> y = {((planes[p].b * c[1]) - (a[1] * planes[q].b)) / det,
                                     ((a[0] * planes[q].b) - (planes[p].b * c[0])) / det};
            if (feasible(y)) {
                out.push_back(std::move(y));
            }
        }
    }
    return out;
}

// The optima of `model`, whose first `integers` columns are integer and the
// rest (at most two) continuous, by enumerating the integer assignments and,
// under each, the vertices of the continuous columns' polytope.
Optima enumerate_optima(const HighsLp& model, HighsInt integers) {
    const HighsInt num_col = model.num_col_;
    const auto continuous = static_cast<std::size_t>(num_col - integers);
    std::vector<std::vector<double>> dense(model.num_row_, std::vector<double>(num_col, 0.0));
    for (HighsInt col = 0; col < num_col; ++col) {
        for (HighsInt k = model.a_matrix_.start_[col]; k < model.a_matrix_.start_[col + 1]; ++k) {
            dense[model.a_matrix_.index_[k]][col] = model.a_matrix_.value_[k];
        }
    }
    std::vector<std::vector<double>> rows(model.num_row_);
    for (HighsInt row = 0; row < model.num_row_; ++row) {
        rows[row].assign(dense[row].begin() + integers, dense[row].end());
    }
    const std::vector<double> lower(model.col_lower_.begin() + integers, model.col_lower_.end());
    const std::vector<double> upper(model.col_upper_.begin() + integers, model.col_upper_.end());
    Optima optima;
    std::vector<double> point(model.col_lower_.begin(), model.col_lower_.end());
    while (true) {
        std::vector<double> row_lower(model.num_row_);
        std::vector<double> row_upper(model.num_row_);
        double integer_objective = 0.0;
        for (HighsInt col = 0; col < integers; ++col) {
            integer_objective += model.col_cost_[col] * point[col];
        }
        for (HighsInt row = 0; row < model.num_row_; ++row) {
            double activity = 0.0;
            for (HighsInt col = 0; col < integers; ++col) {
                activity += dense[row][col] * point[col];
            }
            row_lower[row] = model.row_lower_[row] - activity;
            row_upper[row] = model.row_upper_[row] - activity;
        }
        std::vector<std::vector<double>> ys;
        if (continuous == 0) {
            const bool feasible = std::ranges::all_of(
                std::views::iota(HighsInt{0}, model.num_row_),
                [&](HighsInt row) { return row_lower[row] <= 0.0 && 0.0 <= row_upper[row]; });
            if (feasible) {
                ys.emplace_back();
            }
        } else {
            ys = vertices(rows, row_lower, row_upper, lower, upper);
        }
        for (const std::vector<double>& y : ys) {
            double objective = integer_objective;
            for (std::size_t j = 0; j < continuous; ++j) {
                objective += model.col_cost_[integers + j] * y[j];
            }
            if (objective < optima.objective - kExact) {
                optima.objective = objective;
                optima.points.clear();
            }
            if (objective <= optima.objective + kExact) {
                optima.points.push_back(point);
                std::ranges::copy(y, optima.points.back().begin() + integers);
            }
        }
        HighsInt col = 0;
        while (col < integers && point[col] == model.col_upper_[col]) {
            point[col] = model.col_lower_[col];
            ++col;
        }
        if (col == integers) {
            break;
        }
        point[col] += 1.0;
    }
    return optima;
}

HighsInt reduced_size(const Presolved& presolved, const HighsLp& model) {
    if (presolved.status == HighsPresolveStatus::kNotReduced) {
        return model.num_col_ + model.num_row_ +
               static_cast<HighsInt>(model.a_matrix_.index_.size());
    }
    return presolved.reduced.num_col_ + presolved.reduced.num_row_ +
           static_cast<HighsInt>(presolved.reduced.a_matrix_.index_.size());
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

}  // namespace

TEST_CASE("HiGHS knows the strong-dual option, default on", "[highs][presolve]") {
    Highs highs;
    bool value = false;
    REQUIRE(highs.getOptionValue("presolve_strong_dual_reductions", value) == HighsStatus::kOk);
    CHECK(value);
    const std::vector<mip_concurrent::OptionSetting> off = {
        {.name = "presolve_strong_dual_reductions", .value = "false"}};
    CHECK(mip_concurrent::check_options(off).has_value());
}

TEST_CASE("without strong dual reductions, presolve keeps every optimum", "[highs][presolve]") {
    // Fixed seed: the same models every run, all solved by enumeration.
    std::mt19937 rng = seeded(46);
    int lost_by_all = 0;
    // The weak arguments by the rule bit that switches them off: dual fixing
    // (with dual bound strengthening and the implied row-dual arguments),
    // dominated columns, parallel rows.  A model counts for a bit when the
    // weak presolve reduces it further than the same presolve without it.
    constexpr std::array kWeakRules = {kPresolveRuleDualFixing, kPresolveRuleDominatedCol,
                                       kPresolveRuleParallelRowsAndCols};
    std::array<int, kWeakRules.size()> fired{};
    for (int i = 0; i < 400; ++i) {
        const HighsInt integers = 2 + (i % 4);
        const HighsInt continuous = i % 3;
        const HighsLp model = random_mip(rng, integers, continuous);
        const Optima optima = enumerate_optima(model, integers);
        REQUIRE(!optima.points.empty());
        Presolved all = presolve_model(model, Reductions::kAll);
        Presolved weak = presolve_model(model, Reductions::kWeak);
        Presolved none = presolve_model(model, Reductions::kNone);
        bool all_lost = false;
        for (const std::vector<double>& point : optima.points) {
            INFO(std::format("model {}, {} optima at {}", i, optima.points.size(),
                             optima.objective));
            CHECK(lost(weak, point, optima.objective).empty());
            CHECK(lost(none, point, optima.objective).empty());
            all_lost = all_lost || !lost(all, point, optima.objective).empty();
        }
        lost_by_all += all_lost ? 1 : 0;
        for (std::size_t r = 0; r < kWeakRules.size(); ++r) {
            const Presolved without =
                presolve_model(model, Reductions::kWeak, HighsInt{1} << kWeakRules[r]);
            fired[r] += reduced_size(weak, model) < reduced_size(without, model) ? 1 : 0;
        }
    }
    INFO(
        std::format("the strong reductions lost an optimum on {} models; the weak ones fired "
                    "(dual fixing, domination, parallel rows) on {}, {}, {}",
                    lost_by_all, fired[0], fired[1], fired[2]));
    // The check has teeth: HiGHS's strong reductions do lose optima here,
    CHECK(lost_by_all > 0);
    // and each group of weak ones reduces something.
    CHECK(std::ranges::all_of(fired, [](int count) { return count > 0; }));
}

TEST_CASE("each side of the split fires on its own model", "[highs][presolve]") {
    SECTION("a dominated singleton at a positive cost is fixed by weak reductions") {
        // x + y + z >= 1 and x + y + w <= 2, every cost 1: w, in the second
        // row only, has a strictly positive reduced cost in every dual
        // solution, so every optimum has w = 0.
        const HighsLp model = binary_mip({1, 1, 1, 1}, {1, -kHighsInf}, {kHighsInf, 2},
                                         {{1, 1}, {1, 1}, {1, 0}, {0, 1}});
        CHECK(presolve_model(model, Reductions::kNone).reduced.num_col_ == model.num_col_);
        const Presolved weak = presolve_model(model, Reductions::kWeak);
        CHECK(weak.status != HighsPresolveStatus::kNotReduced);
        CHECK(weak.reduced.num_col_ < model.num_col_);
    }
    SECTION("the same singleton at zero cost is fixed by strong reductions alone") {
        // As above with w free of cost: optima have w = 0 and w = 1.
        const HighsLp model = binary_mip({1, 1, 1, 0}, {1, -kHighsInf}, {kHighsInf, 2},
                                         {{1, 1}, {1, 1}, {1, 0}, {0, 1}});
        CHECK(presolve_model(model, Reductions::kAll).reduced.num_col_ < model.num_col_);
        const Presolved weak = presolve_model(model, Reductions::kWeak);
        CHECK((weak.status == HighsPresolveStatus::kNotReduced ||
               weak.reduced.num_col_ == model.num_col_));
    }
    SECTION("a column dominated by its equal-cost twin is kept by weak reductions") {
        // x + y + z >= 1 and x + y - z <= 1, every cost 1: x and y are the
        // same column, each 1 in an optimum.
        const HighsLp model =
            binary_mip({1, 1, 1}, {1, -kHighsInf}, {kHighsInf, 1}, {{1, 1}, {1, 1}, {1, -1}});
        CHECK(presolve_model(model, Reductions::kAll).reduced.num_col_ < model.num_col_);
        const Presolved weak = presolve_model(model, Reductions::kWeak);
        CHECK((weak.status == HighsPresolveStatus::kNotReduced ||
               weak.reduced.num_col_ == model.num_col_));
    }
}

TEST_CASE("the strong confinement switches strong dual reductions and symmetry off",
          "[portfolio][highs]") {
    std::vector<WorkerConfig> configs(3);
    configs[0].dual_worker = true;
    configs[1].options = {{"presolve_rule_off", "4"}};
    configs[2].kind = mip_concurrent::WorkerKind::kLns;
    mip_concurrent::confine_dual_reductions(configs, DualConfinement::kStrong);
    CHECK(configs[0].options.empty());
    CHECK(configs[2].options.empty());
    // The seat's own mask stays as it was; no dual rule bit joins it.
    const std::vector<mip_concurrent::OptionSetting> expected = {
        {"presolve_rule_off", "4"},
        {"mip_detect_symmetry", "false"},
        {"presolve_strong_dual_reductions", "false"}};
    REQUIRE(configs[1].options.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        CHECK(configs[1].options[i].name == expected[i].name);
        CHECK(configs[1].options[i].value == expected[i].value);
    }
    CHECK(mip_concurrent::check_options(configs[1].options).has_value());
}

TEST_CASE("a seat with weak dual reductions only solves bundled MIPs to their optimum",
          "[highs][presolve]") {
    const auto [name, optimum] = GENERATE(table<std::string, double>({
        {"flugpl", 1201500.0},
        {"egout", 568.1007},
        {"bell5", 8966406.49},
    }));
    INFO(name);
    const auto model = mip_concurrent::read_model(kInstancesDir + "/" + name + ".mps");
    REQUIRE(model.has_value());
    std::vector<WorkerConfig> configs(2);
    mip_concurrent::confine_dual_reductions(configs, DualConfinement::kStrong);
    // At zero gap: at the race's (mip_rel_gap 1e-4) v1.16 stops bell5 above
    // its optimum, where a reduction that cut the optimum off by less than
    // the gap would pass unseen.  The board, with no pool, only carries the
    // gaps: it never stops the worker.
    mip_concurrent::RaceBoard board(nullptr, mip_concurrent::OriginalModel::Sense::kMinimize,
                                    std::stop_source{},
                                    mip_concurrent::GapLimits{.relative = 0.0, .absolute = 0.0}, 1);
    // On a fresh thread: this one may have run HiGHS at another `threads`.
    mip_concurrent::WorkerResult result;
    std::jthread([&] {
        result = mip_concurrent::run_highs_worker(*model, configs[1], std::stop_token{},
                                                  std::chrono::steady_clock::time_point::max(),
                                                  nullptr, 0, &board);
    }).join();
    INFO(result.detail);
    CHECK(result.status == mip_concurrent::WorkerStatus::kOptimal);
    CHECK(result.primal_bound == Catch::Approx(optimum).epsilon(1e-6));
}

TEST_CASE("a race confining strong or all dual reductions solves bundled MIPs to their optimum",
          "[highs][race]") {
    const DualConfinement confinement = GENERATE(DualConfinement::kStrong, DualConfinement::kAll);
    const auto [name, optimum] = GENERATE(table<std::string, double>({
        {"flugpl", 1201500.0},
        {"egout", 568.1007},
    }));
    INFO(name);
    const auto model = mip_concurrent::read_model(kInstancesDir + "/" + name + ".mps");
    REQUIRE(model.has_value());
    auto portfolio = mip_concurrent::parse_portfolio(mip_concurrent::kDefaultPortfolio);
    REQUIRE(portfolio.has_value());
    const std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(*portfolio, 3, 0);
    const mip_concurrent::RaceResult race =
        mip_concurrent::race_highs(*model, configs, mip_concurrent::kNoTimeLimit, {}, true, {},
                                   mip_concurrent::BoundSharing::kIntegers, {}, confinement);
    CHECK(race.status == mip_concurrent::RaceStatus::kOptimal);
    CHECK(race.objective == Catch::Approx(optimum).epsilon(1e-6));
}

namespace {

// `pigeons` pigeons, each in exactly one of `hole_costs.size()` holes, a
// pigeon in hole j costing `hole_costs[j]`, no two pigeons sharing a hole:
// one conflict row x_ph + x_qh <= 1 per hole and pair, the weak formulation,
// whose LP relaxation is fractional (every pigeon half in two holes) where
// the one with a row per hole would be integral.  Every pigeon is
// interchangeable, and so are holes of equal cost, so a feasible instance
// has many optima, and one with more pigeons than holes is infeasible while
// its LP is not.
HighsLp pigeonhole(std::size_t pigeons, const std::vector<double>& hole_costs) {
    const std::size_t holes = hole_costs.size();
    const std::size_t pairs = pigeons * (pigeons - 1) / 2;
    const std::size_t rows = pigeons + (holes * pairs);
    std::vector<double> cost;
    std::vector<std::vector<double>> columns;
    for (std::size_t p = 0; p < pigeons; ++p) {
        for (std::size_t h = 0; h < holes; ++h) {
            cost.push_back(hole_costs[h]);
            std::vector<double> column(rows, 0.0);
            column[p] = 1.0;
            std::size_t pair = 0;
            for (std::size_t a = 0; a < pigeons; ++a) {
                for (std::size_t b = a + 1; b < pigeons; ++b, ++pair) {
                    if (a == p || b == p) {
                        column[pigeons + (h * pairs) + pair] = 1.0;
                    }
                }
            }
            columns.push_back(std::move(column));
        }
    }
    std::vector<double> lower(pigeons, 1.0);
    lower.resize(rows, -kHighsInf);
    std::vector<double> upper(rows, 1.0);
    return binary_mip(cost, lower, upper, columns);
}

}  // namespace

TEST_CASE("a race whose dual worker exports proves symmetric models right", "[highs][race]") {
    // mip-concurrent #44: the dual worker's symmetry handling and strong dual
    // reductions keep one of many optima, the other seats' keep every one, and
    // all of them share bounds.  No seat may prove a wrong optimum or
    // infeasibility, whichever optimum the dual worker keeps.  The models are
    // small enough that the dual worker often decides them in presolve; that
    // it exports during a race is checked on bell5 (test_highs_race), which
    // no seat solves at its root.
    const DualConfinement confinement = GENERATE(DualConfinement::kStrong, DualConfinement::kAll);
    const bool dual_exports = GENERATE(true, false);
    INFO("dual worker exports " << dual_exports);
    auto portfolio = mip_concurrent::parse_portfolio(mip_concurrent::kDefaultPortfolio);
    REQUIRE(portfolio.has_value());
    std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(*portfolio, 4, 0);
    REQUIRE(configs.front().dual_worker);
    configs.front().exports_bounds = dual_exports;
    // Three of five holes cost 1, so the four pigeons take them and one of
    // the two holes of cost 2: 4! x 2 optima of objective 5.
    const HighsLp feasible = pigeonhole(4, {1, 2, 1, 2, 1});
    const mip_concurrent::RaceResult race = mip_concurrent::race_highs(
        feasible, configs, mip_concurrent::kNoTimeLimit, {}, true, {.relative = 0.0},
        mip_concurrent::BoundSharing::kIntegers, {}, confinement);
    CHECK(race.status == mip_concurrent::RaceStatus::kOptimal);
    CHECK(race.objective == Catch::Approx(5.0));
    CHECK(race.dual_bound <= 5.0 + 1e-9);

    const HighsLp infeasible = pigeonhole(5, {1, 1, 1, 1});
    const mip_concurrent::RaceResult none =
        mip_concurrent::race_highs(infeasible, configs, mip_concurrent::kNoTimeLimit, {}, true, {},
                                   mip_concurrent::BoundSharing::kIntegers, {}, confinement);
    CHECK(none.status == mip_concurrent::RaceStatus::kInfeasible);
}

TEST_CASE("a race sharing bounds refuses a second dual worker that exports", "[highs][race]") {
    // mip-concurrent #44: two exporting dual workers could keep different
    // optima, and the pool would then cut off both.
    auto portfolio = mip_concurrent::parse_portfolio(mip_concurrent::kDefaultPortfolio);
    REQUIRE(portfolio.has_value());
    std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(*portfolio, 2, 0);
    configs[1].dual_worker = true;
    const HighsLp model = pigeonhole(2, {1, 2});
    CHECK_THROWS_AS(mip_concurrent::race_highs(model, configs, mip_concurrent::kNoTimeLimit, {},
                                               true, {}, mip_concurrent::BoundSharing::kIntegers),
                    std::invalid_argument);
    // Importing only, or without bound sharing, both may keep their reductions.
    configs[1].exports_bounds = false;
    CHECK(mip_concurrent::race_highs(model, configs, mip_concurrent::kNoTimeLimit, {}, true, {},
                                     mip_concurrent::BoundSharing::kIntegers)
              .status == mip_concurrent::RaceStatus::kOptimal);
    configs[1].exports_bounds = true;
    CHECK(mip_concurrent::race_highs(model, configs, mip_concurrent::kNoTimeLimit, {}, true, {},
                                     mip_concurrent::BoundSharing::kOff)
              .status == mip_concurrent::RaceStatus::kOptimal);
}
