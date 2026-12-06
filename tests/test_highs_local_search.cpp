// FJ and LocalMIP inside HiGHS's own search (#66): the patch's hook and its
// option, driven with a counting hook, and `SeatLocalSearch`, the adapter
// behind it.  Every run is bounded by nodes or by the heuristics' effort,
// never by the clock.

#include "feasibility.h"
#include "fj.h"
#include "heuristic_common.h"
#include "heuristic_context.h"
#include "Highs.h"
#include "highs_local_search.h"
#include "highs_run.h"
#include "highs_worker.h"
#include "instances.h"
#include "local_mip.h"
#include "race.h"
#include "small_models.h"
#include "solution_sink.h"

#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using mip_concurrent::SeatLocalSearch;
using mip_concurrent::TreeLocalSearch;
using mip_concurrent::WorkerConfig;
using mip_concurrent::WorkerKind;

namespace {

const std::string kInstancesDir = kInstancesPath;
constexpr double kSmallMatrixValue = 1e-9;

HighsLp read(const std::string& name) {
    auto model = mip_concurrent::read_model(kInstancesDir + "/" + name);
    REQUIRE(model.has_value());
    return *model;
}

// What one call of the hook saw.
struct Call {
    HighsInt depth = 0;
    bool sizes_match = false;
};

// Solves `model` single-threaded on a thread of its own (HiGHS's scheduler
// is thread-local) with `freq` and `hook`, presolve off so the hook's model
// is `model` itself, the mip-heuristics presolve chain off, and at most
// `max_nodes` nodes; returns the hook as the run left it.
HighsLocalSearchHook solve(const HighsLp& model, HighsInt freq, HighsLocalSearchHook hook,
                           HighsInt max_nodes, bool allow_restart = true,
                           double* objective_out = nullptr, bool sub_mips = true) {
    HighsLocalSearchHook after;
    std::jthread([&] {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        mip_concurrent::cpu_long_lived(highs).value();
        highs.setOptionValue("threads", HighsInt{1});
        highs.setOptionValue("random_seed", HighsInt{0});
        highs.setOptionValue("presolve", "off");
        highs.setOptionValue("mip_heuristic_fj_effort", 0.0);
        highs.setOptionValue("mip_heuristic_fpr_effort", 0.0);
        highs.setOptionValue("mip_heuristic_local_mip_effort", 0.0);
        highs.setOptionValue("mip_max_nodes", max_nodes);
        highs.setOptionValue("mip_allow_restart", allow_restart);
        for (const char* option : {"mip_heuristic_run_rens", "mip_heuristic_run_root_reduced_cost",
                                   "mip_heuristic_run_rins"}) {
            highs.setOptionValue(option, sub_mips);
        }
        REQUIRE(highs.setOptionValue("mip_local_search_freq", freq) == HighsStatus::kOk);
        REQUIRE(highs.passModel(model) != HighsStatus::kError);
        highs.setLocalSearchHook(std::move(hook));
        REQUIRE(highs.run() != HighsStatus::kError);
        after = highs.getLocalSearchHook();
        if (objective_out != nullptr) {
            *objective_out = highs.getInfo().objective_function_value;
        }
    }).join();
    return after;
}

// A hook that records its calls and finds nothing.
HighsLocalSearchHook counting(std::vector<Call>& calls) {
    HighsLocalSearchHook hook;
    hook.run = [&calls](const HighsLp& model, const std::vector<double>& lower,
                        const std::vector<double>& upper, const std::vector<double>& incumbent,
                        HighsInt depth, const std::function<bool()>& /*stopped*/,
                        const std::function<bool(const std::vector<double>&, bool)>& /*submit*/) {
        const auto ncol = static_cast<std::size_t>(model.num_col_);
        calls.push_back({.depth = depth,
                         .sizes_match = lower.size() == ncol && upper.size() == ncol &&
                                        (incumbent.empty() || incumbent.size() == ncol)});
    };
    return hook;
}

// What `SeatLocalSearch` handed to `submit`.
struct Submitted {
    std::vector<double> x;
    bool local_mip = false;
    // The incumbent's objective when it was offered; +inf for none.
    double incumbent_objective = 0.0;
};

double objective(const HighsLp& model, const std::vector<double>& x) {
    double value = model.offset_;
    for (HighsInt j = 0; j < model.num_col_; ++j) {
        value += model.col_cost_[j] * x[j];
    }
    return value;
}

}  // namespace

