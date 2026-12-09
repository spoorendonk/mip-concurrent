// SCIP's concurrent solve with its incumbent trace: bench/stages.py's `scip`
// arm (bench/README.md has the build line).
//
//     scip_trace <model> <threads> <time limit s> <seed>
//
// Exactly what `scip -t <threads> -r <seed> -c "set limits time <s>"
// -c "read <model>" -c concurrentopt` solves: SCIP's default plugins and
// parameters, `parallel/minnthreads` = `parallel/maxnthreads` = threads,
// `randomization/randomseedshift` = seed, `limits/time`, and
// `SCIPsolveConcurrent`.  The shell's own log cannot time the incumbents: in
// the default deterministic mode its main SCIP prints a line only when every
// solver has finished a synchronisation round, which can take minutes.  So
// this driver adds one event handler, which SCIP copies into each concurrent
// solver with the problem, and records when any solver, or the main SCIP's
// presolve, finds a new best solution.  It changes no search decision.
//
// Output: SCIP's log and statistics, then the race's result lines
// (src/main.cpp's `print_result`), which bench/stages.py reads with the
// race's parser: status, objective, dual bound, gap, time and one
// `incumbent <s> <objective> <solver>` line per improvement of the best
// over all solvers, solver 0 being the main SCIP (its presolve only); then
// `presolve <s>`, `scip time <s>` (SCIP's own solving time) and
// `trace check <ok|mismatch>`, whether the trace's last objective is SCIP's
// final primal bound: a check of the solvers' retransformed values, since
// the main SCIP's copy of the winner's solutions is left out of the trace.

#include <scip/scip.h>
#include <scip/scipdefplugins.h>
// tpi.h, unlike scip.h, declares no C linkage of its own.
extern "C" {
#include <tpi/tpi.h>
}

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

// One best solution a SCIP found.  `objective` is in the main SCIP's
// original space for the main SCIP (solver 0) and in its transformed space
// for a copy, whose original problem is the main SCIP's presolved one.
struct Found {
    double time_s;
    double objective;
    int solver;
};

// Shared by every handler.  `main` and `start` are written once before the
// solve; `found` and `copies` are written by the solvers' threads and the
// main thread's copies under `mutex`, and read after the solve, when every
// solver thread has joined.
struct Recorder {
    SCIP* main = nullptr;
    Clock::time_point start;
    std::mutex mutex;
    std::vector<Found> found;
    int copies = 0;
};

}  // namespace

// SCIP's opaque handler data, one per SCIP the handler is included in.
struct SCIP_EventhdlrData {
    Recorder* recorder;
    int solver;
};

