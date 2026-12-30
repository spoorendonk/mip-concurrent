#pragma once

// The library's types that name no HiGHS type: the race's options, its result
// and the callbacks a caller may give it.  `highs_api.h` declares the entry
// points that take a HiGHS model with them; the race's own headers include
// this one, so the command line, Python and C++ share one set of defaults.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mip_concurrent {

// The race's optimality tolerances, as HiGHS's `mip_rel_gap` and
// `mip_abs_gap`, whose defaults these are.  Held race-wide: each MIP worker
// runs with them too, and a config may not set its own.
struct GapLimits {
    double relative = 1e-4;
    double absolute = 1e-6;

    bool operator==(const GapLimits&) const = default;
};

// Which variable bounds the HiGHS workers share through the race's bound
// pool: none, the integer columns' only, or every column's, exactly, as SCIP
// shares them (the default).
enum class BoundSharing : std::uint8_t { kOff, kIntegers, kAll };

// What a race sharing bounds confines to its dual worker besides symmetry
// handling: only the strong dual reductions, which keep only some optimal
// solutions, as SCIP's concurrent solver confines them (the default; the
// weak ones keep every optimum, so every seat may run them and its bounds
// still keep every optimum the dual worker keeps), or every dual presolve
// reduction (`--confine-dual-reductions`).
enum class DualConfinement : std::uint8_t { kAll, kStrong };

// The point a stalled LocalMIP search restarts from (mip-heuristics'
// `RestartPoint`).  Its base is the worker's restart point
// from the race's pool (the best, or with `crossover_restarts` a draw).
// `kDefault`: the base perturbed, or while the race's pool gives none a draw
// from LocalMIP's own pool, perturbed.  `kBest`: the base unperturbed,
// Local-MIP v2's `restart = best`, else LocalMIP's own best.  `kHybrid`:
// Local-MIP v2's hybrid restart on that point, each column with both bounds
// finite keeping its value or, on an even coin, taking a random one within
// them.  FJ's restart is not exposed: a stalled FJ has no point to restart
// from until the race's pool holds one, and then hands over to LocalMIP
// within two attempts, so a policy other than `kDefault` would act only in
// that window.
enum class HeuristicRestart : std::uint8_t { kDefault, kBest, kHybrid };

// Whether the race runs the side race of the root LP (`HeuristicSettings`).
enum class RootLpRace : std::uint8_t { kOff, kOn, kAuto };

// The LNS, LocalMIP and FJ workers' tunables, race-wide; the command line
// sets them.  The four budgets default to mip-heuristics' presolve defaults
// (its `mip_heuristic_<name>_effort` and `_patience` options).
struct HeuristicSettings {
    // The side race of the root LP: IPX and PDLP on the original LP
    // relaxation, the first optimal basis handed to every HiGHS seat's first
    // root LP.  `kAuto` starts it when the original model has at least
    // `root_lp_race_min_nonzeros` nonzeros.
    RootLpRace root_lp_race = RootLpRace::kOff;
    double root_lp_race_min_nonzeros = 1e5;
    // One LNS neighbourhood's sub-solve time limit, in seconds; infinity is
    // none, leaving its node limit alone.  Not SCIP's: a sub-SCIP gets
    // whatever is left of the main solve's time, so SCIP has no
    // per-neighbourhood limit, but a separate HiGHS can spend long in
    // presolve or the root LP before its node limit means anything.
    double lns_time_limit_s = 5.0;
    // `lns_min_improve`: the share of the gap between the pool's best and
    // the race's dual bound a neighbourhood must close, in [0, 1); SCIP
    // ALNS's `minimprove` 0.01 by default.  `lns_pool_bounds`: a
    // neighbourhood's bounds are clamped to the bound pool's, as SCIP's
    // sub-SCIP starts from the main SCIP's global bounds; nothing without
    // bound sharing.  `lns_live_cutoff`: the sub-solve follows the pool's
    // best as its cutoff while it runs, not only at its start; not SCIP's,
    // so off.
    double lns_min_improve = 0.01;
    bool lns_live_cutoff = false;
    bool lns_pool_bounds = true;
    // An extension beyond the paper: the LNS bandit also chooses SCIP
    // ALNS's RINS (around the root LP solution one HiGHS seat publishes) and
    // local branching.
    bool lns_extended_operators = false;
    // The LocalMIP and FJ workers search the model minimally presolved, as
    // the paper's local search does; off, the original model as it is.
    bool local_search_presolve = true;
    // `crossover_restarts`: a stalled LocalMIP or FJ search restarts from a
    // crossover of pooled solutions or a pooled copy drawn towards the better
    // ones, not from the pool's best alone.  `lns_least_violated_start`:
    // while the pool is empty, the LNS worker searches around the latest
    // LocalMIP point of smallest constraint violation; off, it waits for the
    // pool's first solution.
    bool crossover_restarts = false;
    bool lns_least_violated_start = true;
    // mip-heuristics' defaults: what a stalled LocalMIP
    // search restarts from, and `local_mip_restart_weights`, which starts a
    // restarted LocalMIP search's weights, with probability one half, at
    // draws from {1, 2} instead of 1 (CP-SAT's restart weight draw).
    HeuristicRestart local_mip_restart = HeuristicRestart::kDefault;
    bool local_mip_restart_weights = false;
    // In mip-heuristics' unit, multiples of nnz << 10 of counted work.  Only
    // the race's stop ends a search, so the effort is no budget: a tenth of
    // it is one attempt, between which the stop is polled, and a quarter of
    // it caps the patience.  The patience is the improvement-free work
    // after which a stalled search restarts from the pool (0: never).
    // FJ's apply while the FJ worker searches for a first solution,
    // LocalMIP's to every LocalMIP search, the FJ worker's after FJ
    // included.
    double fj_effort = 0.3317;
    double fj_patience = 0.0;
    double local_mip_effort = 3.2865;
    double local_mip_patience = 3.1943;

