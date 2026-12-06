// The LNS worker's sub-solve: a fresh HiGHS on the model with fixings applied
// and the pool's best as cutoff.  Every run is bounded by nodes, never by the
// clock, and seeded, so its outcome is the same under any load.

#include "bound_pool.h"
#include "exchange_pool.h"
#include "feasibility.h"
#include "Highs.h"
#include "highs_lns_worker.h"
#include "highs_original_model.h"
#include "highs_run.h"
#include "highs_worker.h"
#include "instances.h"
#include "lns.h"
#include "original_model.h"

#include <algorithm>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

using mip_concurrent::ExchangePool;
using mip_concurrent::Fixing;
using mip_concurrent::LnsOutcome;
using mip_concurrent::OriginalModel;
using mip_concurrent::SubSolveLimits;
using mip_concurrent::SubSolveResult;

namespace {

const std::string kInstancesDir = kInstancesPath;
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr auto kNoDeadline = std::chrono::steady_clock::time_point::max();
constexpr int kCapacity = 10;
constexpr int kSeed = 7;
constexpr int kWorker = 3;
// Far more nodes than any sub-solve here takes, and no time limit.
constexpr SubSolveLimits kUnlimited{.nodes = 1'000'000, .time_s = kInf};

// flugpl's optimal objective (MIPLIB 3).
constexpr double kFlugplOptimum = 1201500.0;

// The LNS worker's tunables without a minimum improvement: with no race
// board there is no dual bound, and SCIP's fallback, 1% of the cutoff's
// magnitude, asks more of flugpl's first incumbent than its gap to the
// optimum, so the worker would never improve and these tests never end.
const mip_concurrent::LnsParams kNoMinImprove{.min_improve = 0.0};

HighsLp read(const std::string& path) {
    auto model = mip_concurrent::read_model(path);
    REQUIRE(model.has_value());
    return *model;
}

OriginalModel original_of(const HighsLp& model) {
    auto original = mip_concurrent::to_original_model(model, kFeasTol);
    REQUIRE(original.has_value());
    return *original;
}

// `model` in `sense` with `offset` added to its objective, the same problem
// either way: maximising the negated objective.
HighsLp with_sense(HighsLp model, ObjSense sense, double offset) {
    model.offset_ += offset;
    if (sense == ObjSense::kMaximize) {
        for (double& cost : model.col_cost_) {
            cost = -cost;
        }
        model.offset_ = -model.offset_;
        model.sense_ = ObjSense::kMaximize;
    }
    return model;
}

// One sub-solve on a thread of its own, as the LNS worker runs it: HiGHS's
// scheduler is thread-local and sized by the first run on its thread (see
// `run_highs_worker`).
SubSolveResult solve(const HighsLp& model, std::span<const Fixing> fixings, double cutoff,
                     const SubSolveLimits& limits, ExchangePool& pool,
                     const std::stop_token& stop = {},
                     const std::function<void()>& on_new_best = {},
                     std::span<const double> pool_lower = {},
                     std::span<const double> pool_upper = {},
                     const mip_concurrent::LinearRow* row = nullptr) {
    SubSolveResult result;
    std::jthread([&] {
        result = mip_concurrent::solve_neighbourhood(
            model, fixings, cutoff, limits, kSeed, pool.model().feasibility_tolerance, pool,
            kWorker, stop, kNoDeadline, on_new_best, pool_lower, pool_upper, row);
    }).join();
    return result;
}

// A plain single-threaded HiGHS run on `model`, on a thread of its own:
// its optimum, proven to a zero gap, or with `first_only` its first incumbent.  Empty on a failure,
// which the caller's REQUIRE reports.
std::vector<double> plain_solution(const HighsLp& model, bool first_only) {
    std::vector<double> x;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        mip_concurrent::cpu_long_lived(highs).value();
        highs.setOptionValue("threads", HighsInt{1});
        if (first_only) {
            highs.setOptionValue("mip_max_improving_sols", HighsInt{1});
        } else {
            highs.setOptionValue("mip_rel_gap", 0.0);
        }
        if (highs.passModel(model) != HighsStatus::kError && highs.run() != HighsStatus::kError &&
            highs.getSolution().value_valid) {
            x = highs.getSolution().col_value;
        }
    }).join();
    REQUIRE(x.size() == static_cast<std::size_t>(model.num_col_));
    return x;
}