TEST_CASE("the local search hook runs at the root and at depth multiples of its frequency",
          "[highs][local-search]") {
    const HighsLp model = read("flugpl.mps");
    std::vector<Call> calls;
    const HighsLocalSearchHook after = solve(model, 3, counting(calls), 2000);
    REQUIRE_FALSE(calls.empty());
    CHECK(calls.front().depth == 0);
    std::int64_t roots = 0;
    std::int64_t tree = 0;
    for (const Call& call : calls) {
        INFO(call.depth);
        CHECK(call.sizes_match);
        CHECK(call.depth % 3 == 0);
        ++(call.depth == 0 ? roots : tree);
    }
    CHECK(tree > 0);
    CHECK(after.root_calls == roots);
    CHECK(after.tree_calls == tree);
    CHECK(after.solutions == 0);
}

TEST_CASE("the local search hook runs at the root only at frequency 0", "[highs][local-search]") {
    std::vector<Call> calls;
    const HighsLocalSearchHook after = solve(read("flugpl.mps"), 0, counting(calls), 2000);
    REQUIRE_FALSE(calls.empty());
    for (const Call& call : calls) {
        CHECK(call.depth == 0);
    }
    CHECK(after.tree_calls == 0);
    CHECK(std::cmp_equal(after.root_calls, calls.size()));
}

TEST_CASE("the local search hook runs once at a root, not again in the first dive",
          "[highs][local-search]") {
    // Without restarts there is one run, so one root: the dive that starts
    // at the root node must not call the hook a second time.
    std::vector<Call> calls;
    const HighsLocalSearchHook after =
        solve(read("flugpl.mps"), 0, counting(calls), 2000, /*allow_restart=*/false);
    CHECK(calls.size() == 1);
    CHECK(after.root_calls == 1);
    CHECK(after.tree_calls == 0);
}

TEST_CASE("an incumbent the hook finds in the tree is the solver's and ends the search there",
          "[highs][local-search]") {
    // The optimum handed over at the first tree call: it becomes the
    // incumbent there (a root call would let the root's own cutoff settle it),
    // the node it was found at is checked against the new cutoff, and the
    // search finishes at the optimum with no further improvement.  Without
    // the root sub-MIPs (RENS, reduced cost, RINS), which since HiGHS v1.16
    // find flugpl's optimum before the tree.
    const HighsLp model = read("flugpl.mps");
    double optimum = 0.0;
    std::vector<double> best;
    {
        Highs highs;
        highs.setOptionValue("output_flag", false);
        mip_concurrent::cpu_long_lived(highs).value();
        std::jthread([&] {
            highs.setOptionValue("threads", HighsInt{1});
            highs.setOptionValue("presolve", "off");
            REQUIRE(highs.passModel(model) != HighsStatus::kError);
            REQUIRE(highs.run() != HighsStatus::kError);
            best = highs.getSolution().col_value;
            optimum = highs.getInfo().objective_function_value;
        }).join();
    }
    bool handed = false;
    std::vector<bool> taken;
    HighsLocalSearchHook hook;
    hook.run = [&](const HighsLp& /*model*/, const std::vector<double>& /*lower*/,
                   const std::vector<double>& /*upper*/, const std::vector<double>& /*incumbent*/,
                   HighsInt depth, const std::function<bool()>& /*stopped*/,
                   const std::function<bool(const std::vector<double>&, bool)>& submit) {
        if (depth > 0 && !handed) {
            handed = true;
            taken.push_back(submit(best, /*local_mip=*/true));
            // The same point again does not improve.
            taken.push_back(submit(best, /*local_mip=*/true));
        }
    };
    double objective = 0.0;
    const HighsLocalSearchHook after =
        solve(model, 1, std::move(hook), 100000, true, &objective, false);
    REQUIRE(handed);
    CHECK(taken == std::vector<bool>{true, false});
    CHECK(after.solutions == 1);
    CHECK(objective == optimum);
}