    bool operator==(const HeuristicSettings&) const = default;
};

// The race's options: every flag of the `mip-concurrent` command line but
// the model, `--help` and `--version`, each with the command line's
// default, so a default-constructed `Options` runs the race
// `mip-concurrent <model>` runs.
// The command line's parser fills one; its options page has what each flag
// does.
struct Options {
    // `--time-limit`: the race's wall-clock limit in seconds, its setup
    // included; infinity is none.
    double time_limit_s = std::numeric_limits<double>::infinity();
    // `--threads`: the portfolio's first `threads` entries, a thread each;
    // 0 is the machine's physical cores.
    std::size_t threads = 0;
    // `--seat-threads`: each HiGHS seat's threads, within `threads`.
    std::size_t seat_threads = 1;
    // `--memory-limit`: the memory the race's threads may take, in MB;
    // unset, what the machine has available when the race starts.
    std::optional<double> memory_limit_mb;
    // `--seed`: the base random seed, each seat adding its own offset.
    int seed = 0;
    // `--config`: a portfolio file on top of the built-in one; empty is
    // none.
    std::string config_path;
    // `--log-dir`: the directory each HiGHS and LNS worker writes its log
    // to; empty writes none.
    std::string log_dir;
    // `--solution-file`: the file the reported solution is written to once
    // the race is over; empty writes none.
    std::string solution_file;
    // `--solution-dir`: the directory each new incumbent is written to, a
    // file per trace entry; empty writes none.
    std::string solution_dir;
    // `--mip-rel-gap`, `--mip-abs-gap`.
    GapLimits gaps;
    // The LNS, LocalMIP and FJ workers' tunables and the side root LP race.
    HeuristicSettings heuristics;
    // `--no-heuristics`: the LocalMIP and FJ entries are dropped.
    bool no_heuristics = false;
    // `--early-fj`: the first LocalMIP entry runs FJ first.
    bool early_fj = false;
    // Off with `--no-solution-exchange`: the workers read no pooled
    // solution (every worker still publishes), and each LNS entry is a
    // default HiGHS seat.
    bool solution_exchange = true;
    // Which variable bounds the HiGHS workers share: `--no-bound-sharing`
    // is none, `--integer-bounds-only` the integer columns'.
    BoundSharing bound_sharing = BoundSharing::kAll;
    // Which dual reductions bound sharing confines to the first HiGHS seat:
    // every one with `--confine-dual-reductions`.
    DualConfinement dual_confinement = DualConfinement::kStrong;
    // Off with `--dual-worker-import-only`: that seat exports no bounds.
    bool dual_worker_exports = true;
    // `--bound-import-any`: every pooled bound that tightens is applied.
    bool bound_import_any = false;
    // `--import-tries`: the pooled solutions a HiGHS worker is offered per
    // change of the pool; 0 is every one that beats its incumbent.
    std::size_t import_tries = 0;
    // Off with `--no-permute-rows`: every HiGHS worker sees the rows in
    // their order.
    bool permute_rows = true;
    // `--repair-imports`.
    bool repair_imports = false;
    // Off with `--no-seat-local-search`: no FJ or LocalMIP inside the HiGHS
    // workers' own searches.
    bool seat_local_search = true;
    // Off with `--no-local-mip-violation-patience`.
    bool local_mip_violation_patience = true;
    // `--dfs-seats`.
    bool dfs_seats = false;

    bool operator==(const Options&) const = default;
};

