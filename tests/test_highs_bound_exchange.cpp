// HiGHS's bound exchange, this repository's HiGHS patch (#25, #28, #29, #34,
// #43),
// driven directly: the test owns the hook's version counter and plain
// vectors in place of a bound pool, and changes them from HiGHS's own
// callbacks, on the solver's thread, so when a change lands is fixed by the
// solver's sequence of events, not by timing.  Every solve is single-threaded
// with a fixed seed and no symmetry detection (the race keeps symmetry to
// its one worker that does not export).
//
// Validity is judged on the original model: an exported bound must hold for
// every solution better than the incumbent the exporting solver held then.
// The reference solutions are an optimum of the same solve without the hook
// (the hook leaves the search unchanged, which each test checks by the node
// count), so the optimum lies in every reduced space that solve presolved
// to, and the solutions the hooked solve itself found later.

#include "feasibility.h"
#include "Highs.h"
#include "highs_exchange.h"
#include "highs_run.h"
#include "highs_worker.h"
#include "instances.h"
#include "presolve/HighsPostsolveStack.h"

#include <algorithm>
#include <atomic>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

const std::string kInstancesDir = kInstancesPath;
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kTol = 1e-6;
#ifdef __APPLE__
// Linux is the reference platform, where the premise of the case that needs
// an incumbent worse than lseu's optimum at the pull always holds.  Under
// libc++ on arm64 HiGHS's dives may reach the optimum between the first
// plunge and the pull (seen on flugpl, the case's model before #120; not yet
// checked on lseu); the case then skips rather than fails.
constexpr const char* kPathDiffers =
    "HiGHS's search on lseu found the optimum before the pull (macOS)";
#endif

HighsLp read(const std::string& name) {
    auto model = mip_concurrent::read_model(kInstancesDir + "/" + name);
    REQUIRE(model.has_value());
    return *model;
}

bool is_integer(const HighsLp& model, HighsInt col) {
    return model.integrality_[col] != HighsVarType::kContinuous;
}

// ── Hand-built models, one presolve transform each ──

struct Col {
    double lower;
    double upper;
    double cost;
    bool integer;
};

struct Row {
    double lower;
    double upper;
    std::vector<double> coefs;  // dense, one per column
};

HighsLp make_mip(const std::vector<Col>& cols, const std::vector<Row>& rows) {
    HighsLp model;
    model.num_col_ = static_cast<HighsInt>(cols.size());
    model.num_row_ = static_cast<HighsInt>(rows.size());
    model.sense_ = ObjSense::kMinimize;
    model.a_matrix_.format_ = MatrixFormat::kColwise;
    model.a_matrix_.num_col_ = model.num_col_;
    model.a_matrix_.num_row_ = model.num_row_;
    model.a_matrix_.start_ = {0};
    for (std::size_t j = 0; j < cols.size(); ++j) {
        model.col_lower_.push_back(cols[j].lower);
        model.col_upper_.push_back(cols[j].upper);
        model.col_cost_.push_back(cols[j].cost);
        model.integrality_.push_back(cols[j].integer ? HighsVarType::kInteger
                                                     : HighsVarType::kContinuous);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].coefs[j] != 0.0) {
                model.a_matrix_.index_.push_back(static_cast<HighsInt>(i));
                model.a_matrix_.value_.push_back(rows[i].coefs[j]);
            }
        }
        model.a_matrix_.start_.push_back(static_cast<HighsInt>(model.a_matrix_.index_.size()));
    }
    for (const Row& row : rows) {
        model.row_lower_.push_back(row.lower);
        model.row_upper_.push_back(row.upper);
    }
    return model;
}

// `cols` and `rows` with six general integer columns appended and three
// dense rows over every column, with coefficients `link` for the given
// columns (zero for the rest), so that presolve cannot solve the model
// outright and keeps the columns under test.
HighsLp padded(std::vector<Col> cols, std::vector<Row> rows, const std::vector<double>& link) {
    constexpr std::size_t kPad = 6;
    const std::size_t given = cols.size();
    for (std::size_t p = 0; p < kPad; ++p) {
        cols.push_back({0.0, 9.0, p % 2 == 0 ? -3.0 - static_cast<double>(p) : 2.0, true});
    }
    for (Row& row : rows) {
        row.coefs.resize(cols.size(), 0.0);
    }
    const std::vector<std::vector<double>> pad = {{3.0, 5.0, 7.0, 11.0, 13.0, 17.0},
                                                  {7.0, -4.0, 9.0, 5.0, -6.0, 8.0},
                                                  {5.0, 9.0, -3.0, 4.0, 8.0, -7.0}};
    const std::vector<std::pair<double, double>> sides = {
        {-kInf, 61.0}, {9.0, kInf}, {-11.0, 37.0}};
    for (std::size_t i = 0; i < pad.size(); ++i) {
        Row row{sides[i].first, sides[i].second, std::vector<double>(cols.size(), 0.0)};
        for (std::size_t j = 0; j < given; ++j) {
            row.coefs[j] = link[j] * static_cast<double>(i + 1);
        }
        for (std::size_t p = 0; p < kPad; ++p) {
            row.coefs[given + p] = pad[i][p];
        }
        rows.push_back(std::move(row));
    }
    return make_mip(cols, rows);
}

// A model, the original column presolve should transform, and the map x =
// scale * x' + constant it should compose; a merged column is unmapped.
struct Transform {
    const char* name;
    HighsLp model;
    HighsInt col;
    bool mapped = true;
    double scale = 1.0;
    double constant = 0.0;
};

std::vector<Transform> transforms() {
    const Col integer{0.0, 10.0, -1.0, true};
    const Col continuous{0.0, 10.0, -1.0, false};
    return {
        // scaleMIP: y's coefficients are a quarter of each row's largest
        // continuous one, so y = 4 y'.
        {"continuous scaling",
         make_mip({integer, integer, continuous, {0.0, 10.0, 1.0, false}},
                  {{-kInf, 5.0, {1.0, 0.0, 0.25, 1.0}},
                   {1.0, kInf, {0.0, 1.0, 0.25, 1.0}},
                   {-kInf, 3.0, {1.0, 1.0, 0.25, -1.0}}}),
         2, true, 4.0},
        // An equation over integers with one continuous column of
        // coefficient 0.75: y = (4/3) y', y' implied integer, a scale no
        // power of two.
        {"continuous to implied integer",
         make_mip({integer, {0.0, 10.0, -2.0, true}, continuous},
                  {{7.0, 7.0, {2.0, 3.0, 0.75}}, {-kInf, 8.0, {1.0, 1.0, 1.0}}}),
         2, true, 4.0 / 3.0},
        // 2a + 4b + 3c = 12: c = 2 c'.
        {"integer substitution",
         padded({integer, integer, integer}, {{12.0, 12.0, {2.0, 4.0, 3.0}}}, {1.0, 2.0, 1.0}), 2,
         true, 2.0},
        // x in [2, 10], x + y <= 3 with y >= 0: presolve tightens x to
        // [2, 3] and then shifts it, x = x' + 2.  HiGHS shifts only an
        // integer column of unit range (HPresolve's column pass).
        {"integer shift",
         padded({{2.0, 10.0, -1.0, true}, integer}, {{-kInf, 3.0, {1.0, 1.0}}}, {2.0, 1.0}), 0,
         true, 1.0, 2.0},
        // x in [-10, -2], -x + y <= 3 with y >= 0: tightened to [-3, -2],
        // then x = -x' - 2.
        {"integer negation",
         padded({{-10.0, -2.0, 1.0, true}, integer}, {{-kInf, 3.0, {-1.0, 1.0}}}, {2.0, 1.0}), 0,
         true, -1.0, -2.0},
        // x and y have the same column and cost: merged into x' = x + y.
        {"duplicate columns",
         padded({{0.0, 5.0, -1.0, true}, {0.0, 5.0, -1.0, true}, {0.0, 5.0, 2.0, true}},
                {{2.0, kInf, {1.0, 1.0, 1.0}}, {-kInf, 3.0, {1.0, 1.0, -1.0}}}, {1.0, 1.0, 3.0}),
         0, false},
    };
}