TEST_CASE("the local search hook never runs at HiGHS's default frequency",
          "[highs][local-search]") {
    std::vector<Call> calls;
    const HighsLocalSearchHook after = solve(read("flugpl.mps"), -1, counting(calls), 2000);
    CHECK(calls.empty());
    CHECK(after.root_calls + after.tree_calls == 0);
}

TEST_CASE("SeatLocalSearch offers HiGHS feasible solutions, LocalMIP's only better ones",
          "[highs][local-search]") {
    const HighsLp model = read("p0548.mps");
    std::vector<Submitted> submitted;
    // Owned by the solve's thread: the hook runs there, and `run` is called
    // through it on that thread.
    std::unique_ptr<SeatLocalSearch> search;
    HighsLocalSearchHook hook;
    hook.run = [&](const HighsLp& presolved, const std::vector<double>& lower,
                   const std::vector<double>& upper, const std::vector<double>& incumbent,
                   HighsInt depth, const std::function<bool()>& stopped,
                   const std::function<bool(const std::vector<double>&, bool)>& submit) {
        if (!search) {
            search = std::make_unique<SeatLocalSearch>(0, kFeasTol, kSmallMatrixValue);
        }
        const auto recording = [&](const std::vector<double>& x, bool local_mip) {
            submitted.push_back({.x = x,
                                 .local_mip = local_mip,
                                 .incumbent_objective = incumbent.empty()
                                                            ? kHighsInf
                                                            : objective(presolved, incumbent)});
            return submit(x, local_mip);
        };
        search->run(presolved, lower, upper, incumbent, depth, stopped, recording);
    };
    const HighsLocalSearchHook after = solve(model, 0, std::move(hook), 1);
    CHECK(after.root_calls >= 1);
    REQUIRE_FALSE(submitted.empty());
    for (const Submitted& s : submitted) {
        CHECK(is_feasible(model, s.x));
        if (s.local_mip) {
            CHECK(objective(model, s.x) < s.incumbent_objective);
        }
    }
    CHECK(after.solutions >= 1);
}

TEST_CASE("SeatLocalSearch's FJ stops at HiGHS's FJ limits", "[highs][local-search]") {
    // HighsFeasibilityJump.cpp: nnz << 8 without improvement, nnz << 10 in
    // all, and either ends the one run.
    constexpr std::size_t kNnz = 1000;
    const auto budget = SeatLocalSearch::fj_budget(kNnz);
    CHECK(budget.worker_stale == kNnz << 8);
    CHECK(budget.per_worker == kNnz << 10);
    CHECK(budget.fj_stall_ends_run);
    CHECK(budget.stale == std::numeric_limits<std::size_t>::max());
    CHECK(budget.total == std::numeric_limits<std::size_t>::max());
    CHECK(SeatLocalSearch::fj_budget(0).worker_stale == 1);
    CHECK(SeatLocalSearch::fj_budget(0).per_worker == 1);
}

TEST_CASE("SeatLocalSearch's LocalMIP stops at SCIP's localsearch limit", "[highs][local-search]") {
    // heur_localsearch.c: maxeffortfac x (nnz + objective nonzeros) without
    // progress ends the one run, and nothing else does.
    constexpr std::size_t kSize = 1000;
    constexpr std::size_t kUnbounded = std::numeric_limits<std::size_t>::max();
    const auto budget = SeatLocalSearch::local_mip_budget(kSize);
    CHECK(budget.worker_stale == kSize * SeatLocalSearch::kLocalMipPatience);
    CHECK(budget.local_mip_stall_ends_run);
    CHECK(budget.stale == kUnbounded);
    CHECK(budget.per_worker == kUnbounded);
    CHECK(budget.total == kUnbounded);
    CHECK(SeatLocalSearch::local_mip_budget(0).worker_stale == 1);

    // The ablation: the same patience, on the slot's effort since the
    // sink's best moved, with retired workers rebuilt.
    const auto before = SeatLocalSearch::local_mip_budget(kSize, /*violations=*/false);
    CHECK(before.stale == kSize * SeatLocalSearch::kLocalMipPatience);
    CHECK(before.worker_stale == kUnbounded);
    CHECK_FALSE(before.local_mip_stall_ends_run);
    CHECK(before.attempt_cap == budget.attempt_cap);
}

