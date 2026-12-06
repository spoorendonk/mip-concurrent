// HiGHS's external exchange hook, this repository's HiGHS patch (#15, #16),
// driven directly: the test owns the hook's atomics and changes them from
// HiGHS's own callbacks, on the solver's thread, so when a change lands is
// fixed by the solver's sequence of events, not by timing.  The hook is idle
// until the test bumps its version, so an idle run is HiGHS's own.
//
// On flugpl, HiGHS finds four incumbents before the root LP and the optimum
// only deep in the tree, so at its first plunge it holds an incumbent worse
// than the optimum: the point every test here changes the hook at.

#include "feasibility.h"
#include "Highs.h"
#include "highs_run.h"
#include "highs_worker.h"
#include "instances.h"

#include <atomic>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

const std::string kInstancesDir = kInstancesPath;
constexpr double kInf = std::numeric_limits<double>::infinity();

// The hook's two atomics, owned by the test.
struct Exchange {
    std::atomic<double> cutoff{kInf};
    std::atomic<std::uint64_t> version{0};
};

// Lowers the cutoff to `key` and announces it, releasing, as the pool does.
void announce(Exchange& exchange, double key) {
    exchange.cutoff.store(key, std::memory_order_release);
    exchange.version.fetch_add(1, std::memory_order_release);
}

using Callback = std::function<void(int, const HighsCallbackOutput&)>;
using Pull = std::function<bool(double, std::vector<double>&, double&)>;

struct Run {
    HighsModelStatus status = HighsModelStatus::kNotset;
    double objective = 0.0;
    std::vector<double> solution;
    std::int64_t nodes = 0;
    HighsExternalExchange stats;
};

// Solves `model` single-threaded on a thread of its own (HiGHS's scheduler is
// thread-local), with `callback` on the user-solution query and the
// interrupt check, and `pull` in the hook.
Run solve(const HighsLp& model, Exchange& exchange, const Callback& callback, Pull pull = nullptr) {
    Run run;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        highs.setOptionValue("threads", HighsInt{1});
        highs.setOptionValue("random_seed", HighsInt{0});
        mip_concurrent::cpu_long_lived(highs).value();
        if (highs.passModel(model) == HighsStatus::kError) {
            return;
        }
        highs.setCallback([&](int type, const std::string& /*message*/,
                              const HighsCallbackOutput* out, HighsCallbackInput* /*in*/,
                              void* /*data*/) { callback(type, *out); });
        highs.startCallback(kCallbackMipUserSolution);
        highs.startCallback(kCallbackMipInterrupt);
        HighsExternalExchange hook;
        hook.cutoff = &exchange.cutoff;
        hook.version = &exchange.version;
        hook.pull = std::move(pull);
        highs.setExternalExchange(std::move(hook));
        if (highs.run() == HighsStatus::kError) {
            return;
        }
        run.status = highs.getModelStatus();
        run.objective = highs.getInfo().objective_function_value;
        run.solution = highs.getSolution().col_value;
        run.nodes = highs.getInfo().mip_node_count;
        run.stats = highs.getExternalExchange();
    }).join();
    REQUIRE(run.status != HighsModelStatus::kNotset);
    return run;
}

Run idle_run(const HighsLp& model) {
    Exchange exchange;
    return solve(model, exchange, [](int /*type*/, const HighsCallbackOutput& /*out*/) {});
}

bool first_plunge(int type, const HighsCallbackOutput& out) {
    return type == kCallbackMipUserSolution &&
           out.external_solution_query_origin == kExternalMipSolutionQueryOriginBeforeDive;
}

HighsLp read(const std::string& name) {
    auto model = mip_concurrent::read_model(kInstancesDir + "/" + name);
    REQUIRE(model.has_value());
    return *model;
}

double sign_of(ObjSense sense) {
    return sense == ObjSense::kMinimize ? 1.0 : -1.0;
}

// flugpl in `sense` with objective offset `offset`; a maximisation negates
// the costs, so the optimum stays the same point.
HighsLp flugpl_as(ObjSense sense, double offset) {
    HighsLp model = read("flugpl.mps");
    model.sense_ = sense;
    model.offset_ = offset;
    if (sense == ObjSense::kMaximize) {
        for (double& cost : model.col_cost_) {
            cost = -cost;
        }
    }
    return model;
}

// What a run with a cutoff announced at its first plunge saw then, and how
// many plunges it started after that.
struct Cut {
    Run run;
    double primal_bound = 0.0;
    double dual_bound = 0.0;
    std::size_t later_plunges = 0;
};

// Announces the cutoff `key_at(primal bound, dual bound)` at the first
// plunge's query: mid-solve, with the root done and an incumbent in hand.
Cut cut_at_first_plunge(const HighsLp& model, const std::function<double(double, double)>& key_at) {
    Exchange exchange;
    Cut cut;
    bool announced = false;
    cut.run = solve(model, exchange, [&](int type, const HighsCallbackOutput& out) {
        if (!first_plunge(type, out)) {
            return;
        }
        if (announced) {
            ++cut.later_plunges;
            return;
        }
        announced = true;
        cut.primal_bound = out.mip_primal_bound;
        cut.dual_bound = out.mip_dual_bound;
        announce(exchange, key_at(out.mip_primal_bound, out.mip_dual_bound));
    });
    REQUIRE(announced);
    return cut;
}

}  // namespace

