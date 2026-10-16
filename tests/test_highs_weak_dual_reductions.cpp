// Weak dual reductions on every seat (#46): with
// `presolve_strong_dual_reductions` off (this repository's HiGHS patch),
// presolve keeps every optimal solution, which is what lets the race's
// confined seats run it and still share bounds.  "Keeps" is checked as the
// bound exchange relies on it: every optimum's image in the reduced space
// is feasible there and optimal (a column presolve removed carries no bound
// the exchange shares).  The optima are enumerated on small seeded models
// full of ties, where HiGHS's strong dual reductions do cut some off.

#include "Highs.h"
#include "highs_worker.h"
#include "instances.h"
#include "race.h"

#include <algorithm>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <random>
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
// none (Stage 4's confinement).
enum class Reductions { kAll, kWeak, kNone };

struct Presolved {
    HighsPresolveStatus status = HighsPresolveStatus::kNotPresolved;
    HighsLp reduced;
    presolve::HighsPostsolveStack stack;
};

// HiGHS's MIP presolve of `model`, as a seat runs it, on a fresh thread:
// this one may have run HiGHS at another `threads`.
Presolved presolve_model(const HighsLp& model, Reductions reductions) {
    Presolved presolved;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        highs.setOptionValue("threads", HighsInt{1});
        highs.setOptionValue("random_seed", HighsInt{0});
        if (reductions == Reductions::kWeak) {
            REQUIRE(highs.setOptionValue("presolve_strong_dual_reductions", false) ==
                    HighsStatus::kOk);
        } else if (reductions == Reductions::kNone) {
            REQUIRE(highs.setOptionValue("presolve_rule_off", HighsInt{kDualPresolveRules}) ==
                    HighsStatus::kOk);
        }
        REQUIRE(highs.passModel(model) != HighsStatus::kError);
        REQUIRE(highs.presolve() != HighsStatus::kError);
        presolved.status = highs.getModelPresolveStatus();
        presolved.reduced = highs.getPresolvedLp();
        presolved.reduced.a_matrix_.ensureColwise();
        presolved.stack = highs.getPresolvePostsolveStack();
    }).join();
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