namespace {

// minimise sum x  s.t.  x_i >= 1, x binary: from zero every LocalMIP move
// fixes one violated row, so its violations fall all the way to the one
// feasible point, all ones.
HighsLp falling_violations_model(HighsInt n) {
    HighsLp lp;
    lp.num_col_ = n;
    lp.num_row_ = n;
    lp.col_cost_.assign(n, 1.0);
    lp.col_lower_.assign(n, 0.0);
    lp.col_upper_.assign(n, 1.0);
    lp.integrality_.assign(n, HighsVarType::kInteger);
    lp.row_lower_.assign(n, 1.0);
    lp.row_upper_.assign(n, kHighsInf);
    lp.a_matrix_.format_ = MatrixFormat::kColwise;
    lp.a_matrix_.num_col_ = n;
    lp.a_matrix_.num_row_ = n;
    lp.a_matrix_.start_.resize(n + 1);
    for (HighsInt j = 0; j <= n; ++j) {
        lp.a_matrix_.start_[j] = j;
    }
    lp.a_matrix_.index_.resize(n);
    for (HighsInt j = 0; j < n; ++j) {
        lp.a_matrix_.index_[j] = j;
    }
    lp.a_matrix_.value_.assign(n, 1.0);
    return lp;
}

// Keeps the first solution and stops the run there, as the seat's LocalMIP
// stops at its first better solution.
class FirstSolution final : public SolutionSink {
public:
    FirstSolution(const ProblemView& view, std::atomic<bool>& stop)
        : SolutionSink(*view.integrality, 0), stop_(stop) {}
    std::vector<double> first;

protected:
    void on_accept(double /*objective*/, const std::vector<double>& solution, int /*source*/,
                   const WorkerTrace& /*trace*/, size_t /*effort_at*/) override {
        if (first.empty()) {
            first = solution;
            stop_.store(true);
        }
    }

private:
    std::atomic<bool>& stop_;
};

}  // namespace

TEST_CASE("SeatLocalSearch's LocalMIP with no incumbent runs on while violations fall",
          "[highs][local-search]") {
    // A root where FJ found nothing (#89): no incumbent, so the bound to
    // beat is infinite, and the zero start violates every row.  The run is
    // the seat's budget over a size whose patience is a quarter of the
    // effort to the first solution or less.
    constexpr HighsInt kRows = 4096;
    const HighsLp model = falling_violations_model(kRows);
    ProblemStorage storage;
    const auto view = make_problem(model, storage, kFeasTol, kSmallMatrixValue);
    REQUIRE(view.has_value());
    HighsOptions quiet;
    quiet.output_flag = false;
    std::atomic<bool> stop{false};
    const ExecutionContext exec{.num_workers = 1,
                                .base_seed = heuristic_base_seed(0),
                                .deadline = {},
                                .log_options = quiet.log_options,
                                .terminator = [] { return false; },
                                .stop = &stop};
    const RestartSource zero = [](Rng& /*rng*/, std::vector<double>& out) {
        out.assign(kRows, 0.0);
        return true;
    };
    struct Run {
        std::size_t effort = 0;
        std::vector<double> first;
    };
    const auto run = [&](const HeuristicBudget& budget) {
        stop.store(false);
        FirstSolution sink(*view, stop);
        const std::size_t effort =
            local_mip::run_until_stopped(*view, budget, exec, /*worker=*/0, zero, sink);
        return Run{.effort = effort, .first = std::move(sink.first)};
    };

    // The effort to the first solution with a patience far beyond it.
    const Run calibrate = run(SeatLocalSearch::local_mip_budget(std::size_t{1} << 40));
    REQUIRE_FALSE(calibrate.first.empty());
    const std::size_t size = calibrate.effort / 4 / SeatLocalSearch::kLocalMipPatience;
    REQUIRE(size > 0);
    const HeuristicBudget budget = SeatLocalSearch::local_mip_budget(size);
    const std::size_t patience = budget.worker_stale;

    // No SECTIONs: Catch2 would rerun the calibration once per section.
    // The seat's rule: the run goes on past one patience to a solution.
    const Run seat = run(budget);
    CHECK(seat.effort > 2 * patience);
    REQUIRE_FALSE(seat.first.empty());
    CHECK(is_feasible(model, seat.first));
    // The rule before #89, a new best only: the run ends at one patience.
    const Run old = run(SeatLocalSearch::local_mip_budget(size, /*violations=*/false));
    CHECK(old.effort < 2 * patience);
    CHECK(old.first.empty());
}