// Every other integer column of `model` fixed at its value in `x`.
std::vector<Fixing> fix_every_other_integer(const HighsLp& model, const std::vector<double>& x) {
    std::vector<Fixing> fixings;
    bool take = true;
    for (HighsInt j = 0; j < model.num_col_; ++j) {
        if (model.integrality_[j] != HighsVarType::kInteger) {
            continue;
        }
        if (take) {
            fixings.push_back({.col = static_cast<int>(j), .value = std::round(x[j])});
        }
        take = !take;
    }
    REQUIRE(!fixings.empty());
    return fixings;
}

// A fixed seed, taken as a parameter so bugprone-random-generator-seed,
// armed against predictable seeds in production code, does not read the
// test's intended determinism as a finding.
std::mt19937_64 seeded(std::uint64_t seed) {
    return std::mt19937_64(seed);
}

bool honours(std::span<const Fixing> fixings, const std::vector<double>& x) {
    return std::ranges::all_of(fixings, [&x](const Fixing& fixing) {
        return std::abs(x[static_cast<std::size_t>(fixing.col)] - fixing.value) <= kFeasTol;
    });
}

}  // namespace

TEST_CASE("a sub-solve publishes an improving solution before it returns", "[highs][lns]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    // The first new best requests the stop the sub-solve runs under.  Nothing
    // else does, so a sub-solve that ends stopped was stopped by a publish
    // made from inside its run.
    std::stop_source stop;
    std::size_t calls = 0;
    const SubSolveResult result = solve(model, {}, kInf, kUnlimited, pool, stop.get_token(), [&] {
        ++calls;
        stop.request_stop();
    });
    INFO(result.detail);
    REQUIRE(result.outcome == LnsOutcome::kStopped);
    REQUIRE(result.published >= 1);
    REQUIRE(result.new_best >= 1);
    REQUIRE(calls == result.new_best);
    REQUIRE(std::isfinite(pool.best_objective()));
    REQUIRE(pool.best_entry().transform([](const ExchangePool::PooledEntry& best) {
        return best.worker;
    }) == std::optional<int>(kWorker));
}

TEST_CASE("a sub-solve stopped before it starts does not run", "[highs][lns]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    std::stop_source stop;
    stop.request_stop();
    const SubSolveResult result = solve(model, {}, kInf, kUnlimited, pool, stop.get_token());
    REQUIRE(result.outcome == LnsOutcome::kStopped);
    REQUIRE(result.published == 0);
    REQUIRE(result.solution.empty());
}

TEST_CASE("published solutions honour the fixings and are feasible for the model", "[highs][lns]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    // Around flugpl's first incumbent, which is not optimal: the neighbourhood
    // holds better solutions than the reference, but not every solution.
    const std::vector<Fixing> fixings = fix_every_other_integer(model, plain_solution(model, true));
    const SubSolveResult result = solve(model, fixings, kInf, kUnlimited, pool);
    INFO(result.detail);
    REQUIRE(result.outcome == LnsOutcome::kImproved);
    REQUIRE(result.published >= 1);
    REQUIRE(is_feasible(model, result.solution));
    REQUIRE(honours(fixings, result.solution));
    REQUIRE(result.objective == pool.best_objective());
    const mip_concurrent::SharedSolution best = pool.best_solution();
    REQUIRE(best != nullptr);
    REQUIRE(is_feasible(model, *best));
    REQUIRE(honours(fixings, *best));
}

