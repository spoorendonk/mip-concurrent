#pragma once

#include "race.h"

#include <cstddef>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace mip_concurrent {

inline constexpr std::string_view kUsage =
    "usage: mip-concurrent <model> [--time-limit s] [--threads t] [--seed s]\n"
    "                      [--seat-threads k] [--memory-limit mb] [--config file] [--log-dir dir]\n"
    "                      [--mip-rel-gap g] [--mip-abs-gap g] [--no-heuristics]\n"
    "                      [--early-fj]\n"
    "                      [--no-exchange] [--no-solution-exchange] [--no-bound-sharing]\n"
    "                      [--integer-bounds-only]\n"
    "                      [--bound-import-any]\n"
    "                      [--confine-dual-reductions] [--dual-worker-import-only]\n"
    "                      [--import-tries n] [--repair-imports]\n"
    "                      [--no-permute-rows] [--no-seat-local-search] [--dfs-seats]\n"
    "                      [--no-local-mip-violation-patience]\n"
    "                      [--no-heuristic-presolve] [--crossover-restarts]\n"
    "                      [--no-lns-least-violated-start]\n"
    "                      [--lns-time-limit s] [--lns-min-improve r] [--lns-live-cutoff]\n"
    "                      [--lns-extended-operators]\n"
    "                      [--no-lns-pool-bounds] [--fj-effort e] [--fj-patience p]\n"
    "                      [--local-mip-effort e] [--local-mip-patience p]\n"
    "                      [--local-mip-restart r] [--local-mip-restart-weights]\n"
    "                      [--root-lp-race m] [--root-lp-race-min-nonzeros n]\n"
    "\n"
    "  --time-limit s  wall-clock limit for the whole race, in seconds (default: none)\n"
    "  --threads t     the portfolio's first t entries, a thread each: HiGHS seats,\n"
    "                  LocalMIP and LNS workers in one priority list, cycling with new\n"
    "                  seeds past its end (the built-in list's 24 entries are in the\n"
    "                  README); warns above the physical cores (default: the physical\n"
    "                  cores)\n"
    "  --seat-threads k\n"
    "                  HiGHS seats search on k threads each (HiGHS's parallel tree\n"
    "                  search), in the same t threads: the other entries among the t\n"
    "                  keep theirs, and the HiGHS entries' threads go to the first of\n"
    "                  them k at a time, the last taking what is left (default: 1)\n"
    "  --seed s        base random seed; each seat adds its own offset (default: 0)\n"
    "  --memory-limit mb\n"
    "                  drop trailing entries until each thread's estimated memory\n"
    "                  fits in mb megabytes, at least one thread kept (default: the\n"
    "                  memory available at the start)\n"
    "  --config file   a portfolio: '[seat]' sections of 'name = value' engine options\n"
    "                  and 'worker = highs | lns | local-mip | fj', replacing the\n"
    "                  built-in list, with options before the first section shared by\n"
    "                  its HiGHS seats; a file without sections overrides every\n"
    "                  built-in HiGHS seat with its options\n"
    "  --log-dir dir   write worker i's log to dir/worker_<i>.log (default: no logs)\n"
    "  --mip-rel-gap g race-wide relative optimality gap, as HiGHS's option\n"
    "                  (default: 1e-4); a config may not set it per seat\n"
    "  --mip-abs-gap g race-wide absolute optimality gap (default: 1e-6)\n"
    "  --no-heuristics drop the LocalMIP and FJ workers among the t entries, so fewer\n"
    "                  threads run; LNS workers stay\n"
    "  --early-fj      the first LocalMIP entry runs as an FJ worker: FJ from the\n"
    "                  start, on the model the heuristic workers search, while the\n"
    "                  HiGHS seats presolve, until the pool holds a solution (without\n"
    "                  solution exchange, until FJ found one), then LocalMIP\n"
    "                  (default: LocalMIP from the start; nothing without a LocalMIP\n"
    "                  entry among the t)\n"
    "  --no-solution-exchange\n"
    "                  the paper's ablation without solution exchange: every worker\n"
    "                  still publishes to the pool, the race's record, but none reads\n"
    "                  it (HiGHS imports no solution and no cutoff, LocalMIP and FJ\n"
    "                  restart from their own best); each LNS entry a default HiGHS\n"
    "                  seat instead, so the thread count stays\n"
    "  --no-bound-sharing, --no-bound-exchange\n"
    "                  the paper's ablation without bound exchange: the HiGHS workers\n"
    "                  share no variable bounds, and every one keeps its dual presolve\n"
    "                  reductions and symmetry handling\n"
    "  --no-exchange   both ablations at once (with --no-heuristics, the HiGHS\n"
    "                  workers race alone)\n"
    "  --integer-bounds-only\n"
    "                  share the integer columns' bounds only (default: every\n"
    "                  column's, exactly, as SCIP shares them); a usage error\n"
    "                  without bound sharing\n"
    "  --bound-import-any\n"
    "                  apply every pooled bound that tightens a worker's (default:\n"
    "                  only one that moves the column's sign or tightens by more\n"
    "                  than 0.05 x max(min(range, |bound|), 1e-3), SCIP's filter);\n"
    "                  a usage error without bound sharing\n"
    "  --confine-dual-reductions\n"
    "                  every dual presolve reduction stays with the first HiGHS\n"
    "                  seat (Stage 4's confinement; default: only the strong ones,\n"
    "                  which keep only some optimal solutions, as SCIP confines\n"
    "                  them, every seat keeping the weak ones); a usage error\n"
    "                  without bound sharing\n"
    "  --dual-worker-import-only\n"
    "                  the first HiGHS seat, which keeps the confined reductions,\n"
    "                  imports bounds but exports none (default: it exports, as\n"
    "                  SCIP's concurrent solver's first solver does); a usage error\n"
    "                  without bound sharing\n"
    "  --import-tries n\n"
    "                  offer a HiGHS worker at most n pooled solutions per change of\n"
    "                  the pool, best first; 0 offers every one that beats its\n"
    "                  incumbent, as the paper and SCIP do (default: 0)\n"
    "  --repair-imports\n"
    "                  a HiGHS worker that cannot map a pooled solution repairs it\n"
    "                  by an LP with the integer columns fixed, as HiGHS repairs a\n"
    "                  user solution, before refusing it, and publishes what it\n"
    "                  adopts; one LP over the whole model per such solution, so\n"
    "                  a large model's poll can take seconds (default: refuse at\n"
    "                  once)\n"
    "  --no-permute-rows\n"
    "                  every HiGHS worker sees the model's rows in their order\n"
    "                  (default: worker i's are permuted with seed i, as SCIP's\n"
    "                  concurrent solver does; worker 0 keeps the order)\n"
    "  --no-seat-local-search\n"
    "                  no FJ and LocalMIP inside the HiGHS workers' own searches:\n"
    "                  by default every built-in seat runs them before each root\n"
    "                  node, and the feasibility and periodic seats also every 20\n"
    "                  levels of the tree, as SCIP's B&B seats do (HiGHS's\n"
    "                  mip_local_search_freq)\n"
    "  --no-local-mip-violation-patience\n"
    "                  the HiGHS workers' LocalMIP counts only a better solution\n"
    "                  as progress, and restarts from the incumbent when its\n"
    "                  random walks run out (default: also a 10% cut in its\n"
    "                  violated rows, in one run, as SCIP's localsearch, so a\n"
    "                  run with no incumbent goes on while its violations fall)\n"
    "  --dfs-seats     the fast-branching and heuristic-heavy seats search\n"
    "                  depth-first-like, each with its own child rule (HiGHS's\n"
    "                  mip_best_bound_interval and mip_child_selection); by\n"
    "                  default every seat selects nodes and children as HiGHS does\n"
    "  --no-heuristic-presolve\n"
    "                  the LocalMIP and FJ workers search the original model as it\n"
    "                  is (default: minimally presolved, fixed columns removed and\n"
    "                  empty and singleton rows dropped, as the paper's local search)\n"
    "  --crossover-restarts\n"
    "                  a stalled LocalMIP or FJ search restarts from a crossover of\n"
    "                  pooled solutions or a pooled copy drawn towards the better\n"
    "                  ones (default: from the pool's best, as the paper's local\n"
    "                  search)\n"
    "  --no-lns-least-violated-start\n"
    "                  the LNS worker waits for the pool's first solution (default:\n"
    "                  until then it searches around LocalMIP's latest point of\n"
    "                  smallest constraint violation, as the paper's LNS)\n"
    "\n"
    "The LNS, LocalMIP and FJ workers' tunables.  The LNS limit's default was chosen\n"
    "on the smoke list, the efforts' and patiences' are mip-heuristics' presolve\n"
    "defaults; none is tuned on held-out instances yet (bench/README.md).  Efforts\n"
    "are above 0, patiences at least 0, both at most 1e6; a LocalMIP or FJ worker\n"
    "whose effort comes to no work on the model (below 1 / (nnz << 10)) ends at once\n"
    "with an error:\n"
    "  --lns-time-limit s\n"
    "                  one LNS neighbourhood's sub-solve time limit in seconds, 'inf'\n"
    "                  for its node limit alone (default: 5)\n"
    "  --lns-min-improve r\n"
    "                  the share, in [0, 1), of the gap between the pool's best and\n"
    "                  the race's dual bound a neighbourhood must close, as SCIP's\n"
    "                  ALNS minimprove; 0 searches below the pool's best itself\n"
    "                  (default: 0.01)\n"
    "  --lns-live-cutoff\n"
    "                  a neighbourhood's sub-solve follows the pool's best as its\n"
    "                  cutoff while it runs (default: only the best at its start)\n"
    "  --lns-extended-operators\n"
    "                  the LNS bandit also chooses SCIP ALNS's RINS, around the root\n"
    "                  LP solution, and local branching; beyond the paper (default:\n"
    "                  mutation and crossover only)\n"
    "  --no-lns-pool-bounds\n"
    "                  do not clamp each LNS neighbourhood to the shared bounds\n"
    "                  (default: clamp, dropping the fixings they exclude, as\n"
    "                  SCIP's ALNS does; nothing to clamp to without bound sharing)\n"
    "  --fj-effort e   FJ's effort, in multiples of nnz << 10 of counted work: a tenth\n"
    "                  of it is one attempt, a quarter caps the patience\n"
    "                  (default: 0.3317)\n"
    "  --fj-patience p work without improvement after which FJ restarts from the\n"
    "                  pool, in the effort's unit; 0 never restarts (default: 0)\n"
    "  --local-mip-effort e\n"
    "                  LocalMIP's effort, as --fj-effort (default: 3.2865)\n"
    "  --local-mip-patience p\n"
    "                  LocalMIP's patience, as --fj-patience (default: 3.1943)\n"
    "  --local-mip-restart r\n"
    "                  what a stalled LocalMIP search makes of its restart point (the\n"
    "                  pool's best, or with --crossover-restarts a draw): 'default'\n"
    "                  perturbs it, 'best' takes it as is, 'hybrid' gives each column\n"
    "                  with both bounds finite, on an even coin, a random value within\n"
    "                  them (Local-MIP v2's hybrid restart) (default: default)\n"
    "  --local-mip-restart-weights\n"
    "                  a restarted LocalMIP search starts its weights, with\n"
    "                  probability one half, at draws from {1, 2} instead of 1\n"
    "                  (CP-SAT's restart weight draw; default: at 1)\n"
    "  --root-lp-race m\n"
    "                  'on': IPX and PDLP with crossover race the original LP relaxation\n"
    "                  on two threads beyond --threads, and the first optimal basis\n"
    "                  goes to every HiGHS seat's first root LP; 'auto': only when the\n"
    "                  model has --root-lp-race-min-nonzeros nonzeros; off when its two\n"
    "                  threads do not fit the memory guard (default: off)\n"
    "  --root-lp-race-min-nonzeros n\n"
    "                  the nonzeros 'auto' needs (default: 100000, provisional)\n"
    "\n"
    "LNS, LocalMIP and FJ workers run until the race ends, which it does when its\n"
    "last HiGHS worker returns if nothing ends it before.\n"
    "\n"
    "Output: a line per worker, then the race's status, objective, dual bound, gap,\n"
    "time (s), setup (s: from the race's start until its workers start), exchange,\n"
    "bound sharing and winner, then a line per HiGHS worker with the seconds it\n"
    "spent applying the pool's cutoffs and importing its solutions, and its run\n"
    "time (zero overhead without the exchange; polls that find the pool unchanged,\n"
    "one atomic load each, are not timed):\n"
    "  overhead    <worker> <cutoff seconds> <import seconds> <run seconds>\n"
    "each followed by one with the pooled solutions it sent to the repair LP, those\n"
    "the LP reported feasible, imported or not (one no better than its incumbent,\n"
    "or failing the check after the LP, is rejected), and the seconds of those\n"
    "imports, part of the import seconds (zero without --repair-imports):\n"
    "  repair      <worker> <repairs> <repaired> <seconds>\n"
    "and one with the seconds HiGHS then spent adopting the upper limit those\n"
    "imports and cutoffs improved (propagation, reduced-cost fixing, the objective's\n"
    "cliques, pruning the node queue: what it does after its own incumbents too),\n"
    "in none of the seconds above:\n"
    "  adopt       <worker> <seconds>\n"
    "then a line per HiGHS worker with the seconds from the race's start until it\n"
    "began its search (presolve, setup, trivial heuristics and the mip-heuristics\n"
    "pre-root chain done; root node starting), '-' if it never did:\n"
    "  search      <worker> <seconds since the race started | ->\n"
    "then a line per worker with the seconds it spent publishing (the pool's check\n"
    "and insert) and reading pool entries, its whole exchange time (those, the\n"
    "cutoffs, imports and bound exchange; waits for a pool's lock included) and the\n"
    "wall-clock seconds its thread ran:\n"
    "  exchtime    <worker> <publish s> <pool read s> <total s> <wall s>\n"
    "then, with bound sharing, a line per HiGHS worker with the bounds it exported\n"
    "and imported, the pulls that left it infeasible and the seconds spent on each,\n"
    "followed by those its root node handed over and imported (handed over: kept\n"
    "counting after the pool refused one of its solutions, when the worker stops\n"
    "exporting), and one with the bound pool's publishes, tightenings, pulls past\n"
    "its version check, shard locks, locks that found the shard held and seconds\n"
    "blocked:\n"
    "  bounds      <worker> <exported> <imported> <infeasible> <export s> <import s>\n"
    "  rootbounds  <worker> <exported> <imported>\n"
    "  boundpool   <publishes> <tightenings> <pulls> <locks> <waits> <blocked s>\n"
    "then a line per LNS worker and operator (mutation, crossover) with the\n"
    "neighbourhoods it tried and how many improved the pool, proved nothing better\n"
    "or hit their limit:\n"
    "  lns         <worker> <operator> <tried> <improved> <no-better> <limit>\n"
    "then a line per worker with the CPU seconds its thread used and the wall-clock\n"
    "seconds it ran, setup included, from two clocks (CPU well below wall: the thread\n"
    "waited, or shared a CPU with another runnable thread):\n"
    "  cpu         <worker> <cpu seconds> <wall seconds>\n"
    "then, with --root-lp-race running, a line per HiGHS worker that ran with whether its\n"
    "first root LP took the side race's basis ('taken', 'own', or '-' when no root\n"
    "LP asked), that LP's simplex iterations, and the seconds from the race's start\n"
    "until the worker was past its root (its root LP solution, or its end); the\n"
    "race's lines above say 'root LP race off', 'none' or '<ipx|pdlp> <seconds>':\n"
    "  root basis  <worker> <taken|own|-> <iterations> <seconds>\n"
    "then one line per improvement of the race's best objective, in order, the last\n"
    "one the objective reported:\n"
    "  incumbent   <seconds since the race started> <objective> <worker>\n"
    "\n"
    "Exit status: 0 when at least one HiGHS worker ended without an error, 1 when\n"
    "every HiGHS worker failed or the model or config could not be used, 2 for a\n"
    "usage error.\n";