TEST_CASE("SeatLocalSearch's FJ finds a root solution from scratch", "[highs][local-search]") {
    // With no incumbent, FJ's limits leave it time to find a solution of
    // lseu.  lseu is far below FJ's callback cadence (see the header),
    // where both limits are that cadence, so this checks the outcome, not
    // the limits: mip-heuristics tests them.
    const HighsLp model = read("lseu.mps");
    std::vector<Submitted> submitted;
    const std::function<bool(const std::vector<double>&, bool)> keep =
        [&](const std::vector<double>& x, bool local_mip) {
            submitted.push_back({.x = x, .local_mip = local_mip});
            return true;
        };
    const std::function<bool()> never = [] { return false; };
    std::jthread([&] {
        SeatLocalSearch search(0, kFeasTol, kSmallMatrixValue);
        search.run(model, model.col_lower_, model.col_upper_, {}, /*depth=*/0, never, keep);
    }).join();
    REQUIRE_FALSE(submitted.empty());
    CHECK_FALSE(submitted.front().local_mip);
    CHECK(is_feasible(model, submitted.front().x));
}

namespace {

// Records every solution FJ's own pool accepts, in order.
class Recording final : public SolutionSink {
public:
    explicit Recording(const ProblemView& view) : SolutionSink(*view.integrality, 0) {}
    std::vector<std::vector<double>> accepted;

protected:
    void on_accept(double /*objective*/, const std::vector<double>& solution, int /*source*/,
                   const WorkerTrace& /*trace*/, size_t /*effort_at*/) override {
        accepted.push_back(solution);
    }
};

// Every solution of the FJ run the seat's first call makes over `model`
// (its seed, its budget), from `start` if it is not empty, else fresh.
std::vector<std::vector<double>> fj_solutions(const HighsLp& model,
                                              const std::vector<double>& start) {
    ProblemStorage storage;
    const auto view = make_problem(model, storage, kFeasTol, kSmallMatrixValue);
    REQUIRE(view.has_value());
    HighsOptions quiet;
    quiet.output_flag = false;
    std::atomic<bool> stop{false};
    const ExecutionContext exec{.num_workers = 1,
                                .base_seed = heuristic_base_seed(0),
                                .deadline = {},
                                .log_options = quiet.log_options,
                                .terminator = [] { return false; },
                                .stop = &stop,
                                .fj_native_equal = quiet.mip_heuristic_fj_native_equal};
    Recording recording(*view);
    const RestartSource source = [&start](Rng& /*rng*/, std::vector<double>& out) {
        out = start;
        return !start.empty();
    };
    static_cast<void>(fj::run_until_stopped(*view, SeatLocalSearch::fj_budget(view->nnz), exec,
                                            /*worker=*/0, source, recording));
    return std::move(recording.accepted);
}

}  // namespace

