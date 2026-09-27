# Stage 0: vanilla and patched HiGHS baselines

The reference every later stage is compared against (issues #3 and #4): two arms, single-thread, 600 s, on the MIPFEAS set (the MIPLIB 2017 benchmark set minus the known-infeasible instances, 233 instances).

| arm | binary | options |
|---|---|---|
| `vanilla` | unpatched HiGHS 1.15.1 (`$VANILLA_HIGHS`, default `/usr/local/bin/highs`) | `threads=1`, `random_seed=<seed>` |
| `all` | patched HiGHS from the pinned mip-heuristics (`build/bin/highs`) | `threads=1`, `random_seed=<seed>`; every heuristic at its shipped default |

`bench/stage0.py` drives mip-heuristics' benchmark harness (`run_benchmark.py`, `analyze_results.py`, `parse_highs_log.py`) from the pinned dependency. Nothing from mip-heuristics is copied into this repository.

## Requirements

- A configured and built tree (`cmake -B build ... && cmake --build build`, see the top-level README). It provides the patched binary and the fetched mip-heuristics source at the pinned commit. `run` fails if either is missing, or if the fetched tree is not at the pin in `CMakeLists.txt`.
- An unpatched HiGHS of the same tag. `run` probes both binaries with the harness's own check and refuses a patched vanilla binary, an unpatched patched one, or another version.
- The MIPLIB 2017 collection as `.mps.gz`. `--data-dir` names it; otherwise the harness's search applies: `$MIPLIB_DIR`, then `~/data/miplib`, then `/tmp/miplib`. mip-heuristics' `bench/download_miplib.sh` fetches it (3.5 GB). `run` refuses a missing directory, or an instance list with names not found in it.
- Python 3.10.12 or later, standard library only. Nothing to install.

## Commands

```bash
# Check the inputs and print the exact harness commands; stages and solves nothing.
bench/stage0.py run --dry-run --jobs 8

# The baseline (#4): 233 instances, 600 s, seed 0, both arms.
bench/stage0.py run --jobs 8
bench/stage0.py run --jobs 8 --wall-time-budget 28800   # or in 8-hour windows; rerun to resume
bench/stage0.py report                                  # the table, plus bench/results/stage0/stage0_runs.csv

# More seeds later: runs only the missing (arm, seed, instance) triples.
bench/stage0.py run --jobs 8 --seeds 0 1 2
```

Defaults: `--output bench/results/stage0`, `--time-limit 600` (for an existing tree, the tree's own limit), `--seeds 0`, the harness's `instances_mipfeas.txt`, and `--jobs` set to a quarter of the hardware threads. `bench/results/` is gitignored.

## What `run` does

0. **Checks** both binaries, the MIPLIB directory and the instance list, using the harness's own `check_binary`, `resolve_data_dir` and `find_instance_file`, before anything is staged. `--dry-run` stops here and prints one harness command per pending instance.
1. **Stages** the patched binary and the harness at the pinned commit (`git archive` of its `bench/` and `cmake/FetchHiGHS.cmake`) into `<output>/_harness/`. It also writes `manifest.json` with the mip-concurrent and mip-heuristics commits, SHA-256 of both binaries, the time limit, `threads=1` and the machine. All runs use the staged copies. `pre-push` runs `rm -rf build`, and without the staged copies a push during a campaign would delete the binary and scripts under the running jobs.
2. **Refuses to resume** into a tree measured differently: another mip-heuristics pin, another vanilla binary, or another time limit. Start a new `--output` for those.
3. **Runs** each pending instance as one `run_benchmark.py` process with `--configs all vanilla --threads 1 --skip-existing --interleave`, `--jobs` processes at a time. An instance is pending while any (arm, seed) lacks a non-empty log, which is the harness's own resume rule. Each process's output goes to `<output>/_harness/runner/<instance>.out`. A failed solve leaves the harness's `<instance>.log.err`, and the next run retries it.
4. **Holds an exclusive `flock`** on `$BENCH_LOCK` (default `/tmp/bench.lock`) for the whole run, so two timed runs never overlap. Point `BENCH_LOCK` at the lock file other benchmark sessions on the machine use. `--lock ''` turns the lock off.

`--wall-time-budget SECONDS` stops *launching* instances once the budget has passed. Instances already running finish both arms, so a window can overrun by up to 2 × seeds × the time limit (20 minutes at one seed). Size the budget as the window minus that. Ctrl-C loses only the runs in flight, and the next run repeats them.

### Parallelism

The harness runs its solves one after another. `stage0.py` gets parallelism by running one harness process per instance, `--jobs` at a time, all writing into one results tree. This is safe because each run writes only `<config>/seed<N>/<instance>.{log,opts}` (and `.log.err`), so processes working on different instances never write the same file, and `makedirs(exist_ok=True)` is race-free. Scheduling is dynamic: a free slot takes the next pending instance. Static chunks of the list would leave slots idle behind a chunk full of 600 s instances. Within an instance, the two arms run back to back in one process, so a budget stop never leaves an instance with only one arm.

Each job is one solver thread. The primal integral is measured in wall-clock time, so load from other jobs slows every run: jobs share L3 cache and memory bandwidth, and SMT siblings share a core. Keep `--jobs` at or below half the physical cores on an otherwise idle machine. The default, a quarter of the hardware threads, is 8 on a 16-core SMT-2 machine. Both arms run under the same load, so the paired comparison holds up better than the absolute numbers. Absolute scores from different machines or job counts are not comparable. This slowdown has not been measured.

## Campaign time

An upper bound for one seed is 233 × 600 s × 2 arms = 77.7 h of solver time. Many instances finish early. In mip-heuristics' own 600 s run of the same two arms (16-thread default, same HiGHS tag), vanilla used 25.5 h and patched 25.6 h, 51.1 h together. 132 vanilla and 135 patched runs hit the limit, 22 h of each arm's total, so the estimate depends little on how fast the other runs are. The branch-and-bound in both arms already ran one worker there (`max_workers = 1` in the logs); in the patched arm, `threads=1` also reduces each heuristic to one worker. With dynamic scheduling the wall time is about solver time / jobs, plus one instance pair of tail (at most 20 min):

| jobs | one seed | three seeds |
|---|---|---|
| 1 | ~51 h | ~153 h |
| 8 | ~6.5 h | ~19.5 h |
| 12 | ~4.5 h | ~13 h |
| 16 | ~3.5 h (contended) | ~10 h |

These are estimates from another configuration's times, not measurements. The first real window's `runner/*.out` timestamps give the actual rate.

## The report

`report` prints the harness's `analyze_results.py --configs all vanilla --summary` output (paper metrics, category breakdown, mipfeas headline, killed runs), then the Stage 0 table:

| column | definition |
|---|---|
| PI SGM | primal integral, the benchmark's own formula as `parse_highs_log.py` implements it: penalty 2 before the first incumbent, 1 on a sign flip, else \|z − z*\| / max(\|z\|, \|z*\|, 1) rounded to 6 decimals; integrated over [0, T] and divided by T; shifted geometric mean, shift 0.001. z* is the benchmark's `mipfeas_optimal_objective.csv` |
| feasible | an incumbent by the limit |
| opt. found | reference objective reached: benchmark penalty 0 at the limit |
| opt. proven | HiGHS status `Optimal` within the limit |
| time SGM | solve time capped at the limit (the CSV's `solve_time`), shifted geometric mean, shift 1 s |
| wins | strictly better final objective than the other arm (the harness's `count_wins`) |

With several seeds, each instance is represented by the harness's seed-median run. The machine-readable table is one row per (arm, seed, instance) in `<output>/stage0_runs.csv`. `--instances FILE` restricts both tables. The extra columns are computed by functions imported from the staged harness (its parser, reference objectives, seed aggregation, win count), so they follow the harness's parsing.

## Tests

`bench/test_stage0.py` (standard-library `unittest`) runs in the normal ctest suite as `bench_stage0_*` (label `bench`, about 2 s), so the push gate covers it:

- `DryRun`: both arms get the right binaries, `threads=1`, and the configured time limit, seeds, instance list, output tree, MIPLIB directory and job count; finished instances are not rerun; a dry run creates nothing.
- `Failures`: a missing build, a missing or wrongly pinned mip-heuristics source, a missing patched binary, a missing vanilla binary, a patched or wrong-version vanilla binary, a missing MIPLIB directory, and an instance not in it each stop with a clear message.
- `Scoring`: a hand-made results tree of fake HiGHS logs, with a no-solution case and an opposite-sign case, scored by `report`. Per-run integrals, the harness's headline SGMs and the Stage 0 table match values worked out by hand from the MIPFEAS formula.
- `EndToEnd`: both arms on two of HiGHS's bundled models (`flugpl`, `egout`) at a 5 s limit into a temporary tree, then `report`. It is reported as skipped where no unpatched HiGHS 1.15.1 is at `$VANILLA_HIGHS` or `/usr/local/bin/highs`.

No test solves a MIPLIB instance.

## Checking the harness against a known result

Before the campaign, on an idle machine, compare the vanilla arm on `instances_smoke.txt` at 60 s with the same six instances cut at 60 s from mip-heuristics' 600 s run (next section). HiGHS's branch-and-bound uses one worker in both, so `threads=1` should not change the result, and the two PI SGMs should agree within run-to-run noise. The reference gives 0.0153. A run made on 2026-09-27 on a heavily loaded machine (load 60 to 88 on 32 hardware threads) gave 0.0227, with every solve 1.3 to 1.8 times slower. A default-thread vanilla run under the same load gave 0.0243, which points to machine load rather than `threads=1` or the pipeline.

```bash
bench/stage0.py run --output bench/results/stage0-smoke-idle --time-limit 60 \
    --instances bench/stage0/instances_smoke.txt --jobs 6   # a fresh tree: an existing one only resumes
bench/stage0.py report --output bench/results/stage0-smoke-idle
bench/stage0.py report --output <mip-heuristics checkout>/bench/results/mipfeas \
    --time-limit 60 --instances bench/stage0/instances_smoke.txt --csv /tmp/mh16-60.csv
```

## The mip-heuristics headline as an extra reference

mip-heuristics' published result is a 600 s run of the same two arms with HiGHS's default thread count (16 workers), not `threads=1`. It is useful context but not a Stage 0 baseline. Its results tree is not published and must not be committed here. Where a checkout has it, score it with the same command:

```bash
bench/stage0.py report --output <mip-heuristics checkout>/bench/results/mipfeas --csv /tmp/mh16.csv
```

A tree that `run` did not create has no manifest, so its time limit defaults to 600 s, and the per-run CSV is written only where `--csv` says. On the tree behind mip-heuristics' README (pin `abfd338`), this gives:

| arm | PI SGM | feasible | opt. found | opt. proven | time SGM [s] | wins |
|---|---|---|---|---|---|---|
| all | 0.0484 | 214 | 114 | 98 | 188.1 | 49 |
| vanilla | 0.0637 | 211 | 114 | 101 | 198.9 | 36 |

These match that README's full-set row (PI 0.0484 and 0.0637, feasible 214 and 211, wins 49 and 36).