namespace {

constexpr const char* kHandlerName = "incumbent_trace";

SCIP_RETCODE include_handler(SCIP* scip, Recorder* recorder, int solver);

SCIP_DECL_EVENTEXEC(record_best) {
    SCIP_EventhdlrData* data = SCIPeventhdlrGetData(eventhdlr);
    const double time_s =
        std::chrono::duration<double>(Clock::now() - data->recorder->start).count();
    const double objective = SCIPgetSolOrigObj(scip, SCIPeventGetSol(event));
    const std::lock_guard lock(data->recorder->mutex);
    // Once the solvers are copied the main SCIP searches no more: its best
    // solutions then are the winner's, copied back at the end, which would
    // stand in for the solvers' own (retransformed) values in the check.
    if (data->solver == 0 && data->recorder->copies > 0) {
        return SCIP_OKAY;
    }
    data->recorder->found.push_back({time_s, objective, data->solver});
    return SCIP_OKAY;
}

SCIP_DECL_EVENTINIT(catch_best) {
    SCIP_CALL(SCIPcatchEvent(scip, SCIP_EVENTTYPE_BESTSOLFOUND, eventhdlr, nullptr, nullptr));
    return SCIP_OKAY;
}

SCIP_DECL_EVENTEXIT(drop_best) {
    SCIP_CALL(SCIPdropEvent(scip, SCIP_EVENTTYPE_BESTSOLFOUND, eventhdlr, nullptr, -1));
    return SCIP_OKAY;
}

SCIP_DECL_EVENTFREE(free_data) {
    delete SCIPeventhdlrGetData(eventhdlr);
    SCIPeventhdlrSetData(eventhdlr, nullptr);
    return SCIP_OKAY;
}

// Only the main SCIP's handler copies itself, and only into the concurrent
// solvers, numbered in copy order: SCIPsolveConcurrent copies them once the
// main SCIP's presolve is done (stage PRESOLVED).  A copy made while it
// presolves is a presolver's sub-SCIP (cons_components solves each
// component in one), whose solutions cover part of the problem.  A copy's
// handler does not copy itself: its own copies are its heuristics'
// sub-MIPs, whose original space is the copy's presolved one.
SCIP_DECL_EVENTCOPY(copy_handler) {
    Recorder* recorder = SCIPeventhdlrGetData(eventhdlr)->recorder;
    if (SCIPgetStage(recorder->main) != SCIP_STAGE_PRESOLVED) {
        return SCIP_OKAY;
    }
    int solver = 0;
    {
        const std::lock_guard lock(recorder->mutex);
        solver = ++recorder->copies;
    }
    SCIP_CALL(include_handler(scip, recorder, solver));
    return SCIP_OKAY;
}

SCIP_RETCODE include_handler(SCIP* scip, Recorder* recorder, int solver) {
    SCIP_EVENTHDLR* handler = nullptr;
    SCIP_CALL(SCIPincludeEventhdlrBasic(scip, &handler, kHandlerName,
                                        "records when a new best solution is found", record_best,
                                        new SCIP_EventhdlrData{recorder, solver}));
    if (solver == 0) {
        SCIP_CALL(SCIPsetEventhdlrCopy(scip, handler, copy_handler));
    }
    SCIP_CALL(SCIPsetEventhdlrFree(scip, handler, free_data));
    SCIP_CALL(SCIPsetEventhdlrInit(scip, handler, catch_best));
    SCIP_CALL(SCIPsetEventhdlrExit(scip, handler, drop_best));
    return SCIP_OKAY;
}

// The race's status words (bench/stages.py's RACE_STATUS); SCIP's own
// otherwise.
const char* status_word(SCIP_STATUS status) {
    switch (status) {
        case SCIP_STATUS_OPTIMAL:
            return "optimal";
        case SCIP_STATUS_INFEASIBLE:
            return "infeasible";
        case SCIP_STATUS_UNBOUNDED:
            return "unbounded";
        case SCIP_STATUS_INFORUNBD:
            return "unbounded or infeasible";
        case SCIP_STATUS_TIMELIMIT:
            return "time limit";
        case SCIP_STATUS_USERINTERRUPT:
            return "interrupted";
        case SCIP_STATUS_MEMLIMIT:
            return "memory limit";
        case SCIP_STATUS_GAPLIMIT:
            return "gap limit";
        default:
            return "other";
    }
}

// SCIP's infinity as the race prints it.
double finite_or_inf(SCIP* scip, double value) {
    if (SCIPisInfinity(scip, value)) {
        return INFINITY;
    }
    return SCIPisInfinity(scip, -value) ? -INFINITY : value;
}

SCIP_RETCODE solve(const char* model, int threads, double time_limit, int seed) {
    Recorder recorder;
    SCIP* scip = nullptr;
    SCIP_CALL(SCIPcreate(&scip));
    recorder.main = scip;
    SCIP_CALL(SCIPincludeDefaultPlugins(scip));
    SCIP_CALL(include_handler(scip, &recorder, 0));
    SCIPprintVersion(scip, nullptr);
    SCIP_CALL(SCIPsetIntParam(scip, "randomization/randomseedshift", seed));
    SCIP_CALL(SCIPsetIntParam(scip, "parallel/maxnthreads", threads));
    SCIP_CALL(SCIPsetIntParam(scip, "parallel/minnthreads", threads));
    SCIP_CALL(SCIPsetRealParam(scip, "limits/time", time_limit));
    SCIP_CALL(SCIPreadProb(scip, model, nullptr));
    recorder.start = Clock::now();
    SCIP_CALL(SCIPsolveConcurrent(scip));
    const double run_s = std::chrono::duration<double>(Clock::now() - recorder.start).count();
    SCIP_CALL(SCIPprintStatistics(scip, nullptr));

    std::ranges::stable_sort(recorder.found, {}, &Found::time_s);
    const double sense = SCIPgetObjsense(scip) == SCIP_OBJSENSE_MINIMIZE ? 1.0 : -1.0;
    const double primal = finite_or_inf(scip, SCIPgetPrimalbound(scip));
    std::printf("\nstatus      %s\n", status_word(SCIPgetStatus(scip)));
    std::printf("objective   %.17g\n", primal);
    std::printf("dual bound  %.17g\n", finite_or_inf(scip, SCIPgetDualbound(scip)));
    const double gap = SCIPgetGap(scip);
    std::printf("gap         %.4g%%\n", SCIPisInfinity(scip, gap) ? INFINITY : 100.0 * gap);
    std::printf("time        %.3f\n", run_s);
    double best = INFINITY;
    for (const Found& f : recorder.found) {
        const double objective =
            f.solver == 0 ? f.objective : SCIPretransformObj(scip, f.objective);
        // Better by more than SCIP's epsilon, relative to the objective's
        // size: two solvers' equal values, retransformed, can differ in the
        // last digits.
        if (std::isinf(best) || SCIPisRelLT(scip, sense * objective, sense * best)) {
            best = objective;
            std::printf("incumbent   %.3f %.17g %d\n", f.time_s, objective, f.solver);
        }
    }
    std::printf("presolve    %.3f\n", SCIPgetPresolvingTime(scip));
    std::printf("scip time   %.3f\n", SCIPgetSolvingTime(scip));
    // Within SCIP's feasibility tolerance of the final primal bound, or no
    // solution on either side.
    const bool agrees = std::isinf(best) ? std::isinf(primal)
                                         : !std::isinf(primal) && SCIPisFeasEQ(scip, best, primal);
    std::printf("trace check %s\n", agrees ? "ok" : "mismatch");
    SCIP_CALL(SCIPfree(&scip));
    return SCIP_OKAY;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--version") {
        // What bench/stages.py's preflight reads: SCIP's version line, and
        // the threading library, which a concurrent solve needs.
        SCIP* scip = nullptr;
        if (SCIPcreate(&scip) != SCIP_OKAY) {
            return 1;
        }
        SCIPprintVersion(scip, nullptr);
        std::array<char, 128> tpi{};
        SCIPtpiGetLibraryName(tpi.data(), static_cast<int>(tpi.size()));
        std::printf("tpi %s\n", SCIPtpiIsAvailable() ? tpi.data() : "none");
        return SCIPfree(&scip) == SCIP_OKAY ? 0 : 1;
    }
    if (argc != 5) {
        std::fprintf(stderr, "usage: %s <model> <threads> <time limit s> <seed> | --version\n",
                     argv[0]);
        return 2;
    }
    const SCIP_RETCODE rc =
        solve(argv[1], std::atoi(argv[2]), std::strtod(argv[3], nullptr), std::atoi(argv[4]));
    if (rc != SCIP_OKAY) {
        SCIPprintError(rc);
        return 1;
    }
    return 0;
}