// ── #25: the postsolve stack's record against an oracle ──

struct Presolved {
    presolve::HighsPostsolveStack stack;
    HighsLp reduced;
};

// HiGHS's MIP presolve of `model`, as the solve runs it.
// With `confined`, at the options `set_options` solves with.
Presolved presolve_model(const HighsLp& model, bool confined = false) {
    Presolved presolved;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        highs.setOptionValue("threads", HighsInt{1});
        highs.setOptionValue("random_seed", HighsInt{0});
        if (confined) {
            highs.setOptionValue("presolve_rule_off", HighsInt{mip_concurrent::kDualPresolveRules});
        }
        REQUIRE(highs.passModel(model) != HighsStatus::kError);
        REQUIRE(highs.presolve() != HighsStatus::kError);
        presolved.stack = highs.getPresolvePostsolveStack();
        presolved.reduced = highs.getPresolvedLp();
    }).join();
    return presolved;
}

// Checks the record of every kept column against the postsolve stack's own
// mapping of points into the reduced space: a mapped column's map x = s * x'
// + c takes every point's value x to its image x' = (x - c) / s, exactly
// under a +-1 scale or a power of two (the points are multiples of 1/16 well
// below 2^10, so any composition of integral shifts reaches them exactly),
// else to within a relative 1e-12 (the composed map against the postsolve
// stack's one transform at a time); an unmapped one changes the value for
// some point (two generic points suffice: x' = x + s * x_dup equals x on at
// most one value of x_dup, positive in one point and nonpositive in the
// other).  Checks the inverse map against origColIndex.  Returns the
// original columns presolve moved.
std::vector<HighsInt> check_record(const HighsLp& model, Presolved& presolved) {
    const HighsInt num_col = model.num_col_;
    std::vector<std::vector<double>> points(2, std::vector<double>(num_col));
    for (HighsInt j = 0; j < num_col; ++j) {
        points[0][j] = 0.375 + (0.125 * (j % 7));
        points[1][j] = -1.25 + (0.3125 * (j % 5));
    }
    std::vector<std::vector<double>> images;
    images.reserve(points.size());
    for (const std::vector<double>& point : points) {
        images.push_back(presolved.stack.getReducedPrimalSolution(point));
    }
    std::vector<HighsInt> inverse;
    presolved.stack.getOrigToReducedColMap(inverse);
    REQUIRE(inverse.size() == static_cast<std::size_t>(num_col));
    REQUIRE(std::ranges::count(inverse, -1) == num_col - presolved.reduced.num_col_);

    std::vector<HighsInt> transformed;
    for (HighsInt col = 0; col < presolved.reduced.num_col_; ++col) {
        const HighsInt orig = presolved.stack.getOrigColIndex(col);
        REQUIRE(inverse[orig] == col);
        bool moved = false;
        for (std::size_t p = 0; p < points.size(); ++p) {
            moved = moved || images[p][col] != points[p][orig];
        }
        INFO("column " << orig);
        if (presolved.stack.isOrigColUnmapped(orig)) {
            REQUIRE(moved);
        } else {
            const double scale = presolved.stack.getOrigColScale(orig);
            const double constant = presolved.stack.getOrigColConstant(orig);
            int exponent = 0;
            const bool exact = std::frexp(std::abs(scale), &exponent) == 0.5;
            if (is_integer(model, orig)) {
                REQUIRE(scale == std::round(scale));
                REQUIRE(constant == std::round(constant));
            }
            for (std::size_t p = 0; p < points.size(); ++p) {
                const double image = (points[p][orig] - constant) / scale;
                if (exact) {
                    REQUIRE(images[p][col] == image);
                } else {
                    REQUIRE(images[p][col] == Catch::Approx(image).epsilon(1e-12));
                }
            }
        }
        if (moved) {
            transformed.push_back(orig);
        }
    }
    return transformed;
}

// ── Solves with the hook ──

using PullBounds =
    std::function<void(std::vector<HighsInt>&, std::vector<double>&, std::vector<double>&)>;

struct Setup {
    bool presolve = true;
    bool export_bounds = true;
    // Continuous columns' bounds exported too, exactly (#43, #63).
    bool continuous = false;
    // The hook's import filter (#63): 0 applies any tightening.
    double strengthening = 0.0;
    // Off for the dual worker, which keeps its dual reductions.
    bool confined = true;
    // Off where a restart's setup export would blur which point exported.
    bool restart = true;
    // Off where a case needs an incumbent worse than the optimum at the
    // first plunge: HiGHS v1.16's root sub-MIPs (RENS, reduced cost, RINS)
    // find flugpl's optimum before it, and may other small models'.
    bool sub_mips = true;
    const std::atomic<std::uint64_t>* version = nullptr;
    PullBounds pull;
    // Called at the first plunge's user-solution query, with its output.
    std::function<void(const HighsCallbackOutput&)> at_first_plunge;
    // Called at each of the root node's query points (#45), with its output.
    std::function<void(const HighsCallbackOutput&)> at_root;
};

// One call of `export_bounds`, with the key (sense * objective) of the
// solver's incumbent then, +inf for none.
struct Export {
    double incumbent_key = kInf;
    std::vector<HighsInt> cols;
    std::vector<double> lower;
    std::vector<double> upper;
};

struct Found {
    double key = kInf;
    std::vector<double> x;
};

enum class Event { kRoot, kFirstPlunge, kPull, kExport, kFound };

struct Run {
    HighsModelStatus status = HighsModelStatus::kNotset;
    double objective = 0.0;
    std::vector<double> solution;
    std::int64_t nodes = 0;
    double dual_bound = 0.0;
    HighsExternalExchange stats;
    std::vector<Export> exports;
    std::vector<Found> found;
    std::vector<Event> log;
};

void set_options(Highs& highs, bool presolve, bool confined = true) {
    highs.setOptionValue("output_flag", false);
    highs.setOptionValue("threads", HighsInt{1});
    highs.setOptionValue("random_seed", HighsInt{0});
    mip_concurrent::cpu_long_lived(highs).value();
    // As the race confines every exporter (`confine_dual_reductions`): an
    // export resting on a dual reduction is what these tests must catch.
    highs.setOptionValue("mip_detect_symmetry", false);
    if (confined) {
        highs.setOptionValue("presolve_rule_off", HighsInt{mip_concurrent::kDualPresolveRules});
    }
    highs.setOptionValue("presolve", presolve ? "on" : "off");
}