TEST_CASE("the cutoff bounds a sub-solve in either sense, with an offset", "[highs][lns]") {
    const ObjSense sense = GENERATE(ObjSense::kMinimize, ObjSense::kMaximize);
    const double offset = 1000.0;
    const HighsLp model = with_sense(read(kInstancesDir + "/flugpl.mps"), sense, offset);
    const OriginalModel original = original_of(model);
    // flugpl's optimum, in this model's sense and with its offset.
    const double sign = sense == ObjSense::kMinimize ? 1.0 : -1.0;
    const double optimum = sign * (kFlugplOptimum + offset);
    const std::vector<double> best = plain_solution(model, false);
    const std::vector<Fixing> fixings = fix_every_other_integer(model, best);

    SECTION("a cutoff just worse than the optimum is beaten by it") {
        ExchangePool pool(original, kCapacity);
        const SubSolveResult result = solve(model, fixings, optimum + sign, kUnlimited, pool);
        INFO(result.detail);
        REQUIRE(result.outcome == LnsOutcome::kImproved);
        REQUIRE(result.objective == Catch::Approx(optimum));
        REQUIRE(result.new_best >= 1);
        REQUIRE(pool.best_objective() == Catch::Approx(optimum));
    }
    SECTION("at the optimum, the neighbourhood is proven to hold nothing better") {
        // The pool holds the optimum, as it holds the cutoff in the worker:
        // finding it again is no new best.
        ExchangePool pool(original, kCapacity);
        REQUIRE(pool.publish(0, best) == mip_concurrent::PublishResult::kNewBest);
        const SubSolveResult result = solve(model, fixings, optimum, kUnlimited, pool);
        INFO(result.detail);
        REQUIRE(result.outcome == LnsOutcome::kNoBetter);
        REQUIRE(result.published == 0);
        REQUIRE(pool.version() == 1);
    }
}

TEST_CASE("neighbourhoods around the optimum publish nothing", "[highs][lns]") {
    // The models on which the reference, found again at the cutoff, was
    // pooled again every round, and on which HiGHS's recomputed objective
    // came out an ulp below it (bell5, egout).
    const std::string name = GENERATE("flugpl", "bell5", "egout");
    const HighsLp model = read(kInstancesDir + "/" + name + ".mps");
    const OriginalModel original = original_of(model);
    const std::vector<double> best = plain_solution(model, false);
    ExchangePool pool(original, kCapacity);
    REQUIRE(pool.publish(0, best) == mip_concurrent::PublishResult::kNewBest);
    const std::uint64_t version = pool.version();

    std::mt19937_64 rng = seeded(kSeed);
    std::vector<Fixing> fixings;
    for (const double rate : {0.3, 0.5, 0.7, 0.85, 0.5}) {
        mip_concurrent::mutation_fixings(original, best, rate, rng, fixings);
        const SubSolveResult result =
            solve(model, fixings, pool.best_objective(), kUnlimited, pool);
        INFO(name << " at rate " << rate << ": " << result.detail);
        REQUIRE(result.outcome == LnsOutcome::kNoBetter);
        REQUIRE(result.published == 0);
        REQUIRE(result.new_best == 0);
    }
    // Nothing admitted, so nothing added: the optimum is still the best.
    REQUIRE(pool.version() == version);
    REQUIRE(pool.best_entry().transform([](const ExchangePool::PooledEntry& best) {
        return best.worker;
    }) == std::optional<int>(0));
}

TEST_CASE("a sub-solve that hits its node limit without improving ends at the limit",
          "[highs][lns]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    // The optimum as cutoff, so nothing can improve, and no fixings, so
    // proving that takes flugpl's whole tree, more than the one node allowed.
    const SubSolveResult result =
        solve(model, {}, kFlugplOptimum, SubSolveLimits{.nodes = 1, .time_s = kInf}, pool);
    INFO(result.detail);
    REQUIRE(result.outcome == LnsOutcome::kLimit);
    REQUIRE(result.nodes <= 1);
}