TEST_CASE("an external cutoff injected mid-solve prunes, by offset and sense",
          "[highs][exchange][cutoff]") {
    struct Case {
        const char* name;
        ObjSense sense;
        double offset;
    };
    // Offsets far larger than the gaps between flugpl's incumbents, so a
    // cutoff converted without the offset, or with it in the wrong sense,
    // would cut off everything or nothing.
    const Case c = GENERATE(Case{"min_offset_positive", ObjSense::kMinimize, 1e6},
                            Case{"max_offset_negative", ObjSense::kMaximize, -1e6});
    INFO(c.name);
    const HighsLp model = flugpl_as(c.sense, c.offset);
    const auto key = [&](double objective) { return sign_of(c.sense) * objective; };

    const Run idle = idle_run(model);
    REQUIRE(idle.status == HighsModelStatus::kOptimal);
    REQUIRE(idle.stats.polls > 0);
    REQUIRE(idle.stats.changes == 0);
    const double optimum = idle.objective;

    SECTION("below every node's bound, the rest of the tree is pruned") {
        // Nothing can beat it, so the plunge that sees it is the last.
        const Cut cut = cut_at_first_plunge(
            model, [&](double /*primal*/, double dual) { return key(dual) - 1.0; });
        REQUIRE(cut.run.stats.changes == 1);
        REQUIRE(cut.run.stats.cutoffs == 1);
        REQUIRE(cut.run.stats.cutoff_time > 0.0);
        REQUIRE(cut.later_plunges == 0);
        REQUIRE(cut.run.nodes < idle.nodes);
        // The cutoff is not an incumbent: the run keeps its own, which is
        // what it held then or better, and no better than the optimum.
        REQUIRE(is_feasible(model, cut.run.solution));
        REQUIRE(key(cut.run.objective) <= key(cut.primal_bound));
        REQUIRE(key(cut.run.objective) >= key(optimum) - 1e-6);
    }
    SECTION("between the incumbent and the optimum, the optimum is still found") {
        const Cut cut = cut_at_first_plunge(model, [&](double primal, double /*dual*/) {
            return (key(primal) + key(optimum)) / 2;
        });
        REQUIRE(key(optimum) < key(cut.primal_bound));
        REQUIRE(cut.run.stats.changes == 1);
        REQUIRE(cut.run.stats.cutoffs == 1);
        REQUIRE(cut.run.stats.cutoff_time > 0.0);
        REQUIRE(cut.run.status == HighsModelStatus::kOptimal);
        REQUIRE(cut.run.objective == Catch::Approx(optimum));
        REQUIRE(is_feasible(model, cut.run.solution));
    }
}

TEST_CASE("an imported solution takes effect during a dive", "[highs][exchange][import]") {
    const HighsLp model = read("flugpl.mps");
    const Run idle = idle_run(model);
    REQUIRE(idle.status == HighsModelStatus::kOptimal);
    const double optimum = idle.objective;

    // What the solver does, in order: user-solution queries, which HiGHS
    // makes right after its poll at the root and before each plunge; pulls;
    // and interrupt checks, one of which follows each dive node's poll
    // directly.  Each with the primal bound.
    enum class Event { kQuery, kPull, kInterrupt };
    struct Logged {
        Event event;
        double primal_bound;
    };
    std::vector<Logged> log;
    Exchange exchange;
    bool announced = false;
    const Run run = solve(
        model, exchange,
        [&](int type, const HighsCallbackOutput& out) {
            if (type == kCallbackMipUserSolution) {
                log.push_back({Event::kQuery, out.mip_primal_bound});
            } else if (type == kCallbackMipInterrupt) {
                log.push_back({Event::kInterrupt, out.mip_primal_bound});
            }
            // At the first plunge's query the next poll is the one after
            // that plunge's first dive node.
            if (!announced && first_plunge(type, out)) {
                announced = true;
                announce(exchange, optimum);
            }
        },
        [&](double primal_key, std::vector<double>& x, double& objective) {
            log.push_back({Event::kPull, primal_key});
            if (!(optimum < primal_key)) {
                return false;
            }
            x = idle.solution;
            objective = optimum;
            return true;
        });
    REQUIRE(announced);
    REQUIRE(run.status == HighsModelStatus::kOptimal);
    REQUIRE(run.objective == Catch::Approx(optimum));
    REQUIRE(run.stats.changes == 1);
    REQUIRE(run.stats.imports == 1);
    REQUIRE(run.stats.import_rejects == 0);
    REQUIRE(run.stats.import_time > 0.0);
    // The import set the incumbent, so the cutoff behind it moved nothing.
    REQUIRE(run.stats.cutoffs == 0);

    std::size_t pull = 0;
    while (pull < log.size() && log[pull].event != Event::kPull) {
        ++pull;
    }
    REQUIRE(pull + 1 < log.size());
    // Worse than the optimum when pulled, so the import improved it.
    REQUIRE(log[pull].primal_bound > optimum);
    // Not a root or plunge query's poll, which the query itself follows,
    // but a dive's: the interrupt check after that node comes next, and the
    // imported solution is already the incumbent there.
    REQUIRE(log[pull + 1].event == Event::kInterrupt);
    REQUIRE(log[pull + 1].primal_bound == Catch::Approx(optimum));
}