// Solves `model` single-threaded on a thread of its own (HiGHS's scheduler
// is thread-local) with the bound hook `setup` describes.
Run solve(const HighsLp& model, const Setup& setup) {
    Run run;
    const double sense = model.sense_ == ObjSense::kMinimize ? 1.0 : -1.0;
    std::jthread([&] {
        Highs highs;
        set_options(highs, setup.presolve, setup.confined);
        highs.setOptionValue("mip_allow_restart", setup.restart);
        for (const char* option : {"mip_heuristic_run_rens", "mip_heuristic_run_root_reduced_cost",
                                   "mip_heuristic_run_rins"}) {
            highs.setOptionValue(option, setup.sub_mips);
        }
        if (highs.passModel(model) == HighsStatus::kError) {
            return;
        }
        bool plunged = false;
        highs.setCallback([&](int type, const std::string& /*message*/,
                              const HighsCallbackOutput* out, HighsCallbackInput* /*in*/,
                              void* /*data*/) {
            if (type == kCallbackMipImprovingSolution) {
                run.found.push_back({sense * out->objective_function_value, out->mip_solution});
                run.log.push_back(Event::kFound);
            } else if (type == kCallbackMipUserSolution &&
                       out->external_solution_query_origin >=
                           kExternalMipSolutionQueryOriginEvaluateRootNode0 &&
                       out->external_solution_query_origin <=
                           kExternalMipSolutionQueryOriginEvaluateRootNode4) {
                run.log.push_back(Event::kRoot);
                if (setup.at_root) {
                    setup.at_root(*out);
                }
            } else if (type == kCallbackMipUserSolution && !plunged &&
                       out->external_solution_query_origin ==
                           kExternalMipSolutionQueryOriginBeforeDive) {
                plunged = true;
                run.log.push_back(Event::kFirstPlunge);
                if (setup.at_first_plunge) {
                    setup.at_first_plunge(*out);
                }
            }
        });
        highs.startCallback(kCallbackMipImprovingSolution);
        highs.startCallback(kCallbackMipUserSolution);
        HighsExternalExchange hook;
        if (setup.export_bounds) {
            hook.export_bounds = [&](const std::vector<HighsInt>& cols,
                                     const std::vector<double>& lower,
                                     const std::vector<double>& upper) {
                const double key = run.found.empty() ? kInf : run.found.back().key;
                run.exports.push_back({key, cols, lower, upper});
                run.log.push_back(Event::kExport);
            };
            hook.export_continuous = setup.continuous;
        }
        hook.bound_strengthening = setup.strengthening;
        hook.bound_version = setup.version;
        if (setup.pull) {
            hook.pull_bounds = [&](std::vector<HighsInt>& cols, std::vector<double>& lower,
                                   std::vector<double>& upper) {
                run.log.push_back(Event::kPull);
                setup.pull(cols, lower, upper);
            };
        }
        highs.setExternalExchange(std::move(hook));
        if (highs.run() == HighsStatus::kError) {
            return;
        }
        run.status = highs.getModelStatus();
        run.objective = highs.getInfo().objective_function_value;
        run.solution = highs.getSolution().col_value;
        run.nodes = highs.getInfo().mip_node_count;
        run.dual_bound = highs.getInfo().mip_dual_bound;
        run.stats = highs.getExternalExchange();
    }).join();
    REQUIRE(run.status != HighsModelStatus::kNotset);
    return run;
}

Run idle_run(const HighsLp& model, bool presolve, bool sub_mips = true) {
    Setup setup;
    setup.presolve = presolve;
    setup.sub_mips = sub_mips;
    setup.export_bounds = false;
    return solve(model, setup);
}

// Every bound of `exported` on the original model: on an integer column,
// integral, on a continuous one only if `continuous`, within the column's
// bounds and tighter than them, each column once; and holding for each of
// `solutions` better than the incumbent then.
void check_valid(const HighsLp& model, const Export& exported,
                 const std::vector<const Found*>& solutions, bool continuous) {
    REQUIRE(exported.cols.size() == exported.lower.size());
    REQUIRE(exported.cols.size() == exported.upper.size());
    std::vector<HighsInt> cols = exported.cols;
    std::ranges::sort(cols);
    REQUIRE(std::ranges::adjacent_find(cols) == cols.end());
    const double margin = kTol * std::max(1.0, std::abs(exported.incumbent_key));
    for (std::size_t k = 0; k < exported.cols.size(); ++k) {
        const HighsInt col = exported.cols[k];
        const double lower = exported.lower[k];
        const double upper = exported.upper[k];
        INFO("column " << col << " [" << lower << ", " << upper << "]");
        REQUIRE(col >= 0);
        REQUIRE(col < model.num_col_);
        REQUIRE((continuous || is_integer(model, col)));
        REQUIRE(lower <= upper);
        REQUIRE(lower >= model.col_lower_[col]);
        REQUIRE(upper <= model.col_upper_[col]);
        REQUIRE((lower > model.col_lower_[col] || upper < model.col_upper_[col]));
        if (is_integer(model, col)) {
            REQUIRE((!std::isfinite(lower) || lower == std::round(lower)));
            REQUIRE((!std::isfinite(upper) || upper == std::round(upper)));
        }
        for (const Found* solution : solutions) {
            if (solution->key < exported.incumbent_key - margin) {
                INFO("solution key " << solution->key << ", incumbent then "
                                     << exported.incumbent_key);
                REQUIRE(solution->x[col] >= lower - kTol);
                REQUIRE(solution->x[col] <= upper + kTol);
            }
        }
    }
}

double key_of(const HighsLp& model, double objective) {
    return (model.sense_ == ObjSense::kMinimize ? 1.0 : -1.0) * objective;
}

// How many of the integer columns' bounds (each lower and each upper one)
// are strictly tighter than the model's own once rounded.
std::int64_t tighter_than_model(const HighsLp& model, const std::vector<HighsInt>& cols,
                                const std::vector<double>& lower,
                                const std::vector<double>& upper) {
    std::int64_t tighter = 0;
    for (std::size_t k = 0; k < cols.size(); ++k) {
        tighter +=
            static_cast<std::int64_t>(std::ceil(lower[k] - kTol) > model.col_lower_[cols[k]]);
        tighter +=
            static_cast<std::int64_t>(std::floor(upper[k] + kTol) < model.col_upper_[cols[k]]);
    }
    return tighter;
}

// The runs with presolve of `check_exports`: without and with the hook.
struct Checked {
    Run idle;
    Run run;
};