TEST_CASE("a fixing outside its column's bounds is refused", "[highs][lns]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    const std::vector<Fixing> fixings = {{.col = 0, .value = model.col_upper_[0] + 1.0}};
    const SubSolveResult result = solve(model, fixings, kInf, kUnlimited, pool);
    REQUIRE(result.outcome == LnsOutcome::kError);
    REQUIRE(result.published == 0);
}

TEST_CASE("a fixing within the tolerance of its column's bound is taken", "[highs][lns]") {
    // An integer column whose upper bound sits just below an integer, as
    // `mutation_fixings` rounds into: fixing it at that integer is within the
    // pool's tolerance, so the neighbourhood runs.
    HighsLp model = read(kInstancesDir + "/flugpl.mps");
    HighsInt col = 0;
    while (col < model.num_col_ && (model.integrality_[col] != HighsVarType::kInteger ||
                                    !std::isfinite(model.col_upper_[col]))) {
        ++col;
    }
    REQUIRE(col < model.num_col_);
    const double value = model.col_upper_[col];
    model.col_upper_[col] = value - 1e-9;
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    const std::vector<Fixing> fixings = {{.col = static_cast<int>(col), .value = value}};
    const SubSolveResult result = solve(model, fixings, kInf, kUnlimited, pool);
    INFO(result.detail);
    REQUIRE(result.outcome != LnsOutcome::kError);
}

TEST_CASE("the LNS worker improves the pool's best from a pooled solution", "[highs][lns]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    const std::vector<double> first = plain_solution(model, /*first_only=*/true);
    REQUIRE(pool.publish(0, first) == mip_concurrent::PublishResult::kNewBest);
    const double before = pool.best_objective();
    REQUIRE(before > kFlugplOptimum);

    // The worker's first new best ends it, so the run is bounded by the
    // neighbourhoods it takes to find one, not by a clock.  The deadline only
    // keeps a broken loop from hanging the suite.
    std::stop_source stop;
    const auto guard = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    mip_concurrent::WorkerConfig config{
        .name = "lns", .kind = mip_concurrent::WorkerKind::kLns, .seed = kSeed};
    mip_concurrent::WorkerResult result;
    std::jthread([&] {
        result = mip_concurrent::run_lns_worker(
            model, config, stop.get_token(), guard, pool, kWorker,
            pool.model().feasibility_tolerance, [&stop] { stop.request_stop(); }, kNoMinImprove);
    }).join();

    REQUIRE(stop.stop_requested());
    CHECK(result.status == mip_concurrent::WorkerStatus::kStopped);
    CHECK(result.exchange.new_best >= 1);
    // Its publish and its reads of the pool (the best entry a mutation
    // starts from) were timed.
    CHECK(result.exchange.publish_s > 0.0);
    CHECK(result.exchange.pool_read_s > 0.0);
    // The first neighbourhood is a mutation: the pool then holds one
    // worker's solution only, so no crossover pair.
    CHECK(result.lns[0].tried >= 1);
    CHECK(pool.best_objective() < before);
    CHECK(pool.best_entry().transform([&model](const ExchangePool::PooledEntry& best) {
        return best.worker == kWorker && is_feasible(model, *best.solution);
    }) == std::optional<bool>(true));
}

