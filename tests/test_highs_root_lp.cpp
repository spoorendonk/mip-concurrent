// The root LP solution (#75): this repository's HiGHS patch hands the first
// root's LP solution, after separation, to a hook in the original model's
// columns, and the race's first HiGHS seat publishes it to the exchange
// pool's write-once slot.  Each point is checked against the `HighsLp`
// itself as an LP point: bounds and rows, no integrality.

#include "exchange_pool.h"
#include "feasibility.h"
#include "Highs.h"
#include "highs_original_model.h"
#include "highs_run.h"
#include "highs_worker.h"
#include "instances.h"
#include "original_model.h"
#include "race.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

using mip_concurrent::ExchangePool;
using mip_concurrent::RaceResult;
using mip_concurrent::WorkerConfig;

namespace {

const std::string kInstancesDir = kInstancesPath;
constexpr double kUnlimited = std::numeric_limits<double>::infinity();
constexpr auto kNoDeadline = std::chrono::steady_clock::time_point::max();

HighsLp read(const std::string& path) {
    auto model = mip_concurrent::read_model(path);
    REQUIRE(model.has_value());
    return *model;
}

double objective(const HighsLp& model, const std::vector<double>& x) {
    double value = model.offset_;
    for (std::size_t j = 0; j < x.size(); ++j) {
        value += model.col_cost_[j] * x[j];
    }
    return value;
}

struct Optimum {
    const char* name;
    double objective;
};

// What the hook saw over one plain single-threaded run: its calls and the
// last point.  On a thread of its own, as `run_highs_worker` requires.
struct HookRun {
    std::int64_t calls = 0;
    std::vector<double> x;
};

HookRun run_with_hook(const HighsLp& model) {
    HookRun seen;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        highs.setOptionValue("threads", HighsInt{1});
        mip_concurrent::cpu_long_lived(highs).value();
        highs.setRootLpHook({.run = [&seen](const std::vector<double>& x) { seen.x = x; }});
        if (highs.passModel(model) == HighsStatus::kError || highs.run() == HighsStatus::kError) {
            seen.calls = -1;
            return;
        }
        seen.calls = highs.getRootLpHook().calls;
    }).join();
    return seen;
}

}  // namespace

TEST_CASE("the root LP hook gets one LP point of the original model per run", "[highs][root-lp]") {
    // MIPLIB 3 optima, minimised: the root LP point is no better than a
    // relaxation's bound allows, so its objective is at most the optimum.
    const Optimum c = GENERATE(Optimum{"egout", 568.1007}, Optimum{"bell5", 8966406.49});
    INFO(c.name);
    const HighsLp model = read(kInstancesDir + "/" + c.name + ".mps");
    const HookRun seen = run_with_hook(model);
    REQUIRE(seen.calls == 1);
    REQUIRE(seen.x.size() == static_cast<std::size_t>(model.num_col_));
    CHECK(is_feasible(model, seen.x, /*integral=*/false));
    CHECK(objective(model, seen.x) <= c.objective + (1e-6 * c.objective));
}

TEST_CASE("a model presolve solves has no root LP to hand out", "[highs][root-lp]") {
    // min x + y  s.t.  x + y >= 1,  x, y integer in [0, 10]: presolve
    // solves it, so the MIP solver never reaches a root.
    HighsLp model;
    model.num_col_ = 2;
    model.num_row_ = 1;
    model.col_cost_ = {1.0, 1.0};
    model.col_lower_ = {0.0, 0.0};
    model.col_upper_ = {10.0, 10.0};
    model.row_lower_ = {1.0};
    model.row_upper_ = {kUnlimited};
    model.a_matrix_.format_ = MatrixFormat::kColwise;
    model.a_matrix_.start_ = {0, 1, 2};
    model.a_matrix_.index_ = {0, 0};
    model.a_matrix_.value_ = {1.0, 1.0};
    model.integrality_ = {HighsVarType::kInteger, HighsVarType::kInteger};
    const HookRun seen = run_with_hook(model);
    CHECK(seen.calls == 0);
    CHECK(seen.x.empty());
}

TEST_CASE("a seat publishes its root LP to the pool only when asked", "[highs][root-lp]") {
    const HighsLp model = read(kInstancesDir + "/egout.mps");
    auto original = mip_concurrent::to_original_model(model, kFeasTol);
    REQUIRE(original.has_value());
    const bool publishes = GENERATE(true, false);
    ExchangePool pool(*original, 10);
    std::jthread([&] {
        (void)mip_concurrent::run_highs_worker(model, WorkerConfig{}, std::stop_token{},
                                               kNoDeadline, &pool, 0, nullptr, true, nullptr,
                                               nullptr, false, publishes);
    }).join();
    if (!publishes) {
        CHECK(pool.root_lp() == nullptr);
        return;
    }
    REQUIRE(pool.root_lp() != nullptr);
    CHECK(is_feasible(model, *pool.root_lp(), /*integral=*/false));
}

TEST_CASE("a race publishes the root LP, timed from its start", "[highs][race][root-lp]") {
    // One seat: no other worker's proof can stop it before its root.
    const HighsLp model = read(kInstancesDir + "/egout.mps");
    const RaceResult race =
        mip_concurrent::race_highs(model, std::vector<WorkerConfig>(1), kUnlimited, {});
    REQUIRE(race.root_lp_s.has_value());
    const double at = race.root_lp_s.value_or(-1.0);
    CHECK(at >= race.setup_time_s);
    CHECK(at <= race.run_time_s);
}
