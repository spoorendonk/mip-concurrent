# mip-concurrent

Concurrent MIP solving: diversified MIP solvers race one model, exchange solutions and variable bounds through shared pools with no coordinator thread, and dedicated heuristic workers (local search, large neighbourhood search) keep improving the shared solutions.

The design follows *Race, Exchange, Improve: Finding high-quality MIP solutions quickly* (Mexi & Rehfeldt, [arXiv:2609.05954](https://arxiv.org/abs/2609.05954)). The branch-and-bound engine is [HiGHS](https://github.com/ERGO-Code/HiGHS) with the heuristics of [mip-heuristics](https://github.com/Spoorendonk/mip-heuristics) compiled in.

Status: Stage 4, the last build stage. The driver races single-threaded HiGHS workers that share their solutions through one pool: each worker publishes every new incumbent and imports the best one it did not find; HiGHS, patched, polls the pool after every node, importing its best solution and applying its best objective as a cutoff. The HiGHS workers also share variable bounds through a bound pool, and an LNS worker and LocalMIP and FJ workers improve the pooled solutions. The build stages are tracked as epics in the issue tracker.

## Build

Requires CMake 3.25+ and a C++23 compiler (GCC 13+ or Clang 17+).

```bash
python3 -m venv .venv
.venv/bin/pip install clang-format==22.1.8 clang-tidy==22.1.8 ruff==0.16.3
cmake -B build -DCMAKE_BUILD_TYPE=Release -DMIP_CONCURRENT_REQUIRE_LINT=ON
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

The build fetches [mip-heuristics](https://github.com/Spoorendonk/mip-heuristics) at a pinned commit, which in turn fetches and patches HiGHS v1.15.1; this repository's own HiGHS patch (`cmake/highs_patch/apply_patch.cmake`) runs after mip-heuristics' in the same step, and a patched binary's log header says `mip-concurrent patch version N active`. The first configure clones both (plus Catch2), and the first build compiles all of HiGHS: about a minute and a half on 32 threads. Install [ccache](https://ccache.dev): the build uses it for every target, HiGHS's included, when it is on PATH (`-DMIP_CONCURRENT_CCACHE=OFF` turns it off for all of them), and a clean rebuild with a warm cache takes about 15 s. The cache hits only for the same absolute checkout path; for a second worktree or clone, set ccache's `base_dir` to a directory above both. The tests read HiGHS's bundled instances from the fetched tree.

mip-heuristics is fetched shallowly through a tag (`MIP_HEURISTICS_TAG` in `CMakeLists.txt`), and configure checks that it is the pinned commit (`MIP_HEURISTICS_SHA`). To move to a newer mip-heuristics, tag a commit on its main, set both to that tag and its full commit SHA, and rebuild from a clean tree.

## Usage

```
mip-concurrent <model> [--time-limit s] [--workers k] [--seed s] [--config file] [--log-dir dir]
               [--mip-rel-gap g] [--mip-abs-gap g]
               [--lns n] [--local-mip n] [--fj n] [--no-heuristics] [--no-exchange]
                      [--no-bound-sharing] [--continuous-bounds]
```

Races `k` single-threaded workers on the model (default: half the hardware threads), each on a seat of a settings portfolio; the last `--lns` of them are LNS workers (below), the rest HiGHS workers. The race stops when a worker proves the model optimal, infeasible or unbounded, when the best shared solution and the best proven dual bound are within the race's gap (`--mip-rel-gap`, default 1e-4, and `--mip-abs-gap`, default 1e-6, HiGHS's own options and defaults, held race-wide), at the wall-clock limit, or when every HiGHS worker has returned (LNS, LocalMIP and FJ workers, below, run until the race stops). It prints each worker's seat, status, primal and dual bound, run time and exchange counts (solutions published, imported, and imported but rejected), then the race's status and why it stopped, the objective of the best solution (re-checked against the model), the best dual bound, the gap, whether the exchange was on, and the worker whose solution it is. `--no-exchange` is the ablation without solution exchange: each HiGHS worker races alone, with exchange counts of zero. With no shared pool the race has no primal side to check its gap against: it stops at the first proof, at the limit or when every worker has returned, and each worker still stops on its own at the race's gap. A worker that ends infeasible after importing a solution has proved that solution optimal, as in SCIP's concurrent mode. Proofs and dual bounds count only from workers at the race's feasibility tolerance, the loosest any seat runs with: a seat configured tighter can call infeasible, or prove optimal, what the race's tolerance improves on. `--log-dir` gives each worker its own log file; without it the workers log nothing. The exit status is 0 when at least one HiGHS worker ended without an error, 1 when every HiGHS worker failed or the model or config could not be used, and 2 for a usage error.

### Portfolio

A seat is a HiGHS option set plus a seed offset. Worker `i` of `k` takes seat `i mod S` of the portfolio's `S` seats: fewer workers take the first seats, so seats are listed in priority order, and more workers cycle through them again. Its random seed is `s` + the seat's offset + one stride per completed cycle, where the stride is the larger of `S` and the largest offset + 1, wrapped to [0, 2^31). So a cycled copy differs from its seat by the seed alone, and with offsets below 2^20 (the parser's limit) no two of up to 2048 workers share a seed as long as no two seats share an offset.

The built-in portfolio has eight seats. It follows the ten-setting SCIP portfolio of *Race, Exchange, Improve* (§2.1), rebuilt from the switches HiGHS v1.15.1 has: HiGHS has no emphasis settings, and its node selection and depth-first search cannot be configured. The periodic and perpetual local-search settings are left to the dedicated LocalMIP and FJ worker threads. [`src/highs_portfolio.h`](src/highs_portfolio.h) holds it as a portfolio file, with the reasoning for each seat.

| # | seat | options | mip-heuristics chain |
|---|---|---|---|
| 0 | `default` | none: the single-thread patched baseline | on |
| 1 | `feasibility` | `mip_heuristic_effort = 0.2`, no cut separation below the root, no strong branching | on |
| 2 | `no-presolve` | `presolve = off` | off |
| 3 | `default-2` | none, another seed | off |
| 4 | `light-separation` | no cut separation below the root; presolve without sparsify, probing and enumeration; no restart | off |
| 5 | `feasibility-2` | `feasibility`, another seed | on |
| 6 | `heuristic-heavy` | `mip_heuristic_effort = 0.5`, ZI round and shifting on | off |
| 7 | `fast-branching` | no strong branching, no symmetry detection | off |

`--config` reads a portfolio file: HiGHS options-file lines (`name = value`, `#` comments), with `[seat]` headers starting seats and `seed = n` setting a seat's offset (default: its index). Seat names are unique, and `seed` appears at most once per seat, inside it, with a value from 0 to 2^20 - 1. Seats in the file replace the built-in ones, and options before its first header are shared by its seats, each of which may set them again. A file with no headers at all (a plain HiGHS options file) overrides every built-in seat instead: its options win where a seat sets the same option. The driver sets `threads`, `parallel`, `random_seed`, `time_limit`, the logging options and the gaps `mip_rel_gap` and `mip_abs_gap` itself and refuses them in a config. It also refuses the options that would change what a worker's result means to the race (`objective_bound`, `solve_relaxation`, `user_objective_scale`, `user_bound_scale`), those that change the model HiGHS solves (`infinite_cost`, `infinite_bound`, `small_matrix_value`, `large_matrix_value`), and every option that makes HiGHS write a file.

### Heuristic workers

`--local-mip n` and `--fj n` add LocalMIP and FJ worker threads beside the `k` HiGHS workers, as the paper's perpetual local search (ReXiLS, §2.3). Each runs [mip-heuristics](https://github.com/Spoorendonk/mip-heuristics)' continuous runner for the whole race:
- it publishes every solution it finds that beats the pool's best, as the paper's worker does, and the pool checks it against the original model;
- when its search stalls, it restarts from the pool's best solution or a crossover of pooled ones;
- an FJ worker runs FJ until the pool holds a solution and then LocalMIP, our reading of "FJ early on".

They search at the tightest HiGHS worker's feasibility tolerance, so every HiGHS worker can import what they publish. They prove nothing: their dual bound is always the worst one. They end only at the race's stop, which comes at the latest when the last HiGHS worker returns. Their publishes that lower the pool's best check the race's gap, as a HiGHS worker's do. The counts default to 1 each, so `--workers 8 --lns 0` races the Stage 1 configuration: eight HiGHS workers, one LocalMIP and one FJ. `--no-heuristics` sets both counts to 0, wherever it stands on the command line. If mip-heuristics cannot search the model, the heuristic workers end at once with an error and the HiGHS workers race alone.

### LNS workers

`--lns n` puts LNS workers in the place of the last `n` of the `k` seats, as the paper replaces one branch-and-bound seat with its LNS worker at the same thread count (§2.3), so `--workers k` keeps counting the solver threads. It defaults to 1 when `k` is 2 or more and the exchange is on, else to 0; at least one HiGHS worker must remain. An LNS worker keeps its seat's seed and log file but none of its options. It repeatedly fixes part of a pooled solution (mutation, or crossover of two pooled solutions) and solves the rest as a sub-MIP with a separate HiGHS, the pool's best objective as its cutoff, publishing each improvement as the sub-solve finds it. As SCIP's ALNS does (#50), the sub-solve searches below the pool's best by a share of the gap to the race's dual bound (`--lns-min-improve r`, default 0.01; 0 searches below the pool's best itself), and with bound sharing each neighbourhood is clamped to the bound pool, a fixing outside it dropped (`--no-lns-pool-bounds` turns that off). `--lns-live-cutoff`, off by default and not SCIP's, lets the sub-solve follow the pool's best as its cutoff while it runs. A one-seed laptop smoke check found no lost solve with SCIP's settings; the workstation run decides whether they stay the default. Like the heuristic workers it proves nothing and runs until the race's stop. After the `overhead` lines the race prints, per LNS worker and operator, `lns <worker> <operator> <tried> <improved> <no-better> <limit>`. `--no-heuristics` leaves the LNS workers in place: `--lns 0` is their own switch. So the default `--workers 8` races the Stage 3 configuration: seven HiGHS workers, one LNS, one LocalMIP and one FJ.

Deviations from the paper:
- The heuristic workers search the original model, not a minimally presolved one, so every solution is already in the pool's space.
- A race without solution exchange refuses heuristic and LNS workers, since they only feed and read the pool. The "no exchange" ablation therefore also drops LocalMIP and FJ: `--no-exchange` is a usage error unless `--no-heuristics` (or `--local-mip 0 --fj 0`) comes with it, so the second change is never made silently. Without the exchange `--lns` defaults to 0, and an explicit count above 0 is a usage error.

### Bound sharing

With the exchange on, the HiGHS workers share globally valid variable bounds through a bound pool over the original model's columns (§3.2 of the paper): 32 shards of contiguous columns, each with a lock and a version, behind one global version counter, so a worker whose pool has not changed pays one atomic load per poll. HiGHS, patched, exports the integer bounds its presolve and its global domain propagation tighten (after setup, at each of its root node's five solution-exchange points and on every change to its global domain in the main loop), and imports the pool's after setup, on restart, at those root points (propagating at once) and after each sync of its global domain, where no node is installed. Every column presolve keeps shares its bounds through the affine map presolve replaced it by (a shift, a negation, a scaling, an integer substitution x = d z + b), a negative scale swapping lower and upper and a bound rounded inward wherever the column is integral; only a column presolve merged with a duplicate does not. Continuous columns' bounds are exported only with `--continuous-bounds`, each relaxed outward by 10 × feastol × max(1, |b|): HiGHS propagates them with feasibility-tolerance slack, compounding along a chain, so an exact one could cut off a solution the race accepts. That option is off by default until measured.