TEST_CASE("the LNS worker searches around its empty-pool start before any solution",
          "[highs][lns]") {
    // The pool stays empty but for what the LNS worker itself publishes, so
    // its first publish came from a neighbourhood it searched before the
    // pool held any solution: the paper's start from the local search's
    // least-violated point, which a test supplies by hand.  Its first new
    // best ends it; the deadline only keeps a broken loop from hanging.
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    const std::vector<double> start = plain_solution(model, /*first_only=*/true);
    int starts = 0;
    const auto empty_pool_start = [&](std::vector<double>& out) {
        ++starts;
        out = start;
        return true;
    };
    std::stop_source stop;
    const auto guard = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    const mip_concurrent::WorkerConfig config{
        .name = "lns", .kind = mip_concurrent::WorkerKind::kLns, .seed = kSeed};
    mip_concurrent::WorkerResult result;
    std::jthread([&] {
        result = mip_concurrent::run_lns_worker(
            model, config, stop.get_token(), guard, pool, kWorker,
            pool.model().feasibility_tolerance, [&stop] { stop.request_stop(); }, kNoMinImprove,
            nullptr, nullptr, empty_pool_start);
    }).join();

    REQUIRE(stop.stop_requested());
    CHECK(starts >= 1);
    CHECK(result.lns[0].tried >= 1);  // mutations: no crossover without a pool
    CHECK(result.lns[1].tried == 0);
    CHECK(result.exchange.new_best >= 1);
    CHECK(pool.best_entry().transform([&model](const ExchangePool::PooledEntry& best) {
        return best.worker == kWorker && is_feasible(model, *best.solution);
    }) == std::optional<bool>(true));
}

TEST_CASE("the LNS worker without an empty-pool start waits for the pool", "[highs][lns]") {
    // A start that gives no point leaves the worker waiting as one without:
    // asked again after each wait, it searches nothing.  The start's third
    // ask stops it.
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    std::stop_source stop;
    int asked = 0;
    const auto none = [&](std::vector<double>& /*out*/) {
        if (++asked == 3) {
            stop.request_stop();
        }
        return false;
    };
    const mip_concurrent::WorkerConfig config{.kind = mip_concurrent::WorkerKind::kLns};
    const mip_concurrent::WorkerResult result = mip_concurrent::run_lns_worker(
        model, config, stop.get_token(), kNoDeadline, pool, kWorker,
        pool.model().feasibility_tolerance, {}, kNoMinImprove, nullptr, nullptr, none);
    CHECK(asked == 3);
    CHECK(result.lns[0].tried == 0);
    CHECK(result.lns[1].tried == 0);
    CHECK(pool.version() == 0);
}

TEST_CASE("the LNS worker stopped before it starts runs no neighbourhood", "[highs][lns]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    std::stop_source stop;
    stop.request_stop();
    const mip_concurrent::WorkerConfig config{.kind = mip_concurrent::WorkerKind::kLns};
    const mip_concurrent::WorkerResult result =
        mip_concurrent::run_lns_worker(model, config, stop.get_token(), kNoDeadline, pool, kWorker,
                                       pool.model().feasibility_tolerance);
    CHECK(result.status == mip_concurrent::WorkerStatus::kStopped);
    CHECK(result.lns[0].tried == 0);
    CHECK(result.solution.empty());
    CHECK(pool.version() == 0);
}

TEST_CASE("a live cutoff follows the pool's best past the sub-solve's own", "[highs][lns]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    const std::vector<double> first = plain_solution(model, /*first_only=*/true);
    const std::vector<double> best = plain_solution(model, false);
    // The pool already holds the optimum, but the sub-solve starts from the
    // first incumbent's objective as its cutoff, as one that began before
    // another worker found the optimum would.  No fixings: HiGHS's patched
    // poll runs only once the MIP search starts, and presolve alone solves
    // a neighbourhood of flugpl with half its integers fixed.
    ExchangePool pool(original, kCapacity);
    REQUIRE(pool.publish(0, best) == mip_concurrent::PublishResult::kNewBest);
    const double stale = original.checked_objective(first).value_or(kInf);
    REQUIRE(stale > kFlugplOptimum);
    const bool live = GENERATE(false, true);
    SubSolveLimits limits = kUnlimited;
    limits.live_cutoff = live;
    const SubSolveResult result = solve(model, {}, stale, limits, pool);
    INFO("live " << live << ": " << result.detail);
    // Either way nothing is published: the optimum, found again, is no new
    // best.  Without the live cutoff the sub-solve finds it again under its
    // stale cutoff; with it, HiGHS takes the pool's optimum as its cutoff at
    // its first poll and proves the neighbourhood holds nothing below it.
    REQUIRE(result.outcome == LnsOutcome::kNoBetter);
    REQUIRE(result.published == 0);
    REQUIRE(pool.version() == 1);
    if (live) {
        CHECK(result.solution.empty());
        CHECK(result.detail == "Infeasible");
    } else {
        CHECK(result.objective == Catch::Approx(kFlugplOptimum));
    }
}