// How a worker's run ended.
enum class WorkerStatus {
    kOptimal,
    kInfeasible,
    kUnbounded,
    kUnboundedOrInfeasible,
    // The race's stop signal or its time limit ended the solve.
    kStopped,
    // A limit among the worker's own options ended it (nodes, solutions,
    // iterations, objective bound or target, memory).
    kOtherLimit,
    kError,
};

std::string_view to_string(WorkerStatus status);

// Why the race stopped.  The first reason recorded wins.
enum class StopReason {
    kNone,
    // A MIP worker proved its incumbent optimal within the gap, or ended
    // infeasible after importing a cutoff from the pool.
    kOptimal,
    // The pool's best objective and the best proven dual bound met the gap.
    kGapLimit,
    // A MIP worker proved the model infeasible or unbounded without having
    // imported anything or applied the pool's cutoff.
    kInfeasible,
    kUnbounded,
    kUnboundedOrInfeasible,
    // Every MIP worker returned without a proof: its own limits, errors or a
    // stop.  Requested so heuristic workers, which never return on their
    // own, end too.
    kWorkersDone,
};

std::string_view to_string(StopReason reason);

// What the race's result means.
enum class RaceStatus {
    kOptimal,
    kInfeasible,
    kUnbounded,
    kUnboundedOrInfeasible,
    kTimeLimit,
    // Stopped without a proof or the time limit: from outside, every MIP
    // worker ended on a limit of its own, or a proof that does not stand for
    // the solution reported: one it contradicts, or one whose own solution
    // failed the check.
    kInterrupted,
    // Every MIP worker ended in an error.
    kError,
};

std::string_view to_string(RaceStatus status);

// An `Incumbent::source` nobody named.
inline constexpr char kUnknownSource = '*';

// One improvement of the race's best objective.
struct Incumbent {
    // Wall-clock seconds since the race started.
    double time_s = 0.0;
    // In the model's sense, offset included.
    double objective = 0.0;
    // The worker that found it.
    std::size_t worker = 0;
    // What found it, the live table's letter: an LNS worker's L, a LocalMIP
    // worker's M, an FJ worker's J, or the letter HiGHS's own log gives a
    // HiGHS seat's solution, as T for one at a node (the command line's header
    // and HiGHS's log name each); `kUnknownSource` when the engine named none.
    char source = kUnknownSource;
};

// One worker of a race: the row the command line's table prints.
struct WorkerRow {
    // Its seat in the portfolio.
    std::string seat;
    WorkerStatus status = WorkerStatus::kError;
    // In the model's sense, offset included; the infinity of a missing
    // bound when it has none.
    double primal_bound = 0.0;
    double dual_bound = 0.0;
    // Wall-clock seconds of its run.
    double run_time_s = 0.0;
    // Solutions it published to the race's pool, pooled solutions it
    // imported, and those it refused.
    std::size_t published = 0;
    std::size_t imported = 0;
    std::size_t rejected = 0;
    // Its error, when its status is `kError`.
    std::string detail;
};

// What a race found.
struct Result {
    RaceStatus status = RaceStatus::kError;
    StopReason reason = StopReason::kNone;
    // In the model's sense, offset included; the infinity of a missing bound
    // when there is none (+inf for a minimisation without a solution).
    double objective = 0.0;
    double dual_bound = 0.0;
    // HiGHS's relative gap; +inf without a solution.
    double gap = 0.0;
    // One value per column, re-checked against the model; empty without a
    // solution.
    std::vector<double> solution;
    // The worker whose solution is reported, and its seat; unset without a
    // solution.
    std::optional<std::size_t> winner;
    std::optional<std::string> winner_seat;
    // Wall-clock seconds from the race's start to its result.
    double run_time_s = 0.0;
    // Worker i's row at index i.
    std::vector<WorkerRow> workers;
    // Every improvement of the race's best objective, in order, its last
    // entry the reported objective up to a relative 1e-9 (the margin an
    // improvement must beat); empty without a solution.
    std::vector<Incumbent> trace;
};

// What a caller hears while a race runs; each may be empty.
struct Callbacks {
    // Each entry of the incumbent trace as it is recorded, so in the trace's
    // order and exactly its entries.  Runs on the thread that found it, a
    // worker's or, for the last entry, the caller's, under the race's locks:
    // keep it quick, take care of its own thread safety, and do not throw (an
    // exception ends the process through `std::terminate`).
    std::function<void(const Incumbent&)> on_incumbent;
    // Each warning the race's setup gives (threads the memory guard drops,
    // more threads than physical cores, a flag that changes nothing), one
    // line without its newline, on the caller's thread.  Empty, the race
    // writes nothing.
    std::function<void(std::string_view)> on_log;
};

}  // namespace mip_concurrent