Two workers' dual reductions or symmetry handling could together cut off every optimal solution, so only the first HiGHS seat (`default`), the dual worker, keeps all of them, and it never exports; every other seat runs without the strong dual presolve reductions (below) and with `mip_detect_symmetry = false`. Cutoff-based reductions stay on everywhere: they hold for every solution better than the incumbent, which the pool holds. For the same reason a worker stops exporting once the pool refuses one of its solutions, and a worker that imported a bound counts, like one that imported a solution, as having searched under the pool's best, so its infeasibility proves the pool's best optimal. By default only HiGHS's strong dual reductions, those that keep only some optimal solutions, are confined, as SCIP's concurrent solver confines them: every seat keeps the weak ones, which keep every optimum (strictly signed reduced costs and row duals), through the patch's `presolve_strong_dual_reductions` option, so the pool's bounds hold for every optimal solution rather than every solution better than its best; the classification of each HiGHS rule is in the patch script. `--confine-dual-reductions` confines every dual presolve reduction instead, Stage 4's original choice. A one-seed laptop smoke check found no lost solve or wrong answer either way (#46); the workstation run decides whether the default stays. `--no-bound-sharing` is the ablation: no bounds shared, every seat keeping its dual reductions and symmetry handling. With bound sharing the race prints, after the `overhead` lines, per HiGHS worker `bounds <worker> <exported> <imported> <infeasible> <export s> <import s>` and `rootbounds <worker> <exported> <imported>`, those its root node handed over and took (the root's exports counted as handed over, so once the pool has refused one of the worker's solutions they can exceed the line before), and the pool's `boundpool <publishes> <tightenings> <pulls> <locks> <waits> <blocked s>`.

## HiGHS changes

This repository's HiGHS patch changes the engine beyond mip-heuristics' heuristics:
- **Imports into a worker that already has an incumbent** ([#32](https://github.com/spoorendonk/mip-concurrent/issues/32)). HiGHS v1.15.1 screens a supplied solution by comparing its original-space objective with its own upper bound in reduced minimisation form, without converting it first, so once a worker had an incumbent an improving import could be dropped silently, depending on the model's offset and sense. The patch converts the objective first, as HiGHS's MIP-start path does, so an import that beats the worker's incumbent lands.
- **Switchable dual presolve reductions** ([#26](https://github.com/spoorendonk/mip-concurrent/issues/26)). Dominated-column fixing, dual fixing and column stuffing ignore `presolve_rule_off` upstream; the patch gates them on their rule bits (dominated columns 32, dual fixing 131072, column stuffing 262144), and puts the implied row-dual arguments (an inequality taken as an equation, dual-implied free columns, dual implied integrality) under the dual-fixing bit. No rule changes its value.
- **Strong dual reductions off on request** ([#46](https://github.com/spoorendonk/mip-concurrent/issues/46)). The option `presolve_strong_dual_reductions` (default true); set false, every dual presolve argument that keeps only some optimal solutions returns before acting, while the weak ones, which keep every optimum, run. The race sets it false on every confined seat by default; the classification of each rule is in the patch script.

## Benchmarks

`bench/stages.py` runs and scores every stage's arms the way the MIPFEAS benchmark scores them: Stage 0's vanilla and patched HiGHS single-threaded, then the race (`stage1`) and its ablations, all in one results tree. Each stage is measured on a smoke benchmark, 10 MIPFEAS instances at 60 s, as a preliminary signal of progress; the full 233-instance suite at 600 s runs once, at the last stage. It uses mip-heuristics' benchmark harness from the pinned dependency and needs Python 3.10.12 or later with nothing installed beyond the standard library. See [`bench/README.md`](bench/README.md) for the commands.