struct CliArgs {
    std::string model_path;
    double time_limit_s = std::numeric_limits<double>::infinity();
    // The portfolio's first `threads` entries; 0 until `resolve_threads`.
    std::size_t threads = 0;
    // Each HiGHS seat's threads, within `threads` (`share_seat_threads`).
    std::size_t seat_threads = 1;
    // The memory the race's threads may take, in MB; unset: what the
    // machine has available at the start.
    std::optional<double> memory_limit_mb;
    int seed = 0;
    std::string config_path;
    std::string log_dir;
    GapLimits gaps;
    HeuristicSettings heuristics;
    // Whether the LocalMIP and FJ entries are dropped
    // (`drop_heuristic_workers`).
    bool no_heuristics = false;
    // Whether the first LocalMIP entry runs FJ first (`early_fj_worker`).
    bool early_fj = false;
    // Whether the workers read the pool's solutions
    // (`WorkerConfig::reads_pool`); every worker publishes to it either way.
    // Off, each LNS entry is a default seat (`lns_to_default_seats`).
    bool solution_exchange = true;
    // Which variable bounds the HiGHS workers share.
    BoundSharing bound_sharing = BoundSharing::kAll;
    // Which dual reductions bound sharing confines to the dual worker.
    DualConfinement dual_confinement = DualConfinement::kStrong;
    // Whether the dual worker exports its bounds
    // (`WorkerConfig::exports_bounds`).
    bool dual_worker_exports = true;
    // Whether every pooled bound that tightens is applied
    // (`WorkerConfig::bound_strengthening` 0).
    bool bound_import_any = false;
    // Each HiGHS worker's `WorkerConfig::import_tries`, and whether its
    // rows are permuted (`WorkerConfig::row_permutation`).
    std::size_t import_tries = 0;
    bool permute_rows = true;
    // Each HiGHS worker's `WorkerConfig::repair_imports`.
    bool repair_imports = false;
    // Whether the HiGHS workers run FJ and LocalMIP in their own searches
    // as their seats ask (#66); off, none does.
    bool seat_local_search = true;
    // Each HiGHS worker's `WorkerConfig::local_mip_violation_patience`.
    bool local_mip_violation_patience = true;
    // Whether the seats of `kDfsSeats` search depth-first-like (#53).
    bool dfs_seats = false;
    bool help = false;
};

// `args` excludes the program name.
std::expected<CliArgs, std::string> parse_args(std::span<const std::string_view> args);

// Resolves `threads`, when not given, to `physical_cores`, at least 1.
void resolve_threads(CliArgs& cli, std::size_t physical_cores);

// The machine's physical cores, distinct (package, core) pairs of its online
// CPUs as Linux's sysfs lists them; without that, the hardware threads, at
// least 1.
std::size_t physical_cores();

// The memory available for new work, in MB, Linux's MemAvailable; unset
// where it cannot be read.
std::optional<double> available_memory_mb();

}  // namespace mip_concurrent
