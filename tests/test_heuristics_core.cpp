// mip_heuristics_core on a model this repository owns: read with
// `Highs::readModel`, viewed with `make_problem`, searched by one FJ attempt
// on the caller's thread.  The solution is checked against the model's own
// column-wise matrix, never against the view FJ searched, so a view that
// misread the model cannot vouch for its own answer.

#include "deadline.h"
#include "feasibility.h"
#include "fj_worker.h"
#include "heuristic_common.h"
#include "heuristic_context.h"
#include "Highs.h"
#include "instances.h"
#include "solution_sink.h"
#include "worker_base.h"

#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

namespace {

const std::string kInstancesDir = kInstancesPath;

constexpr double kEpsilon = 1e-9;
// A worker budget that cannot bind, and the one attempt's own cap.  An
// attempt spends its whole cap, improving after its first feasible point, so
// the cap is the test's run time (2^30 takes seconds).  Effort is counted, not
// timed, and the seed is fixed, so the outcome does not depend on load: at the
// pinned mip-heuristics the first point on egout arrives between 2^23 and 2^24.
constexpr size_t kBudget = size_t{1} << 30;
constexpr size_t kAttemptBudget = size_t{1} << 25;

}  // namespace

TEST_CASE("one FJ attempt finds a feasible point of egout", "[core]") {
    Highs highs;
    highs.setOptionValue("output_flag", false);
    REQUIRE(highs.readModel(kInstancesDir + "/egout.mps") == HighsStatus::kOk);
    const HighsLp& lp = highs.getLp();

    ProblemStorage storage;
    auto made = make_problem(lp, storage, kFeasTol, kEpsilon);
    REQUIRE(made.has_value());
    const ProblemView& problem = *made;

    const ExecutionContext exec{.num_workers = 1,
                                .base_seed = heuristic_base_seed(0),
                                .deadline = Deadline{},
                                .log_options = highs.getOptions().log_options,
                                .terminator = {}};
    SolutionSink sink(*problem.integrality, /*source=*/0);
    FjWorker fj(problem, exec, sink, kBudget, kBudget, exec.worker_seed(0), /*start=*/{},
                WorkerTrace{.worker = 0, .effort_base = 0});
    REQUIRE(fj.run_attempt(kAttemptBudget).found_improvement);

    REQUIRE(sink.accepted() > 0);
    std::vector<double> x;
    REQUIRE(sink.copy_best(x));
    REQUIRE(is_feasible(lp, x));
}
