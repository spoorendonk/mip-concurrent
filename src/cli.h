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
    "usage: mip-concurrent <model> [--time-limit s] [--workers k] [--seed s]\n"
    "                      [--config file] [--log-dir dir]\n"
    "                      [--mip-rel-gap g] [--mip-abs-gap g]\n"
    "                      [--lns n] [--local-mip n] [--fj n] [--no-heuristics]\n"
    "                      [--no-exchange] [--no-solution-exchange] [--no-bound-sharing]\n"
    "                      [--integer-bounds-only]\n"
    "                      [--bound-import-any]\n"
    "                      [--confine-dual-reductions] [--dual-worker-import-only]\n"
    "                      [--import-tries n]\n"
    "                      [--no-permute-rows] [--no-seat-local-search]\n"
    "                      [--no-heuristic-presolve]\n"
    "                      [--lns-time-limit s] [--lns-min-improve r] [--lns-live-cutoff]\n"
    "                      [--no-lns-pool-bounds] [--fj-effort e] [--fj-patience p]\n"
    "                      [--local-mip-effort e] [--local-mip-patience p]\n"
    "\n"
    "  --time-limit s  wall-clock limit for the whole race, in seconds (default: none)\n"
    "  --workers k     solver threads: the portfolio's first k seats, cycling when k\n"
    "                  exceeds them, the last --lns of them LNS workers (default: half\n"
    "                  the hardware threads)\n"
    "  --seed s        base random seed; each seat adds its own offset (default: 0)\n"
    "  --config file   a portfolio: '[seat]' sections of 'name = value' engine options,\n"
    "                  replacing the built-in seats, with options before the first\n"
    "                  section shared by its seats; a file without sections overrides\n"
    "                  every built-in seat with its options\n"
    "  --log-dir dir   write worker i's log to dir/worker_<i>.log (default: no logs)\n"
    "  --mip-rel-gap g race-wide relative optimality gap, as HiGHS's option\n"
    "                  (default: 1e-4); a config may not set it per seat\n"
    "  --mip-abs-gap g race-wide absolute optimality gap (default: 1e-6)\n"
    "  --lns n         LNS workers in place of the last n of the k seats, so at least\n"
    "                  one HiGHS worker remains (default: 1 when k is 2 or more and\n"
    "                  solutions are exchanged, else 0)\n"
    "  --local-mip n   LocalMIP worker threads beside the k workers (default: 1)\n"
    "  --fj n          FJ worker threads, LocalMIP once the race has a solution\n"
    "                  (default: 1)\n"
    "  --no-heuristics neither LocalMIP nor FJ, whatever --local-mip and --fj say;\n"
    "                  LNS workers stay (--lns 0 drops them)\n"
    "  --no-solution-exchange\n"
    "                  the paper's ablation without solution exchange: every worker\n"
    "                  still publishes to the pool, the race's record, but none reads\n"
    "                  it (HiGHS imports no solution and no cutoff, LocalMIP and FJ\n"
    "                  restart from their own best); the LNS seat a default HiGHS seat\n"
    "                  instead, so the thread count stays; a usage error with --lns\n"
    "                  above 0\n"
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
    "  --no-permute-rows\n"
    "                  every HiGHS worker sees the model's rows in their order\n"
    "                  (default: worker i's are permuted with seed i, as SCIP's\n"
    "                  concurrent solver does; worker 0 keeps the order)\n"
    "  --no-seat-local-search\n"
    "                  no FJ and LocalMIP inside the HiGHS workers' own searches:\n"
    "                  by default every built-in seat runs them before each root\n"
    "                  node, and the feasibility seats also every 20 levels of the\n"
    "                  tree, as SCIP's B&B seats do (HiGHS's mip_local_search_freq)\n"
    "  --no-heuristic-presolve\n"
    "                  the LocalMIP and FJ workers search the original model as it\n"
    "                  is (default: minimally presolved, fixed columns removed and\n"
    "                  empty and singleton rows dropped, as the paper's local search)\n"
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
    // Solver threads, HiGHS and LNS workers together; 0 until
    // `resolve_counts`.
    std::size_t workers = 0;
    // Of `workers`, the LNS workers; unset until `resolve_counts`.
    std::optional<std::size_t> lns;
    int seed = 0;
    std::string config_path;
    std::string log_dir;
    GapLimits gaps;
    HeuristicSettings heuristics;
    // Heuristic worker threads beside the HiGHS workers.
    std::size_t local_mip = 1;
    std::size_t fj = 1;
    // Whether the workers read the pool's solutions
    // (`WorkerConfig::reads_pool`); every worker publishes to it either way.
    bool solution_exchange = true;
    // Of the k seats, those that take the first seat's settings in place of
    // an LNS worker's (`add_default_seats`); set by `resolve_counts`.
    std::size_t default_seats = 0;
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
    // Whether the HiGHS workers run FJ and LocalMIP in their own searches
    // as their seats ask (#66); off, none does.
    bool seat_local_search = true;
    bool help = false;
};

// `args` excludes the program name.
std::expected<CliArgs, std::string> parse_args(std::span<const std::string_view> args);

// Resolves what `parse_args` leaves to the machine: `workers`, when not
// given, to half of `hardware_threads` (at least 1), and `lns`, when not
// given, to 1 when there are two workers or more and solutions are
// exchanged, else to 0; without solution exchange that seat is a default
// seat (`default_seats` 1) instead.  Refuses an `lns` that leaves no HiGHS
// worker.
std::expected<void, std::string> resolve_counts(CliArgs& cli, unsigned hardware_threads);

}  // namespace mip_concurrent