TEST_CASE("a minimum improvement leaves a neighbourhood at the cutoff without a solution",
          "[highs][lns]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    const std::vector<double> best = plain_solution(model, false);
    ExchangePool pool(original, kCapacity);
    REQUIRE(pool.publish(0, best) == mip_concurrent::PublishResult::kNewBest);
    const std::vector<Fixing> fixings = fix_every_other_integer(model, best);
    // A dual bound well below the optimum: SCIP's 1% of the gap is far more
    // than any rounding, so not even the optimum meets the bound.
    SubSolveLimits limits = kUnlimited;
    limits.objective_bound =
        mip_concurrent::min_improvement_bound(1.0, kFlugplOptimum, 0.9 * kFlugplOptimum, 0.01);
    REQUIRE(*limits.objective_bound < kFlugplOptimum - 1.0);
    const SubSolveResult result = solve(model, fixings, kFlugplOptimum, limits, pool);
    INFO(result.detail);
    REQUIRE(result.outcome == LnsOutcome::kNoBetter);
    REQUIRE(result.published == 0);
    CHECK(result.solution.empty());
    REQUIRE(pool.version() == 1);
}

namespace {

// flugpl's first integer column on which its first incumbent and its
// optimum differ.
HighsInt differing_integer(const HighsLp& model, const std::vector<double>& first,
                           const std::vector<double>& best) {
    HighsInt col = 0;
    while (col < model.num_col_ && (model.integrality_[col] != HighsVarType::kInteger ||
                                    std::round(first[col]) == std::round(best[col]))) {
        ++col;
    }
    REQUIRE(col < model.num_col_);
    return col;
}

}  // namespace

TEST_CASE("pooled bounds that cross skip the sub-solve", "[highs][lns]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    std::vector<double> lower = model.col_lower_;
    std::vector<double> upper = model.col_upper_;
    lower[0] = 1.0;
    upper[0] = 0.0;
    const SubSolveResult result = solve(model, {}, kInf, kUnlimited, pool, {}, {}, lower, upper);
    INFO(result.detail);
    REQUIRE(result.outcome == LnsOutcome::kNoBetter);
    CHECK(result.detail.contains("pooled bounds of column 0 cross"));
    CHECK(result.nodes == 0);
    CHECK(result.run_time_s == 0.0);
    CHECK(pool.version() == 0);
}

TEST_CASE("pooled bounds clamp the neighbourhood and drop the fixings they exclude",
          "[highs][lns]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    const std::vector<double> first = plain_solution(model, /*first_only=*/true);
    const std::vector<double> best = plain_solution(model, false);
    // One integer column pooled at the first incumbent's value, which the
    // optimum does not take: without the clamp the sub-solve, unfixed and
    // unlimited, ends at the optimum; with it, the column keeps the pooled
    // value.
    const HighsInt col = differing_integer(model, first, best);
    const auto c = static_cast<std::size_t>(col);
    std::vector<double> lower = model.col_lower_;
    std::vector<double> upper = model.col_upper_;
    lower[c] = upper[c] = std::round(first[c]);
    // A fixing of that column at the optimum's value lies outside the pooled
    // bounds: it is dropped, not applied and not a reason to skip.
    const bool fixed = GENERATE(false, true);
    std::vector<Fixing> fixings;
    if (fixed) {
        fixings.push_back({.col = static_cast<int>(col), .value = std::round(best[c])});
    }
    ExchangePool pool(original, kCapacity);
    const SubSolveResult result =
        solve(model, fixings, kInf, kUnlimited, pool, {}, {}, lower, upper);
    INFO("fixed " << fixed << ": " << result.detail);
    REQUIRE(result.outcome == LnsOutcome::kImproved);
    REQUIRE(is_feasible(model, result.solution));
    CHECK(std::round(result.solution[c]) == std::round(first[c]));
    CHECK(result.objective > kFlugplOptimum);
}