// Every export of a run on `model`, with presolve and without, against the
// optimum and every solution found after it.  Each setting's optimum is
// solved for once and serves both runs: a run is checked against its own
// setting's optimum and the other's, an optimum its own reductions did not
// choose, which may be another of several.  With `continuous`, the runs
// export continuous columns' bounds too.
Checked check_exports(const HighsLp& model, bool continuous = false) {
    std::vector<Run> idle;  // indexed by the presolve setting
    std::vector<Found> optima;
    idle.reserve(2);
    optima.reserve(2);  // `later` points into it
    Checked checked;
    for (const bool presolve : {false, true}) {
        INFO((presolve ? "with presolve" : "without presolve"));
        idle.push_back(idle_run(model, presolve));
        REQUIRE(idle.back().status == HighsModelStatus::kOptimal);
        REQUIRE(idle.back().stats.bound_exports == 0);
        optima.push_back({key_of(model, idle.back().objective), idle.back().solution});
        REQUIRE(is_feasible(model, optima.back().x));
    }

    for (const bool presolve : {false, true}) {
        INFO((presolve ? "with presolve" : "without presolve"));
        const Run& own = idle[static_cast<std::size_t>(presolve)];
        Setup setup;
        setup.presolve = presolve;
        setup.continuous = continuous;
        Run run = solve(model, setup);
        // Exporting leaves the search as it was.
        REQUIRE(run.nodes == own.nodes);
        REQUIRE(run.objective == Catch::Approx(own.objective));
        REQUIRE(std::cmp_equal(run.stats.bound_exports, run.exports.size()));
        std::int64_t exported = 0;
        for (const Export& e : run.exports) {
            exported += static_cast<std::int64_t>(e.cols.size());
        }
        REQUIRE(run.stats.bounds_exported == exported);
        REQUIRE(run.stats.root_bounds_exported <= run.stats.bounds_exported);
        REQUIRE(run.stats.bound_pulls == 0);

        // Each export against both optima and every solution found after
        // it, walking the log backwards.
        std::size_t found = 0;
        std::size_t exports = 0;
        std::vector<const Found*> later{&optima.front(), &optima.back()};
        for (auto event = run.log.rbegin(); event != run.log.rend(); ++event) {
            if (*event == Event::kFound) {
                ++found;
                later.push_back(&run.found[run.found.size() - found]);
            } else if (*event == Event::kExport) {
                ++exports;
                check_valid(model, run.exports[run.exports.size() - exports], later, continuous);
            }
        }
        REQUIRE(exports == run.exports.size());
        if (presolve) {
            checked = {own, std::move(run)};
        }
    }
    return checked;
}

}  // namespace

TEST_CASE("presolve records the columns it transforms, and the inverse map",
          "[highs][bounds][presolve]") {
    SECTION("hand-built models, one transform each") {
        for (Transform& t : transforms()) {
            INFO(t.name);
            Presolved presolved = presolve_model(t.model);
            const std::vector<HighsInt> transformed = check_record(t.model, presolved);
            REQUIRE(std::ranges::find(transformed, t.col) != transformed.end());
            REQUIRE(presolved.stack.isOrigColUnmapped(t.col) == !t.mapped);
            if (t.mapped) {
                REQUIRE(presolved.stack.getOrigColScale(t.col) ==
                        Catch::Approx(t.scale).epsilon(1e-12));
                REQUIRE(presolved.stack.getOrigColConstant(t.col) == t.constant);
            }
        }
    }
    SECTION("bundled instances") {
        const std::string name =
            GENERATE("flugpl.mps", "lseu.mps", "gt2.mps", "gesa2.mps", "egout.mps", "bell5.mps");
        INFO(name);
        const HighsLp model = read(name);
        Presolved presolved = presolve_model(model);
        check_record(model, presolved);
    }
}

// Two cases, so ctest runs gesa2, which takes most of the time, beside the
// rest: as one case of 18 s, the set ran past ctest's 120 s timeout under
// two parallel ctest runs and a build.  Continuous columns' bounds are
// exported too (#43), so both kinds are checked.
TEST_CASE("exported bounds are valid on the original model", "[highs][bounds][export]") {
    const std::string name =
        GENERATE("flugpl.mps", "bell5.mps", "lseu.mps", "gt2.mps", "rgn.mps", "egout.mps");
    INFO(name);
    check_exports(read(name), true);
}

TEST_CASE("exported bounds are valid on the original model of gesa2", "[highs][bounds][export]") {
    check_exports(read("gesa2.mps"), true);
}

TEST_CASE("bounds travel through scaling and substitution", "[highs][bounds]") {
    // Column t.col of each model presolve scales (and, for the implied
    // integer, makes integral), or substitutes x = 2 x'.  Exports, the
    // continuous ones included, are valid on the original model.  Bounds
    // pulled on it half a unit either side of the optimum's value reach the
    // reduced column through the map and, rounded where it is integral
    // there, keep the optimum.
    const std::string name =
        GENERATE("continuous scaling", "continuous to implied integer", "integer substitution");
    INFO(name);
    const std::vector<Transform> all = transforms();
    const Transform& t = *std::ranges::find(all, name, &Transform::name);
    const HighsLp& model = t.model;
    // The solves' own (confined) presolve applies the transform.
    const Presolved presolved = presolve_model(model, true);
    REQUIRE_FALSE(presolved.stack.isOrigColUnmapped(t.col));
    REQUIRE(presolved.stack.getOrigColScale(t.col) == Catch::Approx(t.scale).epsilon(1e-12));
    const Checked checked = check_exports(model, true);
    REQUIRE(checked.idle.status == HighsModelStatus::kOptimal);

    const double value = checked.idle.solution[t.col];
    const std::atomic<std::uint64_t> version{1};
    Setup setup;
    setup.export_bounds = false;
    setup.version = &version;
    setup.pull = [&](std::vector<HighsInt>& cols, std::vector<double>& lower,
                     std::vector<double>& upper) {
        cols = {t.col};
        lower = {value - 0.5};
        upper = {value + 0.5};
    };
    const Run run = solve(model, setup);
    REQUIRE(run.stats.bound_pulls == 1);
    REQUIRE(run.stats.bounds_imported >= 1);
    REQUIRE(run.stats.bound_import_infeasible == 0);
    REQUIRE(run.status == HighsModelStatus::kOptimal);
    REQUIRE(is_feasible(model, run.solution));
    REQUIRE(run.solution[t.col] >= value - 0.5 - kTol);
    REQUIRE(run.solution[t.col] <= value + 0.5 + kTol);
    REQUIRE(run.objective == Catch::Approx(checked.idle.objective));
}

TEST_CASE("a known optimum survives the import of every bound exported before it",
          "[highs][bounds][import]") {
    // Every bound a run exported, continuous ones included, while its
    // incumbent was worse than the optimum holds for the optimum; imported
    // all at once, tightest per column, into a solve with presolve and one
    // without, they leave the optimum's objective reachable.
    const std::string name = GENERATE("egout.mps", "bell5.mps");
    INFO(name);
    const HighsLp model = read(name);
    const Run idle = idle_run(model, true);
    REQUIRE(idle.status == HighsModelStatus::kOptimal);
    const double optimum = key_of(model, idle.objective);
    Setup exporting;
    exporting.continuous = true;
    const Run run = solve(model, exporting);
    std::vector<double> lower = model.col_lower_;
    std::vector<double> upper = model.col_upper_;
    std::size_t continuous = 0;
    for (const Export& e : run.exports) {
        if (!(e.incumbent_key > optimum + (kTol * std::max(1.0, std::abs(optimum))))) {
            continue;
        }
        for (std::size_t k = 0; k < e.cols.size(); ++k) {
            const HighsInt col = e.cols[k];
            continuous += static_cast<std::size_t>(!is_integer(model, col));
            lower[col] = std::max(lower[col], e.lower[k]);
            upper[col] = std::min(upper[col], e.upper[k]);
        }
    }
    REQUIRE(continuous > 0);
    std::vector<HighsInt> cols;
    for (HighsInt col = 0; col < model.num_col_; ++col) {
        INFO("column " << col);
        REQUIRE(idle.solution[col] >= lower[col] - kTol);
        REQUIRE(idle.solution[col] <= upper[col] + kTol);
        if (lower[col] > model.col_lower_[col] || upper[col] < model.col_upper_[col]) {
            cols.push_back(col);
        }
    }
    for (const bool presolve : {false, true}) {
        INFO((presolve ? "with presolve" : "without presolve"));
        const std::atomic<std::uint64_t> version{1};
        Setup setup;
        setup.presolve = presolve;
        setup.export_bounds = false;
        setup.version = &version;
        setup.pull = [&](std::vector<HighsInt>& pulled, std::vector<double>& pulled_lower,
                         std::vector<double>& pulled_upper) {
            for (const HighsInt col : cols) {
                pulled.push_back(col);
                pulled_lower.push_back(lower[col]);
                pulled_upper.push_back(upper[col]);
            }
        };
        const Run imported = solve(model, setup);
        REQUIRE(imported.stats.bound_pulls == 1);
        REQUIRE(imported.stats.bound_import_infeasible == 0);
        REQUIRE(imported.status == HighsModelStatus::kOptimal);
        REQUIRE(is_feasible(model, imported.solution));
        REQUIRE(imported.objective == Catch::Approx(idle.objective));
    }
}

