#pragma once

// The worker adapter: HiGHS as a racing worker.  The only code here that
// knows HiGHS's types; the race itself does not.

#include "portfolio.h"
#include "race.h"
#include "race_board.h"
#include "solution_files.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

class HighsLp;
class HighsModel;

namespace mip_concurrent {

class BoundPool;
class ExchangePool;
class IncumbentTrace;
class LiveTable;
class RaceBoard;
class RootLpSides;

// Refuses a model with a quadratic objective or no integer variables, which
// are not raced; the error says which, as "has ...".
std::expected<void, std::string> check_raceable(const HighsModel& model);

// Reads a MIP with HiGHS's reader, refusing what `check_raceable` refuses.
std::expected<HighsLp, std::string> read_model(const std::string& path);

// Whether `settings` start the side race of the root LP on `model` (#97):
// always with kOn, with kAuto when its size test passes.
bool runs_root_lp_race(const HighsLp& model, const HeuristicSettings& settings);

// Options a config may not set.
// - The first nine the worker sets itself: its own seven, and the race's two
//   gaps, which every worker shares.
// - Those that would make a worker's status or bounds mean something else to
//   the race: `objective_bound` prunes below the optimum and ends
//   "infeasible"; `solve_relaxation` ends "optimal" after the LP relaxation;
//   `user_objective_scale` and `user_bound_scale` report scaled objectives and
//   dual bounds.
// - Those that change the model HiGHS solves: `infinite_cost` and
//   `infinite_bound` redefine infinity, `small_matrix_value` and
//   `large_matrix_value` drop or refuse coefficients; and
//   `presolve_fm_obj_reformulation` (HiGHS v1.16) adds a column to the
//   reduced model that no original column maps to, which the exchange,
//   kept in the original space, cannot carry.
// - The rest make HiGHS write a file, the same one from every worker: the
//   file names, and the switches that write the model, solution, basis or
//   matrix image.
inline constexpr std::array<std::string_view, 29> kRefusedOptions = {
    "threads",
    "parallel",
    "random_seed",
    "time_limit",
    "output_flag",
    "log_to_console",
    "log_file",
    "mip_rel_gap",
    "mip_abs_gap",
    "objective_bound",
    "solve_relaxation",
    "user_objective_scale",
    "user_bound_scale",
    "infinite_cost",
    "infinite_bound",
    "small_matrix_value",
    "large_matrix_value",
    "presolve_fm_obj_reformulation",
    "solution_file",
    "write_solution_to_file",
    "write_model_file",
    "write_model_to_file",
    "write_presolved_model_file",
    "write_presolved_model_to_file",
    "write_basis_file",
    "write_iis_model_file",
    "mip_improving_solution_file",
    "write_matrix_image",
    "write_hessian_image",
};

// Checks `options` against HiGHS on the calling thread: every name must exist
// and take its value, and none may be one the worker sets itself (threads,
// parallelism, seed, time limit, logging and the race's gaps) or one that
// makes HiGHS write a file, which K workers would all write to.
std::expected<void, std::string> check_options(std::span<const OptionSetting> options);

// `check_options` for every seat of `portfolio`, each with the common options
// it runs with, not only the seats a given K takes: a config's error must not
// hide until a larger K reaches its seat.  The error names the seat.
std::expected<void, std::string> check_portfolio(const Portfolio& portfolio);

// HiGHS's dual presolve rules as a `presolve_rule_off` mask, bit r for
// PresolveRuleType r (lp_data/HConst.h): dominated columns (5, bit 32),
// forcing columns (7, bit 128), dependent free columns (11, bit 2048),
// parallel rows and columns (13, bit 8192; parallel rows go with it), dual
// fixing (17, bit 131072, which also switches off the implied row-dual
// arguments), column stuffing (19, bit 524288), probing's dual fixing (20,
// bit 1048576) and weak domination (23, bit 8388608).  HiGHS honours each
// bit; this repository's HiGHS patch (#26) gates the pairwise dominated
// columns and the implied row-dual arguments on theirs.
inline constexpr int kDualPresolveRules =
    32 + 128 + 2048 + 8192 + 131072 + 524288 + 1048576 + 8388608;

// Confines dual reductions and symmetry handling to the dual worker
// (`WorkerConfig::dual_worker`), for a race that shares bounds: every other
// MIP worker of `configs` gets `mip_detect_symmetry = false` and, under
// `DualConfinement::kAll`, `presolve_rule_off` with `kDualPresolveRules`
// OR-ed into the mask it already sets, or under `kStrong`
// `presolve_strong_dual_reductions = false` (this repository's HiGHS patch,
// #46: HiGHS's strong dual arguments off, its weak ones, which keep every
// optimal solution, on), all appended to its options, so they win.
// Cutoff-based reductions (reduced-cost fixing, objective propagation,
// bound-exceeding conflicts) stay on everywhere: they hold for every
// solution better than the incumbent.  Heuristic and LNS workers, whose
// options are not read, are left alone.
void confine_dual_reductions(std::span<WorkerConfig> configs,
                             DualConfinement confinement = DualConfinement::kStrong);

// `model` with its rows in a random order drawn from `seed`, the columns
// and everything indexed by them unchanged, so a solution of either is a
// solution of the other; `seed` 0 returns the model's order.  The
// constraint matrix of the copy is column-wise, each column's rows sorted.
HighsLp permute_rows(const HighsLp& model, std::uint32_t seed);

// Takes FJ and LocalMIP out of every MIP worker's own search (#66, the
// `--no-seat-local-search` ablation): appends `mip_local_search_freq = -1`,
// so it wins over the seat's setting.  Heuristic and LNS workers, whose
// options are not read, are left alone.
void drop_seat_local_search(std::span<WorkerConfig> configs);

// Makes the MIP workers of `kDfsSeats` (highs_portfolio.h) search
// depth-first-like (#53, `--dfs-seats`): appends each one's child rule and
// `mip_best_bound_interval = 0`, so they win over its seat's settings.
// Every other worker is left alone.
void use_dfs_seats(std::span<WorkerConfig> configs);

// Gives mip-heuristics' long-lived GPU arm to one seat.  A CUDA build's HiGHS
// turns it on by default where CUDA finds a device: a GPU FJ race beside the
// whole solve, and two CPU threads of long-lived heuristics.  Every worker
// starts from the CPU defaults (`cpu_long_lived`); where the build's defaults
// are the GPU ones (`heuristics::long_lived_gpu_default`), the first MIP
// worker of `configs` gets the race back (`mip_heuristic_long_lived` and
// `mip_heuristic_fj_gpu` true) without the CPU threads (`_threads` stays 0).
// Prepended to its options, so a seat's or a config's own setting wins.
// Every race runs it; a build or host without a device changes nothing by it.
void confine_gpu_arm(std::span<WorkerConfig> configs);

// Solves a copy of `model` with one HiGHS instance on the calling thread and
// `config.threads` - 1 more of its own (HiGHS's parallel tree search above
// one thread, joined before it returns), until it finishes, `stop` is
// requested or `deadline` passes.
// The copy's rows are in `config.row_permutation`'s order (`permute_rows`).
// `stop` reaches HiGHS as its MIP terminator, polled at every MIP limit
// check, sub-MIPs and strong branching included, and in the LP relaxations'
// simplex; the deadline becomes HiGHS's own time limit, set just before the
// run, so it also covers the phases the terminator does not reach: presolve,
// LPs solved by an interior point method (IPX, HiPO) other than the analytic
// centre, and the separate HiGHS instances mip-heuristics' heuristics run
// (its FPR LP, PDLP).  A stop
// reaches the MIP at its next limit check after those return.  `deadline` of
// `time_point::max()` is no limit.
//
// The calling thread must not hold a HiGHS scheduler of another size than
// `config.threads`: HiGHS's scheduler is thread-local and keeps the size of
// the first run on its thread, and the run then fails.  A fresh thread is
// always safe, and so is any thread after a run at more than one thread,
// whose scheduler this joins and drops.
//
// With a `pool`, the worker exchanges solutions through it as `worker`: it
// publishes each new incumbent HiGHS reports, and HiGHS polls the pool after
// every node, importing the best pooled solution it did not publish and
// applying the pool's best objective as a cutoff (see `ExchangeSide`).
// It runs FJ and LocalMIP at its roots and in its tree as its option
// `mip_local_search_freq` asks (`SeatLocalSearch`).  With a `board`, it
// runs at the board's gaps and reports its dual bound and checks the race's
// gap at every MIP callback; without one, at HiGHS's default gaps.
// `at_race_tolerance` says whether its feasibility tolerance is the race's
// loosest; below it, its dual bounds are not bounds at the race's tolerance
// and are not reported (see `RaceBoard::report_dual`).
// With a `trace` and no `pool`, it records each new incumbent there as
// `worker`; with a pool, the pool records improvements itself.
// With a `pool` and `bounds`, it also shares variable bounds through
// `bounds` (see `ExchangeSide`), exporting its own if
// `config.exports_bounds` and it runs at the race's tolerance, its
// continuous columns' only with `continuous_bounds`.
// With a `pool` and `publishes_root_lp`, it publishes its first root LP
// solution after root separation to the pool's root LP slot
// (`ExchangePool::publish_root_lp`, #75), mapped to the original columns.
// With `sides` (#97), its first root LP takes the side race's basis once
// one is published (HiGHS's root basis hook), and it tells `sides` once
// when it is past its root (that root LP solution, or its run's end).
// All must outlive the call; without any it races alone.
WorkerResult run_highs_worker(const HighsLp& model, const WorkerConfig& config,
                              std::stop_token stop, std::chrono::steady_clock::time_point deadline,
                              ExchangePool* pool = nullptr, int worker = 0,
                              RaceBoard* board = nullptr, bool at_race_tolerance = true,
                              IncumbentTrace* trace = nullptr, BoundPool* bounds = nullptr,
                              bool continuous_bounds = false, bool publishes_root_lp = false,
                              RootLpSides* sides = nullptr);

// The feasibility tolerance the race's exchange pool checks solutions with:
// the loosest `mip_feasibility_tolerance` any HiGHS worker of `configs` runs
// with, HiGHS's default where a config does not set it.  At the loosest one, every
// incumbent a worker's HiGHS accepts is admitted, so no worker's solutions
// are kept from the others; a worker configured tighter refuses the imports
// its own HiGHS judges infeasible, which its `import_rejected` count shows.
double exchange_tolerance(std::span<const WorkerConfig> configs);

// Each config's `mip_feasibility_tolerance`, as `exchange_tolerance` reads
// it; a heuristic or LNS worker's entry counts for nothing, since its options
// are not read.  A MIP worker below the race's loosest one
// is not trusted to prove infeasibility (see `RaceBoard::worker_done`).
std::vector<double> feasibility_tolerances(std::span<const WorkerConfig> configs);

// The tolerance the race's heuristic workers search to: the tightest
// `mip_feasibility_tolerance` any MIP worker of `configs` runs with, so every
// MIP worker can import what they publish.  HiGHS's default when there are
// none.
double heuristic_tolerance(std::span<const WorkerConfig> configs);

// Races one worker per entry of `configs` on `model` (see `race`) and
// returns what the race found (see `summarize`).  `model` must outlive the
// call; every worker copies it on its own thread.  The race's clock starts
// with the call: the time limit covers the setup before the workers start
// (`RaceResult::setup_time_s`), and the result's trace and run time count
// from the same point.  With `exchange`, the workers share solutions through
// one pool the race owns, worker i publishing as i; without it, which is the
// ablation, each races alone.
// With `exchange` and `bound_sharing` not `kOff`, the HiGHS workers also
// share variable bounds (of the columns `bound_sharing` names) through a
// bound pool over the original columns the race owns, and every one but the
// dual worker runs with its dual reductions (or, under
// `DualConfinement::kStrong`, its strong ones) and symmetry handling off
// (`confine_dual_reductions`), so that the shared bounds, the dual
// worker's included, keep an optimal solution; without it, which is Stage
// 4's ablation, every worker keeps them.
// The race stops when a worker proves optimality, infeasibility or
// unboundedness, when the pool's best objective and the best dual bound meet
// `gaps`, at the time limit, or when every worker has returned.  The race
// builds the original model its result is re-checked against even with
// `exchange` off, so it throws `std::invalid_argument` for a model whose
// columns it cannot check solutions over (see `to_original_model`), the
// ablation included.
//
// A heuristic worker (`WorkerKind::kLocalMip`, `kFj`, see
// `run_heuristic_worker`) or an LNS worker (`kLns`, see `run_lns_worker`)
// works only through the pool, as worker i, so it needs `exchange`: without
// it the call throws `std::invalid_argument`, and the no-exchange ablation
// races the MIP workers alone.  It proves nothing: its status and dual bound
// never decide the race, and it returns only on the race's stop, so "every
// worker has returned" above means every MIP worker, and a race without MIP
// workers needs a finite `time_limit_s` (the call throws
// `std::invalid_argument` without one); a publish of its that lowers the
// pool's best checks the gap as a MIP worker's does.
// With `exchange` and `bound_sharing` on, at most one MIP config may be a
// `dual_worker` that `exports_bounds`; the call throws
// `std::invalid_argument` for a second (see `ExchangeSide`).
// If mip-heuristics refuses the model (see `HeuristicModel`, built only when
// a LocalMIP or FJ worker runs), the LocalMIP and FJ workers return at once
// as `kError`, the refusal their detail, and the others race without them.
// A `std::exception` escaping any worker ends that worker alone, as
// `kError` with the exception's message (see `RaceBoard::run_worker`).
// LNS workers sub-solve at `heuristic_tolerance`, as the LocalMIP and FJ
// workers search.  `settings` holds the LNS, LocalMIP and FJ workers'
// tunables.  `on_incumbent`, when set, hears each entry of the result's
// trace as the trace records it (`IncumbentTrace`).  `live`, when set, is
// given a row for each of those entries and the heartbeats between them, all
// on the calling thread: while it waits for the workers, and the last ones
// before it returns.  Its header is the caller's to write first.
// `output.dir`, when set, is an existing directory that gets a file per trace
// entry (`SolutionFiles`), the last the reported solution; `output.file`,
// when set, the reported solution once the race is over.  A file that cannot
// be written is one line of the result's `solution_file_errors`.
RaceResult race_highs(const HighsLp& model, std::span<const WorkerConfig> configs,
                      double time_limit_s, std::stop_source stop, bool exchange = true,
                      GapLimits gaps = {}, BoundSharing bound_sharing = BoundSharing::kAll,
                      const HeuristicSettings& settings = {},
                      DualConfinement confinement = DualConfinement::kStrong,
                      IncumbentTrace::OnRecord on_incumbent = {}, LiveTable* live = nullptr,
                      const SolutionOutput& output = {});

}  // namespace mip_concurrent