TEST_CASE("SeatLocalSearch's FJ runs to its limits and offers its last solution",
          "[highs][local-search]") {
    // HighsFeasibilityJump.cpp keeps FJ's last solution and tries it once
    // the run ends.  The same FJ run as the seat's first call (its seed, its
    // budget, a fresh start), recorded: the seat offers its last solution
    // alone, where on lseu FJ improves more than once.
    const HighsLp model = read("lseu.mps");
    const std::vector<std::vector<double>> solutions = fj_solutions(model, {});
    REQUIRE(solutions.size() >= 2);

    std::vector<std::vector<double>> offered;
    const std::function<bool(const std::vector<double>&, bool)> keep =
        [&](const std::vector<double>& x, bool /*local_mip*/) {
            offered.push_back(x);
            return true;
        };
    const std::function<bool()> never = [] { return false; };
    std::jthread([&] {
        // FJ alone, below the root.
        SeatLocalSearch search(0, kFeasTol, kSmallMatrixValue, TreeLocalSearch::kFj);
        search.run(model, model.col_lower_, model.col_upper_, {}, /*depth=*/1, never, keep);
    }).join();
    REQUIRE(offered.size() == 1);
    CHECK(offered.front() == solutions.back());
    CHECK(is_feasible(model, offered.front()));
}

TEST_CASE("SeatLocalSearch's FJ starts afresh, not from the incumbent", "[highs][local-search]") {
    // An incumbent changes neither FJ's run nor what it offers, where FJ
    // from that incumbent would end elsewhere.
    const HighsLp model = read("lseu.mps");
    const std::function<bool()> never = [] { return false; };
    const auto fj_offer = [&](const std::vector<double>& incumbent) {
        std::vector<std::vector<double>> offered;
        const std::function<bool(const std::vector<double>&, bool)> keep =
            [&](const std::vector<double>& x, bool /*local_mip*/) {
                offered.push_back(x);
                return true;
            };
        std::jthread([&] {
            SeatLocalSearch search(0, kFeasTol, kSmallMatrixValue, TreeLocalSearch::kFj);
            search.run(model, model.col_lower_, model.col_upper_, incumbent, /*depth=*/1, never,
                       keep);
        }).join();
        REQUIRE(offered.size() == 1);
        return offered.front();
    };
    const std::vector<double> fresh = fj_offer({});
    std::vector<double> incumbent = model.col_upper_;
    std::ranges::replace_if(incumbent, [](double u) { return !std::isfinite(u); }, 0.0);
    const std::vector<std::vector<double>> from_incumbent = fj_solutions(model, incumbent);
    REQUIRE_FALSE(from_incumbent.empty());
    REQUIRE(from_incumbent.back() != fresh);
    CHECK(fj_offer(incumbent) == fresh);
}

TEST_CASE("SeatLocalSearch's FJ offers nothing once a stop lands mid-run",
          "[highs][local-search]") {
    // The stop comes from HiGHS's terminator, which FJ polls between its
    // attempts, so it lands inside FJ's run on the worker's own thread: at
    // the last poll of the run an unstopped call makes, once FJ has found
    // what it offers.
    const HighsLp model = read("lseu.mps");
    const auto run = [&](std::size_t stop_at, std::size_t& seen) {
        std::size_t submits = 0;
        const std::function<bool(const std::vector<double>&, bool)> count =
            [&](const std::vector<double>& /*x*/, bool /*local_mip*/) {
                ++submits;
                return true;
            };
        std::jthread([&] {
            SeatLocalSearch search(0, kFeasTol, kSmallMatrixValue, TreeLocalSearch::kFj);
            const std::function<bool()> terminator = [&] {
                if (++seen == stop_at) {
                    search.stop();
                }
                return false;
            };
            search.run(model, model.col_lower_, model.col_upper_, {}, /*depth=*/1, terminator,
                       count);
        }).join();
        return submits;
    };
    std::size_t unstopped = 0;
    REQUIRE(run(0, unstopped) == 1);
    REQUIRE(unstopped >= 1);
    std::size_t stopped = 0;
    CHECK(run(unstopped, stopped) == 0);
    CHECK(stopped == unstopped);
}