TEST_CASE("the LNS worker pulls the bound pool and searches within it", "[highs][lns]") {
    const HighsLp model = read(kInstancesDir + "/flugpl.mps");
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    const std::vector<double> first = plain_solution(model, /*first_only=*/true);
    const std::vector<double> best = plain_solution(model, false);
    REQUIRE(pool.publish(0, first) == mip_concurrent::PublishResult::kNewBest);
    // One integer column pooled at the optimum's value, which the first
    // incumbent does not take: valid for the optimum, so every improvement
    // the worker finds within the pool's bounds can still reach it.
    const HighsInt pinned = differing_integer(model, first, best);
    mip_concurrent::BoundPool bounds(model.col_lower_, model.col_upper_);
    const double value = std::round(best[pinned]);
    const std::vector<mip_concurrent::BoundChange> change = {
        {.col = static_cast<int>(pinned), .lower = value, .upper = value}};
    REQUIRE(bounds.publish(change) == 1);

    std::stop_source stop;
    const auto guard = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    const mip_concurrent::WorkerConfig config{
        .name = "lns", .kind = mip_concurrent::WorkerKind::kLns, .seed = kSeed};
    mip_concurrent::WorkerResult result;
    std::jthread([&] {
        result = mip_concurrent::run_lns_worker(
            model, config, stop.get_token(), guard, pool, kWorker,
            pool.model().feasibility_tolerance, [&stop] { stop.request_stop(); }, kNoMinImprove,
            &bounds);
    }).join();
    REQUIRE(stop.stop_requested());
    CHECK(result.exchange.bounds_imported == 1);
    CHECK(result.exchange.new_best >= 1);
    // The worker's best, and on the pooled column at the pooled value.
    CHECK(pool.best_entry().transform([pinned, value](const ExchangePool::PooledEntry& best) {
        return best.worker == kWorker &&
               std::round((*best.solution)[static_cast<std::size_t>(pinned)]) == value;
    }) == std::optional<bool>(true));
}

namespace {

// `model`'s root LP solution in its original columns, from a plain HiGHS
// run's root LP hook (#75), on a thread of its own; empty on a failure.
std::vector<double> root_lp(const HighsLp& model) {
    std::vector<double> x;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        mip_concurrent::cpu_long_lived(highs).value();
        highs.setOptionValue("threads", HighsInt{1});
        highs.setOptionValue("mip_max_nodes", HighsInt{1});
        highs.setRootLpHook({.run = [&x](const std::vector<double>& lp) { x = lp; }});
        if (highs.passModel(model) != HighsStatus::kError) {
            highs.run();
        }
    }).join();
    REQUIRE(x.size() == static_cast<std::size_t>(model.num_col_));
    return x;
}

double activity(const mip_concurrent::LinearRow& row, const std::vector<double>& x) {
    double sum = 0.0;
    for (std::size_t k = 0; k < row.cols.size(); ++k) {
        sum += row.values[k] * x[static_cast<std::size_t>(row.cols[k])];
    }
    return sum;
}

}  // namespace

