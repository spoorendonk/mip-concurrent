#pragma once

// The race: K workers solve the same model, each on a thread of its own, until
// each finishes or the one shared stop signal is requested.  Nothing here
// knows the engine; a worker is a callable returning a `WorkerResult`, and the
// worker adapter supplies it.

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace mip_concurrent {

// One engine option as a name and its textual value, the form an options file
// holds.  The worker adapter parses the value for the engine.
struct OptionSetting {
    std::string name;
    std::string value;
};

// The race's optimality tolerances, as HiGHS's `mip_rel_gap` and
// `mip_abs_gap`, whose defaults these are.  Held race-wide: each MIP worker
// runs with them too, and a config may not set its own.
struct GapLimits {
    double relative = 1e-4;
    double absolute = 1e-6;
};

// Which variable bounds the HiGHS workers share through the race's bound
// pool: none (Stage 4's ablation), the integer columns' only (Stage 4's
// default), or every column's, exactly, as SCIP shares them (the default,
// mip-concurrent #43, #63).
enum class BoundSharing : std::uint8_t { kOff, kIntegers, kAll };

// What a race sharing bounds confines to its dual worker besides symmetry
// handling (#46): only the strong dual reductions, which keep only some
// optimal solutions, as SCIP's concurrent solver confines them (the
// default; the weak ones keep every optimum, so every seat may run them and
// its bounds still keep every optimum the dual worker keeps), or every dual presolve
// reduction (Stage 4's original confinement, `--confine-dual-reductions`).
enum class DualConfinement : std::uint8_t { kAll, kStrong };

// The point a stalled LocalMIP search restarts from (mip-concurrent #83,
// mip-heuristics' `RestartPoint`).  Its base is the worker's restart point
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
// sets them.  The defaults were not tuned on held-out instances: the LNS
// limit was chosen on the smoke list, and the four budgets are
// mip-heuristics' presolve defaults at the pinned commit (its
// `mip_heuristic_<name>_effort` and `_patience` options), which the adapter's
// tests pin.  bench/README.md says how they are to be tuned.
struct HeuristicSettings {
    // mip-concurrent #97: the side race of the root LP (IPX and PDLP on the
    // original LP relaxation, the first optimal basis handed to every HiGHS
    // seat's first root LP).  `kAuto` starts it when the original model has
    // at least `root_lp_race_min_nonzeros` nonzeros.  Off until measured;
    // the threshold is provisional until the tuning list sets it (#98).
    RootLpRace root_lp_race = RootLpRace::kOff;
    double root_lp_race_min_nonzeros = 1e5;
    // One LNS neighbourhood's sub-solve time limit, in seconds; infinity is
    // none, leaving its node limit alone.  Not SCIP's: a sub-SCIP gets
    // whatever is left of the main solve's time, so SCIP has no
    // per-neighbourhood limit.  A separate HiGHS can spend long in presolve
    // or the root LP before its node limit means anything, so one
    // neighbourhood is held to a twelfth of the 60 s smoke race.
    double lns_time_limit_s = 5.0;
    // mip-concurrent #50.  `lns_min_improve`: the share of the gap between
    // the pool's best and the race's dual bound a neighbourhood must close,
    // in [0, 1); SCIP ALNS's `minimprove` 0.01 by default.  `lns_pool_bounds`:
    // a neighbourhood's bounds are clamped to the bound pool's, as SCIP's
    // sub-SCIP starts from the main SCIP's global bounds; nothing without
    // bound sharing.  `lns_live_cutoff`: the sub-solve follows the pool's
    // best as its cutoff while it runs, not only at its start; not SCIP's,
    // so off.  The workstation run decides whether the defaults stay.
    double lns_min_improve = 0.01;
    bool lns_live_cutoff = false;
    bool lns_pool_bounds = true;
    // mip-concurrent #54, an extension beyond the paper: the LNS bandit also
    // chooses SCIP ALNS's RINS (around the root LP solution one HiGHS seat
    // publishes) and local branching.  Off until measured (#77).
    bool lns_extended_operators = false;
    // mip-concurrent #69: the LocalMIP and FJ workers search the model
    // minimally presolved (`HeuristicModel`), as the paper's local search
    // does; off, the original model as it is.
    bool local_search_presolve = true;
    // mip-concurrent #52, both the paper's (section 2.3) by default.
    // `crossover_restarts`: a stalled LocalMIP or FJ search restarts from a
    // crossover of pooled solutions or a pooled copy drawn towards the better
    // ones, not from the pool's best alone.  `lns_least_violated_start`:
    // while the pool is empty, the LNS worker searches around the latest
    // LocalMIP point of smallest constraint violation; off, it waits for the
    // pool's first solution.
    bool crossover_restarts = false;
    bool lns_least_violated_start = true;
    // mip-concurrent #83, mip-heuristics' defaults: what a stalled LocalMIP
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
};

// What a worker runs.  A MIP solver can prove a bound; a heuristic only
// ever finds solutions, and runs until the race's stop.
enum class WorkerKind {
    // A MIP solver; the worker adapter runs HiGHS.
    kMip,
    kLocalMip,
    // FJ until the pool holds a solution, then LocalMIP (see the worker
    // adapter).
    kFj,
    // Large neighbourhood search: sub-MIPs around pooled solutions (see the
    // worker adapter).
    kLns,
};

// Which of FJ and LocalMIP a HiGHS worker runs inside its search below the
// root node, when its `mip_local_search_freq` reaches the tree; at a root it
// runs both (see `SeatLocalSearch`).  The paper's periodic-FJ and
// periodic-LS seats run one each (mip-concurrent #67).
enum class TreeLocalSearch : std::uint8_t { kBoth, kFj, kLocalMip };

// What sets one worker apart from the others.  A settings portfolio fills one
// per worker (see portfolio.h).
struct WorkerConfig {
    // The portfolio seat the worker takes, for reports; may be empty.
    std::string name;
    WorkerKind kind = WorkerKind::kMip;
    // The engine's random seed, non-negative.
    int seed = 0;
    // Applied on top of the engine's defaults, in order.
    std::vector<OptionSetting> options;
    // A MIP worker's FJ and LocalMIP below the root (see `TreeLocalSearch`).
    TreeLocalSearch tree_local_search = TreeLocalSearch::kBoth;
    // Whether a MIP worker's LocalMIP also counts a 10% cut in its violated
    // rows as progress, as SCIP's localsearch does (#89; see
    // `SeatLocalSearch`), in one run that a retired worker ends.  Off, only
    // a better solution counts and a retired worker is rebuilt from the
    // incumbent: the `--no-local-mip-violation-patience` ablation, the rule
    // before #89.
    bool local_mip_violation_patience = true;
    // The worker's own log file; empty turns its output off.
    std::string log_file;
    // Whether this is the race's one MIP worker allowed dual reductions and
    // symmetry handling once bounds are shared: together, those of two
    // workers could cut off every optimal solution.  `assign_seats` marks
    // the first HiGHS worker; the worker adapter switches them off in every
    // other MIP worker (see `confine_dual_reductions`).
    bool dual_worker = false;
    // Whether a MIP worker hands its bounds to the race's bound pool, when
    // the race shares bounds.  Every one does by default, the dual worker
    // included, as in SCIP's concurrent solver (mip-concurrent #44): one
    // seat's strong dual reductions and symmetry handling keep at least one
    // optimum, and the others' bounds keep every optimum that seat keeps
    // (see `ExchangeSide`).  Off, the worker only imports, as the dual
    // worker did before #44.  Below the race's tolerance, or once the pool
    // has refused one of its incumbents, a worker never exports.
    bool exports_bounds = true;
    // The seed of the order the engine sees the model's rows in; 0 keeps
    // the model's own.  `assign_seats` gives worker i the seed i, as SCIP's
    // concurrent solver gives solver i `permutationseed` i with its
    // constraints permuted (mip-concurrent #70), so the first seat solves
    // the model as read.
    std::uint32_t row_permutation = 0;
    // How many pooled solutions a MIP worker is offered per change of the
    // pool, best first, until its engine imports one; 0 offers every one
    // that beats its incumbent, as the paper and SCIP do (#70).
    std::size_t import_tries = 0;
    // A MIP worker applies a pooled bound only if it moves the column's
    // sign or tightens the worker's bound b by more than this times
    // max(min(upper - lower, |b|), 1e-3), as SCIP's SCIPsetIsLbBetter with
    // its numerics/boundstreps default (#63); 0 applies any tightening.
    double bound_strengthening = 0.05;
    // Whether the worker reads the race's solution pool: a MIP worker its
    // solutions and best objective (`ExchangeSide`), a LocalMIP or FJ
    // worker its restarts (`run_heuristic_worker`).  Off, it only publishes
    // to it, the pool then the race's record alone: the paper's ablation
    // without solution exchange (mip-concurrent #68).
    bool reads_pool = true;
    // Whether a MIP worker repairs a pooled solution its engine cannot map,
    // by an LP over the original model with the integer columns fixed, as
    // HiGHS repairs a user solution, before refusing it (#61).  Off, it
    // refuses it at once.
    bool repair_imports = false;
    // The threads a MIP worker's engine searches on, its own thread and
    // threads - 1 more (`share_seat_threads`, #118); every other worker
    // runs on its one thread and ignores it.
    std::size_t threads = 1;
};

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

// One worker's traffic through the race's solution exchange; all zero when
// the race has none.  Publishes count what the pool admitted, imports what
// the worker supplied to its engine, split by whether the engine adopted it.
// The rest is a MIP worker's polling of the pool from inside its engine.
struct ExchangeCounts {
    std::size_t published = 0;
    // Of `published`, those that improved the pool's best objective.
    std::size_t new_best = 0;
    // Solutions the pool refused as failing its check.
    std::size_t publish_refused = 0;
    std::size_t imported = 0;
    std::size_t import_rejected = 0;
    // Of the solutions supplied, those that went to the engine's repair LP
    // and those the LP reported feasible, adopted or not
    // (`WorkerConfig::repair_imports`), and the seconds of the imports that
    // ran it, a part of `import_s`.  An adopted repair is published.
    std::size_t import_repairs = 0;
    std::size_t import_repaired = 0;
    double import_repair_s = 0.0;
    // Times the pool's best objective, applied as a cutoff, lowered the
    // engine's objective limit beyond what its own incumbent set.  A worker
    // with a cutoff has, like one with an import, searched only for
    // solutions better than one the pool holds.
    std::size_t cutoffs = 0;
    // Polls of the pool, every node or so.  One that finds the pool's
    // version unchanged is a single atomic load, not timed: reading a clock
    // would cost more.  `cutoff_s` is the time spent applying cutoffs after
    // a changed version, `import_s` the time spent pulling and importing;
    // the untimed polls are in neither.
    std::size_t polls = 0;
    double cutoff_s = 0.0;
    double import_s = 0.0;
    // Seconds the engine spent adopting the upper limit an import or a
    // cutoff improved (HiGHS: propagation, root reduced-cost fixing, the
    // objective's cliques, pruning the node queue), the work it does after
    // its own incumbents too, and which can cost far more than the exchange
    // (#87).  In neither `cutoff_s` nor `import_s`, nor in `total_s`.
    double adopt_s = 0.0;
    // Bound sharing (Stage 4), zero without it: columns' bounds this
    // worker handed to the bound pool, single lower or upper bounds from the pool
    // that tightened its global domain (an LNS worker: columns whose pooled
    // bounds it pulled), and pulls after which that domain was infeasible.  A worker with an
    // imported bound has, like one with an imported solution, searched under what the pool knew.
    // `bound_import_infeasible` counts only bounds that crossed on import,
    // not an infeasibility the propagation after it finds.  The seconds
    // are spent exporting and importing, the pool's locks included.
    std::size_t bounds_exported = 0;
    std::size_t bounds_imported = 0;
    std::size_t bound_import_infeasible = 0;
    double bound_export_s = 0.0;
    double bound_import_s = 0.0;
    // Of the bounds the solver handed to the pool and took from it, those
    // at the root node's query points, during the root LP and its
    // separation rounds.  The export count is what the solver handed over,
    // so after a refused publish it can exceed `bounds_exported`.
    std::size_t root_bounds_exported = 0;
    std::size_t root_bounds_imported = 0;
    // Seconds publishing: the pool's check of each solution (an O(nnz)
    // pass) and its insert, the wait for the pool's lock included.  Every
    // worker kind publishes.
    double publish_s = 0.0;
    // Seconds a LocalMIP, FJ or LNS worker spent reading pool entries
    // (restart material, the LNS worker's best entry and crossover parents,
    // the last two by pointer), the wait for the pool's lock included.  A
    // HiGHS worker reads the pool only through its import, timed in
    // `import_s`.  Reads of the fast lane or the version alone, one atomic
    // load each, are not timed.
    double pool_read_s = 0.0;

    // The worker's whole exchange time: every timed part above but
    // `adopt_s`, the engine's work rather than the exchange's, and
    // `import_repair_s`, already part of `import_s`.  None of the summed
    // parts nests in another (a HiGHS import adopts the solution as a user
    // solution, which HiGHS does not hand back to the publishing callback).
    [[nodiscard]] double total_s() const {
        return cutoff_s + import_s + bound_export_s + bound_import_s + publish_s + pool_read_s;
    }
};

// Adds the wall-clock seconds from its construction to its destruction to
// `seconds`, which the calling thread owns: a worker timing one exchange
// operation.  Two steady-clock reads, so it goes around operations that
// already cost far more (a publish's check, a copy of pool entries), never
// around a per-element step.
class ExchangeTimer {
public:
    explicit ExchangeTimer(double& seconds)
        : seconds_(seconds), start_(std::chrono::steady_clock::now()) {}
    ~ExchangeTimer() {
        seconds_ +=
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count();
    }
    ExchangeTimer(const ExchangeTimer&) = delete;
    ExchangeTimer& operator=(const ExchangeTimer&) = delete;
    ExchangeTimer(ExchangeTimer&&) = delete;
    ExchangeTimer& operator=(ExchangeTimer&&) = delete;

private:
    double& seconds_;
    const std::chrono::steady_clock::time_point start_;
};

// The LNS worker's operators (`LnsOperator`, lns.h).
inline constexpr std::size_t kLnsOperators = 4;

// One LNS operator's neighbourhoods, by how their sub-solve ended (see
// lns.h); `tried` counts every one, stopped and failed ones included.
struct LnsCounts {
    std::size_t tried = 0;
    std::size_t improved = 0;
    std::size_t no_better = 0;
    std::size_t limit = 0;
};

// What one worker leaves behind.  Written by that worker's thread only, read
// by the caller of `race` after every thread has joined.
struct WorkerResult {
    // What produced it.  A heuristic's result is never a proof, and its dual
    // bound, always the worst, is not a bound the race takes.
    WorkerKind kind = WorkerKind::kMip;
    WorkerStatus status = WorkerStatus::kError;
    // The engine's own status text, or what went wrong.
    std::string detail;
    // Objective values in the model's own sense, offset included.  Without a
    // solution the primal bound is +inf when minimizing and -inf when
    // maximizing; without a proven bound the dual bound is the opposite
    // infinity.  The defaults are minimisation's; `error_result` signs them
    // by the sense.
    double primal_bound = std::numeric_limits<double>::infinity();
    double dual_bound = -std::numeric_limits<double>::infinity();
    // The best solution in the original model's space; empty without one.
    std::vector<double> solution;
    double run_time_s = 0.0;
    // Set by `race` around the body, the worker's setup included: the CPU
    // seconds its thread used in it and the wall-clock seconds it took.  The
    // two come from different clocks: a thread with a CPU to itself shows
    // them about equal, one that waited, or shared a CPU with another
    // runnable thread, shows CPU well below wall; two SMT siblings each show
    // a full CPU.  Its own thread only: a multi-threaded seat's engine
    // threads count in `RaceResult::cpu_time_s` alone.
    double cpu_time_s = 0.0;
    double thread_time_s = 0.0;
    ExchangeCounts exchange;
    // An LNS worker's neighbourhoods, indexed by `LnsOperator`; zero for any
    // other worker.
    std::array<LnsCounts, kLnsOperators> lns{};
    // Whether a MIP worker ran at the race's feasibility tolerance, the
    // loosest any MIP worker runs with.  One below it proves bounds that
    // hold only at its own tolerance, which a looser solution can beat, so
    // the race takes neither its dual bound nor its optimality from it.
    // The default, true, means nothing for a heuristic worker, which `kind`
    // already rules out, or for a worker run outside a race.
    bool at_race_tolerance = true;
    // When a MIP worker's engine began its search: HiGHS's first query for
    // an external solution in the root node's evaluation, once presolve,
    // setup, the trivial heuristics and the mip-heuristics pre-root chain
    // are done and the root node is starting (its LP loaded, not solved).
    // Set once, on the worker's thread, so a restart does not move it.
    // nullopt for a worker that never got there (presolve or the pre-root
    // chain decided the model, a stop or a limit came first, an error) and
    // for a heuristic or LNS worker.
    std::optional<std::chrono::steady_clock::time_point> search_started;
    // A HiGHS seat under the side race of the root LP (#97), read off its
    // root basis hook once its run has returned: whether its first root LP
    // took the side race's basis, and that LP's simplex iterations (both
    // solves, if it was stopped for the basis); nullopt without the side
    // race or when no root LP polled the hook.  `root_passed` is when the
    // seat was past its root (its root LP solution, after separation, or its
    // run's end), the moment it stopped waiting on the side race.
    std::optional<bool> root_basis_taken;
    std::optional<std::int64_t> root_lp_iterations;
    std::optional<std::chrono::steady_clock::time_point> root_passed;
};

// A `kError` result of `kind` with `detail`, no solution and no bound: the
// primal bound +inf and the dual bound -inf when `sense` is 1 (minimising),
// the opposites when it is -1 (maximising).
WorkerResult error_result(WorkerKind kind, double sense, std::string detail);

// Whether every MIP worker among `configs` ended in `kError`, `results`
// holding their outcomes by index.  Heuristic workers never count: they
// prove nothing, so a race whose MIP workers all failed has failed whatever
// they found.
bool all_mip_workers_failed(std::span<const WorkerConfig> configs,
                            std::span<const WorkerResult> results);

// CPU seconds the calling thread has used since it started; 0 where the
// thread CPU clock is unavailable.
double thread_cpu_seconds();

// CPU seconds every thread of the process has used, those that exited
// included; 0 where the process CPU clock is unavailable.
double process_cpu_seconds();

// Runs on worker `worker`'s own thread.  It must return soon after `stop` is
// requested.
using WorkerBody = std::function<WorkerResult(std::size_t worker, std::stop_token stop)>;

// About 31 years, and still well inside the steady clock's range, so a
// deadline built from a smaller limit cannot overflow.
inline constexpr double kNoTimeLimit = 1e9;

// What `race` returns.
struct RaceRun {
    // By worker index.
    std::vector<WorkerResult> workers;
    // Whether the time limit ended the race: its stop was first requested at
    // or after the deadline, by the race's own wait timing out or by anyone
    // else no earlier (a worker's engine reaching the same deadline, say, and
    // ending the race through its board).  False for a stop requested before
    // the deadline, or before the race began, however late the workers then
    // join; always false without a limit.
    bool timed_out = false;
};

// Runs `body(i, stop)` for every i in [0, num_workers), each on a thread of
// its own, and returns the results by index once every call has returned,
// each with its thread's CPU and wall time (`WorkerResult::cpu_time_s`).
// `stop` is the race's one stop signal: it is requested once `deadline` has
// passed, and whoever else holds it may request it earlier.  A deadline of
// `time_point::max()` is none.  An exception escaping a body requests the
// stop, and the first such exception by worker index is rethrown here after
// every thread has joined; a body whose failure must not discard the
// others' results catches its own (see `RaceBoard::run_worker`).
RaceRun race(std::size_t num_workers, std::chrono::steady_clock::time_point deadline,
             std::stop_source stop, const WorkerBody& body);

// `race` with a deadline `time_limit_s` from the call; a limit of
// `kNoTimeLimit` or more is none.
RaceRun race(std::size_t num_workers, double time_limit_s, std::stop_source stop,
             const WorkerBody& body);

}  // namespace mip_concurrent
