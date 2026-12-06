// The LP solvers' stop poll and the root basis hook (#95), this
// repository's HiGHS patch for racing the root LP methods (#93): a stop
// poll ends the simplex, IPX and cuPDLP-C solves of one Highs instance,
// and the top-level MIP solver's first root LP takes a basis of the
// original model's LP relaxation from the hook, before its solve or by
// stopping its simplex.  Every stop here is the poll's Nth call, never a
// clock.

#include "Highs.h"
#include "highs_run.h"
#include "instances.h"
#include "mip/HighsMipSolver.h"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace {

const std::string kInstancesDir = kInstancesPath;

HighsLp read(const std::string& name) {
    Highs highs;
    highs.setOptionValue("output_flag", false);
    REQUIRE(highs.readModel(kInstancesDir + "/" + name + ".mps") != HighsStatus::kError);
    return highs.getLp();
}

HighsLp relaxation(HighsLp model) {
    model.integrality_.clear();
    return model;
}

// True from its `n`th call on, counting its calls.
struct NthCall {
    std::int64_t n;
    std::int64_t calls = 0;
    bool operator()() { return ++calls >= n; }
};

// An LP solve of `lp` by `solver`, its stop poll true from the `stop_at`th
// call (0: no poll), on a thread of its own.
struct LpRun {
    HighsModelStatus status = HighsModelStatus::kNotset;
    HighsInt iterations = 0;
    std::int64_t polls = 0;
};

LpRun solve_lp(const HighsLp& lp, const std::string& solver, std::int64_t stop_at) {
    LpRun run;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        highs.setOptionValue("threads", HighsInt{1});
        highs.setOptionValue("solver", solver);
        highs.setOptionValue("presolve", "off");
        NthCall nth{.n = stop_at};
        const std::function<bool()> poll = std::ref(nth);
        if (stop_at > 0) {
            highs.setStopPoll(&poll);
        }
        REQUIRE(highs.passModel(lp) != HighsStatus::kError);
        (void)highs.run();
        run.status = highs.getModelStatus();
        const HighsInfo& info = highs.getInfo();
        run.iterations = info.simplex_iteration_count;
        if (solver == "pdlp") {
            run.iterations = info.pdlp_iteration_count;
        } else if (solver == "ipm") {
            run.iterations = info.ipm_iteration_count;
        }
        run.polls = nth.calls;
    }).join();
    return run;
}

// The optimal basis of `lp` (an LP), solved by a plain HiGHS LP solve.
HighsBasis optimal_basis(const HighsLp& lp) {
    HighsBasis basis;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        highs.setOptionValue("threads", HighsInt{1});
        REQUIRE(highs.passModel(lp) != HighsStatus::kError);
        REQUIRE(highs.run() == HighsStatus::kOk);
        REQUIRE(highs.getModelStatus() == HighsModelStatus::kOptimal);
        basis = highs.getBasis();
    }).join();
    REQUIRE(basis.valid);
    return basis;
}

// One option a seat sets: presolve as it is, off, or with a rule mask.
struct Presolve {
    const char* name;
    const char* presolve;
    HighsInt rule_off;
};

// The MIP's root, single-threaded and interrupted at its first limit check
// after the root LP: what the root basis hook saw, and the root LP point the
// #75 hook got.
struct RootRun {
    HighsRootBasisHook hook;
    std::vector<double> root_lp;
};

// `ready_at`: the root basis hook's `ready` is true from its `ready_at`th
// call; 0 leaves the hook off, -1 never makes it true.
RootRun solve_root(const HighsLp& model, const Presolve& presolve, const HighsBasis& basis,
                   std::int64_t ready_at) {
    RootRun run;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        highs.setOptionValue("threads", HighsInt{1});
        highs.setOptionValue("presolve", presolve.presolve);
        highs.setOptionValue("presolve_rule_off", presolve.rule_off);
        mip_concurrent::cpu_long_lived(highs).value();
        highs.setCallback(
            [&run](int, const std::string&, const HighsCallbackOutput*, HighsCallbackInput* in,
                   void*) { in->user_interrupt = static_cast<int>(!run.root_lp.empty()); });
        highs.startCallback(kCallbackMipInterrupt);
        highs.setRootLpHook({.run = [&run](const std::vector<double>& x) { run.root_lp = x; }});
        if (ready_at != 0) {
            HighsRootBasisHook hook;
            hook.ready = [nth = NthCall{.n = ready_at > 0 ? ready_at : INT64_MAX}]() mutable {
                return nth();
            };
            hook.take = [&basis](std::vector<HighsBasisStatus>& col,
                                 std::vector<HighsBasisStatus>& row) {
                col = basis.col_status;
                row = basis.row_status;
                return true;
            };
            highs.setRootBasisHook(std::move(hook));
        }
        REQUIRE(highs.passModel(model) != HighsStatus::kError);
        REQUIRE(highs.run() != HighsStatus::kError);
        run.hook = highs.getRootBasisHook();
    }).join();
    return run;
}

}  // namespace