TEST_CASE("SeatLocalSearch searches within the bounds it is handed", "[highs][local-search]") {
    const HighsLp model = read("p0548.mps");
    const auto ncol = static_cast<std::size_t>(model.num_col_);
    std::vector<std::vector<double>> found;
    const std::function<bool(const std::vector<double>&, bool)> keep =
        [&](const std::vector<double>& x, bool /*local_mip*/) {
            found.push_back(x);
            return true;
        };
    const std::function<bool()> never = [] { return false; };
    std::jthread([&] {
        SeatLocalSearch search(0, kFeasTol, kSmallMatrixValue);
        search.run(model, model.col_lower_, model.col_upper_, {}, /*depth=*/0, never, keep);
        REQUIRE_FALSE(found.empty());
        // A box around the call's first offer over every other column: a node
        // of a tree that solution lies in.
        const std::vector<double> anchor = found.front();
        std::vector<double> lower = model.col_lower_;
        std::vector<double> upper = model.col_upper_;
        for (std::size_t j = 0; j < ncol; j += 2) {
            lower[j] = anchor[j];
            upper[j] = anchor[j];
        }
        found.clear();
        search.run(model, lower, upper, {}, /*depth=*/0, never, keep);
        REQUIRE_FALSE(found.empty());
        for (const std::vector<double>& x : found) {
            CHECK(is_feasible(model, x));
            for (std::size_t j = 0; j < ncol; j += 2) {
                CHECK(x[j] == anchor[j]);
            }
        }
    }).join();
}

TEST_CASE("SeatLocalSearch runs one heuristic below the root when its tree mode says so",
          "[highs][local-search]") {
    // At a root both run, whatever the mode; at depth 1 the periodic-FJ
    // seat's mode runs FJ alone and the periodic-LS seat's LocalMIP alone.
    // x + y in [3, 10], minimised: FJ finds a point at once.
    const HighsLp model = two_integer_mip(ObjSense::kMinimize, 3.0, 10.0, 10.0);
    const std::function<bool()> never = [] { return false; };
    // Which heuristic offered each solution, and the first one offered.
    const auto sources = [&](TreeLocalSearch tree, HighsInt depth,
                             const std::vector<double>& incumbent, std::vector<double>* first) {
        std::vector<bool> by_local_mip;
        const std::function<bool(const std::vector<double>&, bool)> keep =
            [&](const std::vector<double>& x, bool local_mip) {
                if (first != nullptr && by_local_mip.empty()) {
                    *first = x;
                }
                by_local_mip.push_back(local_mip);
                return true;
            };
        std::jthread([&] {
            SeatLocalSearch search(0, kFeasTol, kSmallMatrixValue, tree);
            search.run(model, model.col_lower_, model.col_upper_, incumbent, depth, never, keep);
        }).join();
        return by_local_mip;
    };
    std::vector<double> fj_solution;
    const std::vector<bool> root = sources(TreeLocalSearch::kLocalMip, 0, {}, &fj_solution);
    REQUIRE_FALSE(root.empty());
    CHECK_FALSE(root.front());

    const std::vector<bool> fj = sources(TreeLocalSearch::kFj, 1, {}, nullptr);
    REQUIRE_FALSE(fj.empty());
    CHECK(std::ranges::none_of(fj, std::identity{}));

    // LocalMIP alone, from FJ's solution as the incumbent: FJ offers nothing.
    CHECK(std::ranges::all_of(sources(TreeLocalSearch::kLocalMip, 1, fj_solution, nullptr),
                              std::identity{}));
}