TEST_CASE("RINS and local branching neighbourhoods give feasible solutions", "[highs][lns]") {
    // egout: binaries and continuous columns, so both operators run.  Around
    // its first incumbent, with no cutoff, so each neighbourhood, which
    // holds the reference, yields a solution.
    const HighsLp model = read(kInstancesDir + "/egout.mps");
    const OriginalModel original = original_of(model);
    const std::vector<double> reference = plain_solution(model, /*first_only=*/true);
    const std::vector<double> lp = root_lp(model);
    std::mt19937_64 rng = seeded(31);
    std::vector<Fixing> fixings;

    SECTION("RINS") {
        mip_concurrent::rins_fixings(original, reference, lp, 0.5, rng, fixings);
        REQUIRE(!fixings.empty());
        for (const Fixing& f : fixings) {
            const auto col = static_cast<std::size_t>(f.col);
            REQUIRE(original.is_integer[col]);
            REQUIRE(f.value >= original.col_lower[col]);
            REQUIRE(f.value <= original.col_upper[col]);
        }
        ExchangePool pool(original, kCapacity);
        const SubSolveResult result = solve(model, fixings, kInf, kUnlimited, pool);
        INFO(result.detail);
        REQUIRE(result.outcome != LnsOutcome::kError);
        REQUIRE(!result.solution.empty());
        CHECK(is_feasible(model, result.solution));
        CHECK(honours(fixings, result.solution));
    }
    SECTION("local branching") {
        mip_concurrent::LinearRow row;
        REQUIRE(mip_concurrent::local_branching_row(original, reference, row));
        mip_concurrent::local_branching_fixings(original, reference, 0.5, rng, fixings);
        REQUIRE(!fixings.empty());
        ExchangePool pool(original, kCapacity);
        const SubSolveResult result =
            solve(model, fixings, kInf, kUnlimited, pool, {}, {}, {}, {}, &row);
        INFO(result.detail);
        REQUIRE(result.outcome != LnsOutcome::kError);
        REQUIRE(!result.solution.empty());
        CHECK(is_feasible(model, result.solution));
        CHECK(honours(fixings, result.solution));
        CHECK(activity(row, result.solution) <= row.upper + kFeasTol);
    }
}

TEST_CASE("the LNS worker with the extended operators improves the pool", "[highs][lns]") {
    const HighsLp model = read(kInstancesDir + "/egout.mps");
    const OriginalModel original = original_of(model);
    ExchangePool pool(original, kCapacity);
    REQUIRE(pool.publish(0, plain_solution(model, /*first_only=*/true)) ==
            mip_concurrent::PublishResult::kNewBest);
    REQUIRE(pool.publish_root_lp(root_lp(model)));
    const double before = pool.best_objective();
    // As the two-operator case above: the first new best ends the run.
    std::stop_source stop;
    const auto guard = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    mip_concurrent::WorkerConfig config{
        .name = "lns", .kind = mip_concurrent::WorkerKind::kLns, .seed = kSeed};
    mip_concurrent::LnsParams params = kNoMinImprove;
    params.extended_operators = true;
    // Node limits alone, so no outcome, and hence no draw, depends on load.
    params.time_limit_s = kInf;
    mip_concurrent::WorkerResult result;
    std::jthread([&] {
        result = mip_concurrent::run_lns_worker(
            model, config, stop.get_token(), guard, pool, kWorker,
            pool.model().feasibility_tolerance, [&stop] { stop.request_stop(); }, params);
    }).join();
    INFO(result.detail);
    REQUIRE(stop.stop_requested());
    CHECK(result.detail == "lns");
    CHECK(pool.best_objective() < before);
    // At this seed the worker draws an extended operator before its first
    // new best, so their paths ran.
    using mip_concurrent::LnsOperator;
    const auto tried = [&result](LnsOperator op) {
        return result.lns[static_cast<std::size_t>(op)].tried;
    };
    CHECK(tried(LnsOperator::kRins) + tried(LnsOperator::kLocalBranching) >= 1);
}