TEST_CASE("bounds travel through a shift and a negation", "[highs][bounds]") {
    // Column 0 of each model presolve shifts or negates, after tightening
    // its bounds.  Its global bounds are exported mapped onto the original
    // column, valid there and tighter than the model's.  Bounds pulled on it
    // half a unit either side of the optimum's value reach the reduced
    // column mapped and fix it there once rounded; a negation that kept
    // lower and upper in place would turn them into an empty range.
    const std::string name = GENERATE("integer shift", "integer negation");
    INFO(name);
    const std::vector<Transform> all = transforms();
    const Transform& t = *std::ranges::find(all, name, &Transform::name);
    REQUIRE(t.mapped);
    const HighsLp& model = t.model;
    const HighsInt col = t.col;
    const Checked checked = check_exports(model);
    REQUIRE(checked.idle.status == HighsModelStatus::kOptimal);
    bool exported = false;
    for (const Export& e : checked.run.exports) {
        for (std::size_t k = 0; k < e.cols.size(); ++k) {
            exported =
                exported || (e.cols[k] == col &&
                             tighter_than_model(model, {col}, {e.lower[k]}, {e.upper[k]}) > 0);
        }
    }
    REQUIRE(exported);

    const double value = std::round(checked.idle.solution[col]);
    const std::atomic<std::uint64_t> version{1};
    Setup setup;
    setup.export_bounds = false;
    setup.version = &version;
    setup.pull = [&](std::vector<HighsInt>& cols, std::vector<double>& lower,
                     std::vector<double>& upper) {
        cols = {col};
        lower = {value - 0.5};
        upper = {value + 0.5};
    };
    const Run run = solve(model, setup);
    REQUIRE(run.stats.bound_pulls == 1);
    REQUIRE(run.stats.bounds_imported >= 1);
    REQUIRE(run.stats.bound_import_infeasible == 0);
    REQUIRE(run.status == HighsModelStatus::kOptimal);
    REQUIRE(is_feasible(model, run.solution));
    REQUIRE(run.solution[col] == Catch::Approx(value).margin(kTol));
    REQUIRE(run.objective == Catch::Approx(checked.idle.objective));
}

TEST_CASE("a column presolve shifted or negated and then fixed exports its original value",
          "[highs][bounds][export]") {
    // x in [-3, -2] and y in [1, 2] with x + y >= -1, y - x <= 4 and
    // x + y <= -1 hold only at x = -2, y = 1, yet no row alone tightens a
    // bound.  Presolve negates x (x = -x' - 2) and shifts y (y = y' + 1), as
    // it does every integer column of unit range, then probing on the binary
    // x' fixes it and propagation fixes y': both are removed as fixed at
    // x' = 0, y' = 0, and each value travels through its column's map onto
    // the original one.  (An all-integer equation such as 2 x + 3 y = -1
    // fixes x in the row pass, before the column pass maps it.)
    const HighsLp model =
        padded({{-3.0, -2.0, -1.0, true}, {1.0, 2.0, -3.0, true}, {-4.0, 1.0, 0.0, true}},
               {{-1.0, kInf, {1.0, 1.0, 0.0}},
                {-kInf, 4.0, {-1.0, 1.0, 0.0}},
                {-kInf, -1.0, {1.0, 1.0, 0.0}}},
               {-1.0, -1.0, 2.0});
    struct Fixed {
        HighsInt col;
        double scale;
        double constant;
        double value;
    };
    const std::vector<Fixed> expected = {{0, -1.0, -2.0, -2.0}, {1, 1.0, 1.0, 1.0}};
    const Presolved presolved = presolve_model(model, true);
    REQUIRE(presolved.reduced.num_col_ > 0);
    const auto& removed = presolved.stack.getRemovedFixedOrigCols();
    for (const Fixed& f : expected) {
        INFO("column " << f.col);
        REQUIRE_FALSE(presolved.stack.isOrigColUnmapped(f.col));
        REQUIRE(presolved.stack.getOrigColScale(f.col) == f.scale);
        REQUIRE(presolved.stack.getOrigColConstant(f.col) == f.constant);
        const auto entry = std::ranges::find(removed, f.col, &std::pair<HighsInt, double>::first);
        REQUIRE(entry != removed.end());
        REQUIRE((f.scale * entry->second) + f.constant == f.value);
    }

    // Valid on the original model (check_exports), and at the model's only
    // feasible values of the two columns, from presolve's export.
    const Checked checked = check_exports(model);
    REQUIRE_FALSE(checked.run.exports.empty());
    const Export& from_presolve = checked.run.exports.front();
    REQUIRE(from_presolve.incumbent_key == kInf);
    for (const Fixed& f : expected) {
        INFO("column " << f.col);
        REQUIRE(checked.idle.solution[f.col] == Catch::Approx(f.value).margin(kTol));
        const auto at = std::ranges::find(from_presolve.cols, f.col);
        REQUIRE(at != from_presolve.cols.end());
        const auto k = static_cast<std::size_t>(at - from_presolve.cols.begin());
        REQUIRE(from_presolve.lower[k] == f.value);
        REQUIRE(from_presolve.upper[k] == f.value);
    }
}

TEST_CASE("the root node exports what it tightens before the first plunge",
          "[highs][bounds][export]") {
    // On lseu the root's own propagation and reduced-cost fixing tighten
    // bounds; they leave at the root's query points (#45).  An export at a
    // later point is logged before that point's callback, so it lies between
    // the first and the last root event; the export after the root (#28)
    // follows the last.  Restarts are off: a restart's setup exports too,
    // between root events.  check_exports validates them with the rest.
    const HighsLp model = read("lseu.mps");
    Setup setup;
    setup.restart = false;
    const Run run = solve(model, setup);
    REQUIRE(run.status == HighsModelStatus::kOptimal);
    REQUIRE(run.stats.root_bounds_exported > 0);
    REQUIRE(run.stats.root_bounds_exported <= run.stats.bounds_exported);
    const auto first_root = std::ranges::find(run.log, Event::kRoot);
    const auto last_root = std::ranges::find_last(run.log, Event::kRoot).begin();
    REQUIRE(first_root < last_root);
    REQUIRE(std::find(first_root, last_root, Event::kExport) != last_root);
}

TEST_CASE("the dual/symmetry worker's hook exports nothing", "[highs][bounds][export]") {
    const HighsLp model = read("gt2.mps");
    const std::atomic<std::uint64_t> version{0};
    Setup setup;
    setup.export_bounds = false;
    setup.version = &version;
    setup.pull = [](std::vector<HighsInt>& /*cols*/, std::vector<double>& /*lower*/,
                    std::vector<double>& /*upper*/) {};
    const Run run = solve(model, setup);
    REQUIRE(run.status == HighsModelStatus::kOptimal);
    REQUIRE(run.exports.empty());
    REQUIRE(run.stats.bound_exports == 0);
    REQUIRE(run.stats.bounds_exported == 0);
    // The version never moved, so nothing was pulled either.
    REQUIRE(run.stats.bound_pulls == 0);
}