TEST_CASE("SeatLocalSearch skips LocalMIP once stopped", "[highs][local-search]") {
    const HighsLp model = read("p0548.mps");
    std::vector<bool> by_local_mip;
    const std::function<bool(const std::vector<double>&, bool)> keep =
        [&](const std::vector<double>& /*x*/, bool local_mip) {
            by_local_mip.push_back(local_mip);
            return true;
        };
    const std::function<bool()> always = [] { return true; };
    std::jthread([&] {
        SeatLocalSearch search(0, kFeasTol, kSmallMatrixValue);
        search.run(model, model.col_lower_, model.col_upper_, {}, /*depth=*/0, always, keep);
    }).join();
    CHECK(by_local_mip.size() <= 1);
    for (const bool local_mip : by_local_mip) {
        CHECK_FALSE(local_mip);
    }
}

TEST_CASE("SeatLocalSearch's stop ends the call it lands in and every later one",
          "[highs][local-search]") {
    const HighsLp model = read("p0548.mps");
    const std::function<bool()> never = [] { return false; };
    std::jthread([&] {
        SeatLocalSearch search(0, kFeasTol, kSmallMatrixValue);
        std::size_t submits = 0;
        // The stop comes from the call's own first submit: the heuristic it
        // lands in ends at its next poll, and no other one starts.
        const std::function<bool(const std::vector<double>&, bool)> stop_at_first =
            [&](const std::vector<double>& /*x*/, bool /*local_mip*/) {
                ++submits;
                search.stop();
                return true;
            };
        search.run(model, model.col_lower_, model.col_upper_, {}, /*depth=*/0, never,
                   stop_at_first);
        CHECK(submits == 1);
        // Stopped, a later call searches nothing.
        search.run(model, model.col_lower_, model.col_upper_, {}, /*depth=*/0, never,
                   stop_at_first);
        CHECK(submits == 1);
    }).join();
    // Stopped before its first call.
    std::size_t submits = 0;
    const std::function<bool(const std::vector<double>&, bool)> count =
        [&](const std::vector<double>& /*x*/, bool /*local_mip*/) {
            ++submits;
            return true;
        };
    std::jthread([&] {
        SeatLocalSearch search(0, kFeasTol, kSmallMatrixValue);
        search.stop();
        search.run(model, model.col_lower_, model.col_upper_, {}, /*depth=*/0, never, count);
    }).join();
    CHECK(submits == 0);
}

TEST_CASE("SeatLocalSearch's stop from another thread ends a running call",
          "[highs][local-search][race]") {
    // Another thread stops the search while the call waits in its first
    // submit, so the stop lands mid-call from off the worker's thread, as the
    // race's stop callback does; nothing is offered after it.
    const HighsLp model = read("p0548.mps");
    const std::function<bool()> never = [] { return false; };
    std::size_t submits = 0;
    std::jthread([&] {
        SeatLocalSearch search(0, kFeasTol, kSmallMatrixValue);
        const std::function<bool(const std::vector<double>&, bool)> stopped_elsewhere =
            [&](const std::vector<double>& /*x*/, bool /*local_mip*/) {
                ++submits;
                if (submits == 1) {
                    std::jthread([&search] { search.stop(); }).join();
                }
                return true;
            };
        search.run(model, model.col_lower_, model.col_upper_, {}, /*depth=*/0, never,
                   stopped_elsewhere);
        // The call submits once either way; that the stop landed shows in a
        // later call, which an unstopped search would submit from.
        search.run(model, model.col_lower_, model.col_upper_, {}, /*depth=*/0, never,
                   stopped_elsewhere);
    }).join();
    CHECK(submits == 1);
}

TEST_CASE("drop_seat_local_search turns the hook off in MIP workers only",
          "[highs][local-search]") {
    std::vector<WorkerConfig> configs(3);
    configs[0].options.push_back({.name = "mip_local_search_freq", .value = "20"});
    configs[1].kind = WorkerKind::kLocalMip;
    configs[2].kind = WorkerKind::kLns;
    mip_concurrent::drop_seat_local_search(configs);
    REQUIRE(configs[0].options.size() == 2);
    CHECK(configs[0].options.back().name == "mip_local_search_freq");
    CHECK(configs[0].options.back().value == "-1");
    CHECK(mip_concurrent::check_options(configs[0].options).has_value());
    CHECK(configs[1].options.empty());
    CHECK(configs[2].options.empty());
}