// A small minimisation full of ties: `integers` integer columns, mostly
// binary, then `continuous` continuous ones, costs and coefficients small
// integers, two to four rows of every kind built around a random point, so
// the model is feasible.  Every column has a nonzero.
HighsLp random_mip(std::mt19937& rng, HighsInt integers, HighsInt continuous) {
    const auto pick = [&rng](std::initializer_list<double> values) {
        std::uniform_int_distribution<std::size_t> index(0, values.size() - 1);
        return *(values.begin() + index(rng));
    };
    HighsLp model;
    model.num_col_ = integers + continuous;
    model.num_row_ = static_cast<HighsInt>(pick({2, 3, 3, 4}));
    std::vector<double> point(model.num_col_);
    for (HighsInt col = 0; col < model.num_col_; ++col) {
        const bool integer = col < integers;
        model.col_lower_.push_back(integer ? 0.0 : pick({0.0, -1.0}));
        model.col_upper_.push_back(integer ? pick({1.0, 1.0, 1.0, 2.0, 3.0}) : pick({1.0, 2.0}));
        model.col_cost_.push_back(pick({-1.0, 0.0, 0.0, 1.0, 1.0, 2.0}));
        model.integrality_.push_back(integer ? HighsVarType::kInteger : HighsVarType::kContinuous);
        if (integer) {
            std::uniform_int_distribution<int> value(0, static_cast<int>(model.col_upper_[col]));
            point[col] = value(rng);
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
            std::uniform_int_distribution<HighsInt> row(0, model.num_row_ - 1);
            rows[row(rng)][col] = 1.0;
        }
    }
    for (const std::vector<double>& row : rows) {
        double activity = 0.0;
        for (HighsInt col = 0; col < model.num_col_; ++col) {
            activity += row[col] * point[col];
        }
        const double kind = pick({0.0, 0.0, 1.0, 1.0, 2.0, 3.0});
        const double below = pick({0.0, 1.0});
        const double above = pick({0.0, 1.0});
        // Kinds 0 to 3: <=, >=, an equation, a ranged row.
        double row_lower = activity - below;
        double row_upper = activity + above;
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
    // Every optimum of a pure integer model; for a mixed one, the two ends
    // of each optimal integer assignment's optimal segment of the one
    // continuous column, which keep the whole segment: the image map is
    // affine and the reduced model's rows linear.
    std::vector<std::vector<double>> points;
};

// The optima of `model`, all of whose columns but at most the last are
// integer, by enumeration; the continuous column's range under an integer
// assignment is an interval of the rows, exact here (coefficients 1 or 2,
// halves at most).
Optima enumerate_optima(const HighsLp& model, HighsInt integers) {
    const HighsInt num_col = model.num_col_;
    const bool mixed = integers < num_col;
    Optima optima;
    std::vector<double> point(model.col_lower_.begin(), model.col_lower_.end());
    while (true) {
        std::vector<double> activity(model.num_row_, 0.0);
        double objective = 0.0;
        for (HighsInt col = 0; col < integers; ++col) {
            objective += model.col_cost_[col] * point[col];
            for (HighsInt k = model.a_matrix_.start_[col]; k < model.a_matrix_.start_[col + 1];
                 ++k) {
                activity[model.a_matrix_.index_[k]] += model.a_matrix_.value_[k] * point[col];
            }
        }
        double lower = 0.0;
        double upper = 0.0;
        if (mixed) {
            lower = model.col_lower_[integers];
            upper = model.col_upper_[integers];
        }
        std::vector<double> coefficient(model.num_row_, 0.0);
        if (mixed) {
            for (HighsInt k = model.a_matrix_.start_[integers];
                 k < model.a_matrix_.start_[integers + 1]; ++k) {
                coefficient[model.a_matrix_.index_[k]] = model.a_matrix_.value_[k];
            }
        }
        bool feasible = true;
        for (HighsInt row = 0; row < model.num_row_ && feasible; ++row) {
            const double a = coefficient[row];
            const double row_lower = model.row_lower_[row] - activity[row];
            const double row_upper = model.row_upper_[row] - activity[row];
            if (a == 0.0) {
                feasible = row_lower <= 0.0 && 0.0 <= row_upper;
            } else {
                const double from = a > 0.0 ? row_lower / a : row_upper / a;
                const double to = a > 0.0 ? row_upper / a : row_lower / a;
                lower = std::max(lower, from);
                upper = std::min(upper, to);
                feasible = lower <= upper;
            }
        }
        if (feasible) {
            std::vector<std::vector<double>> ends;
            if (!mixed) {
                ends.push_back(point);
            } else {
                const double cost = model.col_cost_[integers];
                std::vector<double> values;
                if (cost >= 0.0) {
                    values.push_back(lower);
                }
                if (cost <= 0.0) {
                    values.push_back(upper);
                }
                for (const double value : values) {
                    ends.push_back(point);
                    ends.back()[integers] = value;
                }
                objective += cost * ends.front()[integers];
            }
            if (objective < optima.objective) {
                optima.objective = objective;
                optima.points.clear();
            }
            if (objective == optima.objective) {
                optima.points.insert(optima.points.end(), ends.begin(), ends.end());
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
    // Fixed seed: the same 300 models every run, all solved by enumeration.
    std::mt19937 rng = seeded(46);
    int lost_by_all = 0;
    int weak_beyond_none = 0;
    int models = 0;
    for (int i = 0; i < 300; ++i) {
        const HighsInt integers = 3 + (i % 5);
        const HighsInt continuous = i % 3 == 0 ? 1 : 0;
        const HighsLp model = random_mip(rng, integers, continuous);
        const Optima optima = enumerate_optima(model, integers);
        REQUIRE(!optima.points.empty());
        ++models;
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
        weak_beyond_none += reduced_size(weak, model) < reduced_size(none, model) ? 1 : 0;
    }
    INFO(
        std::format("{} models: the strong reductions lost an optimum on {}, the weak ones "
                    "reduced beyond none on {}",
                    models, lost_by_all, weak_beyond_none));
    // The check has teeth: HiGHS's strong reductions do lose optima here,
    CHECK(lost_by_all > 0);
    // and the weak ones are not the empty set.
    CHECK(weak_beyond_none > 0);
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