TEST_CASE("a bound imported mid-solve tightens the worker's global domain",
          "[highs][bounds][import]") {
    // On lseu HiGHS holds an incumbent worse than the optimum at its first
    // plunge and finds better ones after it.  There the test fixes every
    // integer column to the optimum's value; without presolve every integer
    // column is its own reduced one.  (Not flugpl: on HiGHS v1.16 its first
    // plunge reaches the optimum itself, before the main loop's import, #120.)
    const HighsLp model = read("lseu.mps");
    const Run idle = idle_run(model, false, false);
    REQUIRE(idle.status == HighsModelStatus::kOptimal);
    std::vector<HighsInt> cols;
    std::vector<double> values;
    for (HighsInt col = 0; col < model.num_col_; ++col) {
        if (is_integer(model, col)) {
            cols.push_back(col);
            values.push_back(std::round(idle.solution[col]));
        }
    }
    const std::int64_t tighter = tighter_than_model(model, cols, values, values);
    REQUIRE(tighter > 0);

    std::atomic<std::uint64_t> version{0};
    double primal_at_plunge = kInf;
    Setup setup;
    setup.presolve = false;
    setup.sub_mips = false;
    setup.version = &version;
    setup.pull = [&](std::vector<HighsInt>& pulled, std::vector<double>& lower,
                     std::vector<double>& upper) {
        pulled = cols;
        lower = values;
        upper = values;
    };
    setup.at_first_plunge = [&](const HighsCallbackOutput& out) {
        primal_at_plunge = out.mip_primal_bound;
        version.fetch_add(1, std::memory_order_release);
    };
    const Run run = solve(model, setup);
    REQUIRE(primal_at_plunge > idle.objective + kTol);
    REQUIRE(run.stats.bound_pulls == 1);
    // Pulled at the main loop's import, after that plunge; the search may
    // already have fixed some columns, so at most every fixing tightened.
    const auto plunge = std::ranges::find(run.log, Event::kFirstPlunge);
    const auto pull = std::ranges::find(run.log, Event::kPull);
    REQUIRE(plunge < pull);
    REQUIRE(run.stats.bounds_imported > 0);
    REQUIRE(run.stats.bounds_imported <= tighter);
    REQUIRE(run.stats.bound_import_infeasible == 0);
    REQUIRE(run.stats.bound_import_time > 0.0);
    // Everything found after the import lies on the fixings, and the solve
    // ends at the optimum it was steered to.
    std::size_t found = 0;
    std::size_t found_after = 0;
    double key_before_pull = kInf;
    for (auto event = run.log.begin(); event != run.log.end(); ++event) {
        if (*event != Event::kFound) {
            continue;
        }
        if (event < pull) {
            key_before_pull = std::min(key_before_pull, run.found[found].key);
        }
        if (event > pull) {
            ++found_after;
            for (std::size_t k = 0; k < cols.size(); ++k) {
                REQUIRE(run.found[found].x[cols[k]] == Catch::Approx(values[k]).margin(kTol));
            }
        }
        ++found;
    }
    REQUIRE(run.status == HighsModelStatus::kOptimal);
    REQUIRE(run.objective == Catch::Approx(idle.objective));
#ifdef __APPLE__
    if (key_before_pull <= key_of(model, idle.objective) + kTol) {
        SKIP(kPathDiffers);
    }
#endif
    REQUIRE(found_after > 0);
}

TEST_CASE("a bound published during the root node is imported before the root ends",
          "[highs][bounds][import]") {
    // As above, but the fixings are published at the root's first query
    // point (#45): the next query point of the root imports them, before the
    // first plunge, where the main loop's import would come only after it.
    const HighsLp model = read("flugpl.mps");
    const Run idle = idle_run(model, false);
    REQUIRE(idle.status == HighsModelStatus::kOptimal);
    std::vector<HighsInt> cols;
    std::vector<double> values;
    for (HighsInt col = 0; col < model.num_col_; ++col) {
        if (is_integer(model, col)) {
            cols.push_back(col);
            values.push_back(std::round(idle.solution[col]));
        }
    }
    const std::int64_t tighter = tighter_than_model(model, cols, values, values);
    REQUIRE(tighter > 0);

    std::atomic<std::uint64_t> version{0};
    Setup setup;
    setup.presolve = false;
    setup.version = &version;
    setup.pull = [&](std::vector<HighsInt>& pulled, std::vector<double>& lower,
                     std::vector<double>& upper) {
        pulled = cols;
        lower = values;
        upper = values;
    };
    setup.at_root = [&](const HighsCallbackOutput& out) {
        if (out.external_solution_query_origin ==
            kExternalMipSolutionQueryOriginEvaluateRootNode0) {
            version.fetch_add(1, std::memory_order_release);
        }
    };
    const Run run = solve(model, setup);
    REQUIRE(run.stats.bound_pulls == 1);
    const auto root = std::ranges::find(run.log, Event::kRoot);
    const auto pull = std::ranges::find(run.log, Event::kPull);
    const auto plunge = std::ranges::find(run.log, Event::kFirstPlunge);
    REQUIRE(root < pull);
    REQUIRE(pull < plunge);
    REQUIRE(run.stats.root_bounds_imported > 0);
    REQUIRE(run.stats.root_bounds_imported == run.stats.bounds_imported);
    REQUIRE(run.stats.bounds_imported <= tighter);
    REQUIRE(run.stats.bound_import_infeasible == 0);
    REQUIRE(run.status == HighsModelStatus::kOptimal);
    REQUIRE(run.objective == Catch::Approx(idle.objective));
    REQUIRE(is_feasible(model, run.solution));
}

TEST_CASE("continuous columns take bounds, rounded where presolve made them integral",
          "[highs][bounds][import]") {
    // Bounds a quarter either side of an optimum's value on the original
    // continuous columns presolve kept, pulled in setup.  On flugpl those are
    // implied integers, where the bounds are rounded onto the optimum's
    // integral value (#43).  Its implied integrality is a dual argument, so
    // flugpl runs as the dual worker, unconfined, which imports too.  The
    // scaling model keeps them continuous.
    struct Case {
        const char* name;
        HighsLp model;
        bool integral;
    };
    const auto c = GENERATE_COPY(Case{"flugpl", read("flugpl.mps"), true},
                                 Case{"continuous scaling", transforms().front().model, false});
    INFO(c.name);
    const HighsLp& model = c.model;
    // As the solve below presolves.
    const bool confined = !c.integral;
    Presolved presolved = presolve_model(model, confined);
    check_record(model, presolved);
    std::vector<HighsInt> cols;
    for (HighsInt col = 0; col < presolved.reduced.num_col_; ++col) {
        const HighsInt orig = presolved.stack.getOrigColIndex(col);
        if (!is_integer(model, orig) && !presolved.stack.isOrigColUnmapped(orig) &&
            is_integer(presolved.reduced, col) == c.integral) {
            cols.push_back(orig);
        }
    }
    REQUIRE_FALSE(cols.empty());
    Setup idle_setup;
    idle_setup.export_bounds = false;
    idle_setup.confined = confined;
    const Run idle = solve(model, idle_setup);
    REQUIRE(idle.status == HighsModelStatus::kOptimal);
    std::vector<double> lower;
    std::vector<double> upper;
    for (const HighsInt col : cols) {
        lower.push_back(std::max(model.col_lower_[col], idle.solution[col] - 0.25));
        upper.push_back(std::min(model.col_upper_[col], idle.solution[col] + 0.25));
    }

    const std::atomic<std::uint64_t> version{1};
    Setup setup;
    setup.version = &version;
    setup.export_bounds = false;
    setup.confined = confined;
    setup.pull = [&](std::vector<HighsInt>& pulled, std::vector<double>& pulled_lower,
                     std::vector<double>& pulled_upper) {
        pulled = cols;
        pulled_lower = lower;
        pulled_upper = upper;
    };
    const Run run = solve(model, setup);
    REQUIRE(run.stats.bound_pulls == 1);
    REQUIRE(run.status == HighsModelStatus::kOptimal);
    REQUIRE(run.objective == Catch::Approx(idle.objective));
    REQUIRE(run.stats.bounds_imported > 0);
    for (std::size_t k = 0; k < cols.size(); ++k) {
        REQUIRE(run.solution[cols[k]] >= lower[k] - kTol);
        REQUIRE(run.solution[cols[k]] <= upper[k] + kTol);
    }
}