TEST_CASE("the stop poll ends an LP solve with kInterrupt", "[highs][root-basis]") {
    const HighsLp lp = relaxation(read("egout"));
    const std::string solver = GENERATE("simplex", "ipm", "pdlp");
    INFO(solver);
    const LpRun free = solve_lp(lp, solver, 0);
    REQUIRE(free.status == HighsModelStatus::kOptimal);
    const LpRun stopped = solve_lp(lp, solver, 3);
    CHECK(stopped.status == HighsModelStatus::kInterrupt);
    CHECK(stopped.polls == 3);  // polled no more once it was true
    CHECK(stopped.iterations < free.iterations);
}

TEST_CASE("cuPDLP-C stops on the simplex terminator, set from another thread",
          "[highs][root-basis]") {
    const HighsLp lp = relaxation(read("egout"));
    std::atomic<HighsModelStatus> record{HighsModelStatus::kNotset};
    HighsModelStatus status = HighsModelStatus::kNotset;
    std::int64_t polls = 0;
    std::int64_t polls_at_stop = 0;
    std::jthread([&] {
        HighsTerminator terminator;
        terminator.initialise(1, 0, &record);
        // The 3rd termination check has another thread terminate the
        // instance, as the race's stop does, and waits for it: the next
        // check must see it.
        const std::function<bool()> poll = [&] {
            if (++polls == 3) {
                std::jthread([&] { terminator.terminate(); }).join();
                polls_at_stop = polls;
            }
            return false;
        };
        Highs highs;
        highs.setOptionValue("output_flag", false);
        highs.setOptionValue("solver", "pdlp");
        highs.setOptionValue("presolve", "off");
        highs.setSimplexTerminator(&terminator);
        highs.setStopPoll(&poll);
        REQUIRE(highs.passModel(lp) != HighsStatus::kError);
        (void)highs.run();
        status = highs.getModelStatus();
    }).join();
    CHECK(status == HighsModelStatus::kInterrupt);
    CHECK(polls_at_stop == 3);
    CHECK(polls <= polls_at_stop + 1);
}

namespace {

// The hook's three cases against a cold root, for `name` under each presolve
// option, the original LP's optimal basis solved once.
void check_root_basis(const char* name) {
    const HighsLp model = read(name);
    const HighsBasis basis = optimal_basis(relaxation(model));
    for (const Presolve& presolve : {Presolve{"default", "on", 0}, Presolve{"off", "off", 0},
                                     Presolve{"fast", "on", 114688}}) {
        INFO(name << ", presolve " << presolve.name);
        const RootRun cold = solve_root(model, presolve, basis, -1);
        CHECK(cold.hook.armed == 1);
        CHECK(cold.hook.taken == 0);
        CHECK(cold.hook.stops == 0);
        REQUIRE(std::isfinite(cold.hook.lp_objective));
        // The basis is optimal for the original model's LP; the seat's root
        // LP is that LP under the bounds its setup has tightened.  On egout
        // without presolve those bounds leave the cold solve 6 iterations,
        // and the original LP's optimal basis, primal infeasible under them,
        // takes 28 (a plain solve of the original LP takes 83 cold and 0 from
        // it).  There the hook can only promise the objective.
        const bool bounded = !(std::string(name) == "egout" && std::string(presolve.name) == "off");
        const double tolerance = 1e-6 * (1.0 + std::abs(cold.hook.lp_objective));

        // Ready before the root LP: set before its solve.
        const RootRun before = solve_root(model, presolve, basis, 1);
        CHECK(before.hook.armed == 1);
        CHECK(before.hook.taken == 1);
        CHECK(before.hook.stops == 0);
        CHECK(std::abs(before.hook.lp_objective - cold.hook.lp_objective) <= tolerance);
        CHECK((!bounded || before.hook.lp_iterations <= cold.hook.lp_iterations));

        // Ready during the root LP: its simplex stops and solves again.
        const RootRun during = solve_root(model, presolve, basis, 3);
        CHECK(during.hook.armed == 1);
        CHECK(during.hook.taken == 1);
        CHECK(during.hook.stops == 1);
        CHECK(std::abs(during.hook.lp_objective - cold.hook.lp_objective) <= tolerance);
        CHECK((!bounded || during.hook.lp_iterations <= cold.hook.lp_iterations));

        // Never ready: the root LP of a run without the hook.
        const RootRun off = solve_root(model, presolve, basis, 0);
        CHECK(off.hook.armed == 0);
        CHECK(off.root_lp == cold.root_lp);
    }
}

}  // namespace

TEST_CASE("a seat's first root LP takes the hook's basis", "[highs][root-basis]") {
    check_root_basis(GENERATE("egout", "bell5"));
}

TEST_CASE("a seat's first root LP takes the hook's basis on gesa2", "[highs][root-basis]") {
    check_root_basis("gesa2");
}