TEST_CASE("an import applies only what SCIP's strengthening filter accepts",
          "[highs][bounds][import]") {
    // mip-concurrent #63, SCIP's SCIPsetIsLbBetter: a bound b' replacing b
    // counts only if it tightens by more than 0.05 max(min(ub - lb, |b|),
    // 1e-3), unless it fixes the column's sign or replaces an infinite bound,
    // the range read after the pull's lower bound.  Continuous x in [0, 100],
    // integer y in [10, 1000], x + y >= 12, each costing 1; continuous z in
    // [-100, 100], w in [0, inf), v in [0, 100], free, so no bound pulled
    // cuts off an optimum.
    const HighsLp model = make_mip({{0.0, 100.0, 1.0, false},
                                    {10.0, 1000.0, 1.0, true},
                                    {-100.0, 100.0, 0.0, false},
                                    {0.0, kInf, 0.0, false},
                                    {0.0, 100.0, 0.0, false}},
                                   {{12.0, kInf, {1, 1, 0, 0, 0}}});
    std::atomic<std::uint64_t> version{1};
    Setup setup;
    setup.presolve = false;
    setup.version = &version;
    setup.pull = [&](std::vector<HighsInt>& cols, std::vector<double>& lower,
                     std::vector<double>& upper) {
        // x's upper by 0.1 (filter: 5), rejected; y's lower by 1 (0.5),
        // accepted, its upper by 10 (49.5), rejected; z's lower by 100.001
        // (5) to 0.001, accepted as it fixes z's sign, so its upper by 1
        // (filter now 0.05 min(99.999, 100)) is rejected; w's upper, from
        // infinity, accepted; v's lower to 90 (filter 5e-5), accepted, then
        // its upper by 1 (filter now 0.05 min(10, 100) = 0.5), accepted,
        // which the range before the pull (filter 5) would reject.
        cols = {0, 1, 2, 3, 4};
        lower = {0.0, 11.0, 0.001, 0.0, 90.0};
        upper = {99.9, 990.0, 99.0, 1000.0, 99.0};
    };
    const double strengthening = GENERATE(0.0, 0.05);
    INFO("strengthening " << strengthening);
    setup.strengthening = strengthening;
    const Run run = solve(model, setup);
    REQUIRE(run.stats.bound_pulls == 1);
    CHECK(run.stats.bounds_imported == (strengthening > 0 ? 5 : 8));
    REQUIRE(run.status == HighsModelStatus::kOptimal);
    CHECK(run.objective == Catch::Approx(12.0));
    CHECK(run.solution[1] >= 11.0 - kTol);
}

TEST_CASE("an import whose bounds cross on a column ends the solve, filtered or not",
          "[highs][bounds][import]") {
    // mip-concurrent #63: a pulled lower bound of 97 and upper of 96 on
    // continuous x in [0, 100].  The upper bound empties the domain the lower one left, so
    // SCIP's filter does not apply to it (judged against the range before
    // the pull, a step of 4 would fall short of 0.05 x 100).
    // An integer y in [0, 10] with x + y >= 1 makes it a MIP.
    const HighsLp model =
        make_mip({{0.0, 100.0, 1.0, false}, {0.0, 10.0, 1.0, true}}, {{1.0, kInf, {1, 1}}});
    std::atomic<std::uint64_t> version{1};
    Setup setup;
    setup.presolve = false;
    setup.version = &version;
    setup.pull = [&](std::vector<HighsInt>& cols, std::vector<double>& lower,
                     std::vector<double>& upper) {
        cols = {0};
        lower = {97.0};
        upper = {96.0};
    };
    const double strengthening = GENERATE(0.0, 0.05);
    INFO("strengthening " << strengthening);
    setup.strengthening = strengthening;
    const Run run = solve(model, setup);
    REQUIRE(run.stats.bound_pulls == 1);
    CHECK(run.stats.bound_import_infeasible == 1);
    CHECK(run.status == HighsModelStatus::kInfeasible);
}

TEST_CASE("an import that empties the domain ends the solve", "[highs][bounds][import]") {
    // A lower bound above the column's upper one.  On bell5, whose search
    // outlasts the root and first plunge (one main-loop round since HiGHS
    // v1.16), so a pull after that round still cuts the tree short.
    const HighsLp model = read("bell5.mps");
    HighsInt col = 0;
    while (!is_integer(model, col)) {
        ++col;
    }
    std::atomic<std::uint64_t> version{0};
    Setup setup;
    setup.presolve = false;
    setup.sub_mips = false;
    setup.version = &version;
    setup.pull = [&](std::vector<HighsInt>& cols, std::vector<double>& lower,
                     std::vector<double>& upper) {
        cols = {col};
        lower = {model.col_upper_[col] + 1.0};
        upper = {model.col_upper_[col] + 1.0};
    };

    SECTION("after setup, before any incumbent: infeasible") {
        version.store(1, std::memory_order_release);
        const Run run = solve(model, setup);
        REQUIRE(run.stats.bound_pulls == 1);
        REQUIRE(run.stats.bound_import_infeasible == 1);
        REQUIRE(run.status == HighsModelStatus::kInfeasible);
        REQUIRE(run.nodes == 0);
        REQUIRE(run.found.empty());
    }
    SECTION("mid-solve: the incumbent then is reported optimal") {
        // A tree emptied under bounds from outside proves only that nothing
        // beats what the owner holds: the Stage 1 rule, which the adapter
        // applies when `bounds_imported` is positive, as for an import.
        const Run idle = idle_run(model, false, false);
        double primal_at_plunge = kInf;
        setup.at_first_plunge = [&](const HighsCallbackOutput& out) {
            primal_at_plunge = out.mip_primal_bound;
            version.fetch_add(1, std::memory_order_release);
        };
        const Run run = solve(model, setup);
        REQUIRE(run.stats.bound_pulls == 1);
        REQUIRE(run.stats.bounds_imported == 1);
        REQUIRE(run.stats.bound_import_infeasible == 1);
        REQUIRE(run.status == HighsModelStatus::kOptimal);
        REQUIRE(primal_at_plunge > idle.objective + kTol);
        // The incumbent when the pull came, after the plunge's dives, and no
        // solution after it.
        const auto pull = std::ranges::find(run.log, Event::kPull);
        REQUIRE(pull != run.log.end());
        REQUIRE(std::find(pull, run.log.end(), Event::kFound) == run.log.end());
        REQUIRE_FALSE(run.found.empty());
        REQUIRE(run.objective == Catch::Approx(run.found.back().key));
        REQUIRE(run.objective <= primal_at_plunge);
        REQUIRE(run.nodes < idle.nodes);
        REQUIRE(run.objective > idle.objective + kTol);
    }
    SECTION("at the root's last query point: no node is searched") {
        // Published at the third root point; bell5 without presolve runs no
        // further separation round, so the last point (#45) pulls it, after
        // which no root LP runs: the root node must not be queued.
        std::vector<int> origins;
        setup.at_root = [&](const HighsCallbackOutput& out) {
            origins.push_back(out.external_solution_query_origin);
            if (out.external_solution_query_origin ==
                kExternalMipSolutionQueryOriginEvaluateRootNode2) {
                version.fetch_add(1, std::memory_order_release);
            }
        };
        const Run run = solve(model, setup);
        REQUIRE(run.stats.bound_pulls == 1);
        // Pulled just before the last point's callback.
        REQUIRE(origins.size() >= 2);
        REQUIRE(origins.back() == kExternalMipSolutionQueryOriginEvaluateRootNode4);
        REQUIRE(origins[origins.size() - 2] == kExternalMipSolutionQueryOriginEvaluateRootNode2);
        const auto pull = std::ranges::find(run.log, Event::kPull);
        REQUIRE(pull != run.log.end());
        REQUIRE(std::next(pull) == std::ranges::find_last(run.log, Event::kRoot).begin());
        REQUIRE(run.stats.root_bounds_imported == 1);
        REQUIRE(run.stats.bound_import_infeasible == 1);
        REQUIRE(std::ranges::find(run.log, Event::kFirstPlunge) == run.log.end());
        REQUIRE(run.nodes == 0);
        REQUIRE(run.status ==
                (run.found.empty() ? HighsModelStatus::kInfeasible : HighsModelStatus::kOptimal));
        // The lower bound raised to the incumbent's: no gap left.
        if (!run.found.empty()) {
            REQUIRE(run.dual_bound == Catch::Approx(run.objective));
        }
    }
}

TEST_CASE("a worker without presolve takes the bounds another's presolve exported",
          "[highs][bounds][import]") {
    // gt2's presolve tightens many integer bounds that a solve without
    // presolve does not find in its own setup.
    const HighsLp model = read("gt2.mps");
    const Run first = solve(model, Setup{});
    REQUIRE(first.status == HighsModelStatus::kOptimal);
    REQUIRE_FALSE(first.exports.empty());
    // The export from presolve, before any incumbent.
    REQUIRE(first.log.front() == Event::kExport);
    const Export& from_presolve = first.exports.front();
    REQUIRE(from_presolve.incumbent_key == kInf);
    const std::int64_t tighter =
        tighter_than_model(model, from_presolve.cols, from_presolve.lower, from_presolve.upper);
    REQUIRE(tighter > 0);

    const std::atomic<std::uint64_t> version{1};
    Setup setup;
    setup.presolve = false;
    setup.export_bounds = false;
    setup.version = &version;
    setup.pull = [&](std::vector<HighsInt>& cols, std::vector<double>& lower,
                     std::vector<double>& upper) {
        cols = from_presolve.cols;
        lower = from_presolve.lower;
        upper = from_presolve.upper;
    };
    const Run second = solve(model, setup);
    REQUIRE(second.stats.bound_pulls == 1);
    REQUIRE(second.log.front() == Event::kPull);
    // Each bound tighter than the model's tightened the setup's domain.
    REQUIRE(second.stats.bounds_imported == tighter);
    REQUIRE(second.status == HighsModelStatus::kOptimal);
    REQUIRE(second.objective == Catch::Approx(first.objective));
    REQUIRE(is_feasible(model, second.solution));
}

TEST_CASE("two workers exchange bounds while both run", "[highs][bounds][race]") {
    // The tightest bound per original column behind a mutex, with the hook's
    // version counter: one worker with presolve exports into it, one without
    // imports from it.  When an import lands is up to the scheduler, so only
    // the mechanism is checked.
    const HighsLp model = read("gt2.mps");
    struct Pool {
        std::mutex mutex;
        std::vector<double> lower;
        std::vector<double> upper;
        std::atomic<std::uint64_t> version{0};
    } pool;
    pool.lower = model.col_lower_;
    pool.upper = model.col_upper_;

    struct Result {
        HighsModelStatus status = HighsModelStatus::kNotset;
        double objective = 0.0;
        std::vector<double> solution;
        HighsExternalExchange stats;
    };
    const auto run = [&](bool presolve, HighsExternalExchange hook, Result& result) {
        Highs highs;
        set_options(highs, presolve);
        if (highs.passModel(model) == HighsStatus::kError) {
            return;
        }
        highs.setExternalExchange(std::move(hook));
        if (highs.run() == HighsStatus::kError) {
            return;
        }
        result.status = highs.getModelStatus();
        result.objective = highs.getInfo().objective_function_value;
        result.solution = highs.getSolution().col_value;
        result.stats = highs.getExternalExchange();
    };

    HighsExternalExchange exporting;
    exporting.export_bounds = [&](const std::vector<HighsInt>& cols,
                                  const std::vector<double>& lower,
                                  const std::vector<double>& upper) {
        const std::scoped_lock lock(pool.mutex);
        for (std::size_t k = 0; k < cols.size(); ++k) {
            pool.lower[cols[k]] = std::max(pool.lower[cols[k]], lower[k]);
            pool.upper[cols[k]] = std::min(pool.upper[cols[k]], upper[k]);
        }
        pool.version.fetch_add(1, std::memory_order_release);
    };
    HighsExternalExchange importing;
    importing.bound_version = &pool.version;
    importing.pull_bounds = [&](std::vector<HighsInt>& cols, std::vector<double>& lower,
                                std::vector<double>& upper) {
        const std::scoped_lock lock(pool.mutex);
        for (HighsInt col = 0; col < model.num_col_; ++col) {
            cols.push_back(col);
            lower.push_back(pool.lower[col]);
            upper.push_back(pool.upper[col]);
        }
    };
    Result exported;
    Result imported;
    {
        const std::jthread first(run, true, std::move(exporting), std::ref(exported));
        const std::jthread second(run, false, std::move(importing), std::ref(imported));
    }
    REQUIRE(exported.status == HighsModelStatus::kOptimal);
    REQUIRE(exported.stats.bound_exports > 0);
    REQUIRE(exported.stats.bound_pulls == 0);
    REQUIRE(imported.stats.bound_exports == 0);
    // The exporter's bounds hold for everything better than its incumbent,
    // which the importer does not have: it ends no better than the optimum,
    // or infeasible under the bounds (the Stage 1 rule).
    if (imported.status == HighsModelStatus::kOptimal) {
        REQUIRE(is_feasible(model, imported.solution));
        REQUIRE(imported.objective >= exported.objective - kTol);
    } else {
        REQUIRE(imported.status == HighsModelStatus::kInfeasible);
        REQUIRE(imported.stats.bounds_imported > 0);
    }
}
