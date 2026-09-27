# Stage 0: vanilla and patched HiGHS through the MIPFEAS harness

The Stage 0 measurement pipeline (issues #3 and #4): two arms, single-thread, scored the way the MIPFEAS benchmark scores them. #4's current scope is the [functionality check](#functionality-check), which shows on eight quick instances that the pipeline runs and scores correctly. The full baseline, the 233 instances of the MIPFEAS set (the MIPLIB 2017 benchmark set minus the known-infeasible instances) at 600 s that later stages would be compared against, is deferred to a later evaluation.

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

# #4: the functionality check (below), into a scratch tree; delete it afterwards.
# On Simon's workstation, share the lock the other benchmark suites there use:
export BENCH_LOCK=/tmp/lsndp-bench.lock
bench/stage0.py run --output bench/results/stage0-func \
    --instances bench/stage0/instances_functional.txt --time-limit 60 --jobs 8
bench/stage0.py report --output bench/results/stage0-func

# Deferred to the later evaluation, not part of #4 now: the full baseline,
# 233 instances, 600 s, seed 0, both arms.
bench/stage0.py run --jobs 8
bench/stage0.py run --jobs 8 --wall-time-budget 28800   # or in 8-hour windows; rerun to resume
bench/stage0.py report                                  # the table, plus bench/results/stage0/stage0_runs.csv

# More seeds later: runs only the missing (arm, seed, instance) triples.
bench/stage0.py run --jobs 8 --seeds 0 1 2
```

Defaults: `--output bench/results/stage0`, `--time-limit 600` (for an existing tree, the tree's own limit), `--seeds 0`, the harness's `instances_mipfeas.txt`, and `--jobs` set to a quarter of the hardware threads. `bench/results/` is gitignored.

## What `run` does

0. **Checks** both binaries, the MIPLIB directory and the instance list, using the harness's own `check_binary`, `resolve_data_dir` and `find_instance_file`, before anything is staged. `--dry-run` stops here and prints one harness command per pending instance.
1. **Stages** the patched binary and the harness at the pinned commit (`git archive` of its `bench/` and `cmake/FetchHiGHS.cmake`) into `<output>/_harness/`. All runs use the staged copies. `pre-push` runs `rm -rf build`, and without the staged copies a push during a campaign would delete the binary and scripts under the running jobs.
2. **Keeps a manifest**, `<output>/_harness/manifest.json`. Written once: the mip-heuristics pin, SHA-256 of both binaries, the vanilla path, the time limit, `threads=1`, the machine, and the mip-concurrent commit and whether its tracked files were dirty. Appended by every `run` (not a dry run) under `invocations`: the start time, `--jobs`, seeds, the instance list's path and SHA-256, the MIPLIB directory, and the mip-concurrent commit and dirty flag at that moment.
3. **Refuses to resume** into a tree measured differently. What decides a run's numbers must match: the mip-heuristics pin, the staged patched binary and the vanilla binary byte for byte, and the time limit. Start a new `--output` for any of those. What only selects or schedules work may change and is recorded per invocation: seeds (adding seeds is how a campaign grows), the instance list, the MIPLIB directory, `--jobs` and the checkout state. Keep `--jobs` constant within a campaign anyway, since it changes the load every run sees.
4. **Runs** each pending instance as one `run_benchmark.py` process with `--configs all vanilla --threads 1 --skip-existing --interleave`, `--jobs` processes at a time. An instance is pending while any (arm, seed) lacks a non-empty log, which is the harness's own resume rule. Each process's output goes to `<output>/_harness/runner/<instance>.out`. A failed solve leaves the harness's `<instance>.log.err`, and the next run retries it.
5. **Holds an exclusive `flock`** on `$BENCH_LOCK` (default `/tmp/bench.lock`) for the whole run, so two timed runs never overlap. Every harness process inherits the locked descriptor, and a flock is released only when the last holder of the open file exits. A driver killed even with SIGKILL therefore leaves the lock held by its running harness processes, and a rerun waits for them instead of starting a second process on their instances. To coordinate with other benchmark suites on a machine, set `BENCH_LOCK` to the lock file they use, in every suite. `--lock ''` turns the lock off, and with it that protection.

`--wall-time-budget SECONDS` stops *launching* instances once the budget has passed. Instances already running finish both arms. Normally that is 2 × seeds × the time limit (20 min at one seed and 600 s), but the harness kills a solve only at 1.5 × the limit + 120 s, so the worst case is 2 × seeds × 1020 s (34 min at one seed). Size the budget as the window minus that. Ctrl-C loses only the runs in flight, and the next run repeats them.

### Parallelism

The harness runs its solves one after another. `stage0.py` gets parallelism by running one harness process per instance, `--jobs` at a time, all writing into one results tree. This is safe because each run writes only `<config>/seed<N>/<instance>.{log,opts}` (and `.log.err`), so processes working on different instances never write the same file, and `makedirs(exist_ok=True)` is race-free. Scheduling is dynamic: a free slot takes the next pending instance. Static chunks of the list would leave slots idle behind a chunk full of 600 s instances. Within an instance, the two arms run back to back in one process, so a budget stop never leaves an instance with only one arm.

Each job is one solver thread. The primal integral is measured in wall-clock time, so load from other jobs slows every run: jobs share L3 cache and memory bandwidth, and SMT siblings share a core. Keep `--jobs` at or below half the physical cores on an otherwise idle machine. The default, a quarter of the hardware threads, is 8 on a 16-core SMT-2 machine. Both arms run under the same load, so the paired comparison holds up better than the absolute numbers. Absolute scores from different machines or job counts are not comparable. This slowdown has not been measured.

## Campaign time

For the deferred full evaluation; the functionality check takes a few minutes.

An upper bound for one seed is 233 × 600 s × 2 arms = 77.7 h of solver time. Many instances finish early. In mip-heuristics' own 600 s run of the same two arms (16-thread default, same HiGHS tag), vanilla used 25.5 h and patched 25.6 h, 51.1 h together. 132 vanilla and 135 patched runs hit the limit, 22 h of each arm's total, so the estimate depends little on how fast the other runs are. The branch-and-bound in both arms already ran one worker there (`max_workers = 1` in the logs); in the patched arm, `threads=1` also reduces each heuristic to one worker. With dynamic scheduling the wall time is about solver time / jobs, plus one instance pair of tail (normally at most 20 min, 34 min if a solve overruns its limit):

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
| PI SGM | primal integral, shifted geometric mean, shift 0.001 (see the formula below). z* is the benchmark's `mipfeas_optimal_objective.csv` |
| feasible | an incumbent by the limit, with the harness's 1 s grace for the node running when the clock ran out |
| opt. found | the reference objective was reached: the benchmark penalty of the last incumbent by the limit is 0 after rounding to 6 decimals |
| opt. proven | HiGHS closed its own gap: status `Optimal` within the limit |
| time SGM | solve time, shifted geometric mean, shift 1 s. Capped at the limit. A run that did not finish cleanly (time limit reached, killed by the harness, no Solving report) counts at the limit: the parser leaves a killed run's solve time at 0 |
| wins | strictly better final objective than the other arm (the harness's `count_wins`; see the caveat below) |

With several seeds, each instance is represented by the harness's seed-median run. The machine-readable table is one row per (arm, seed, instance) in `<output>/stage0_runs.csv`. `--instances FILE` restricts both tables. The extra columns are computed by functions imported from the staged harness (its parser, reference objectives, seed aggregation, win count), so they follow the harness's parsing.

### The primal-integral formula

Stage 0 scores with the benchmark script's formula, as `parse_highs_log.py` implements it (`create_primalintegral.py` in the MIPFEAS results archive), because the published MIPFEAS numbers come from that script. Per incumbent z against the reference z* (every instance is a minimisation):

- p = 2 before the first incumbent;
- p = 1 when z and z* have opposite signs;
- otherwise p = max(0, round((z − z*) / max(\|z\|, \|z*\|, 1), 6)).

P(T) integrates p over [0, T] and divides by T, so it lies in [0, 2]. The paper (§4) and #3 write the ratio as \|z − z*\| / max(\|z\|, \|z*\|), with p = 0 when both are below 1e-6. The script differs in three ways: the extra 1 in the denominator, the rounding to 6 decimals, and the floor at 0 for an incumbent better than z*. The first matters only when \|z*\| < 1, which holds for 16 of the 233 MIPFEAS instances (8 with z* = 0). On mip-heuristics' 16-worker tree the two formulas give different integrals on 8 instances, all among those 16 (for example `mad`, `s100`, `neos-5195221-niemur`), and move the SGMs from 0.0484 / 0.0637 (script) to 0.0500 / 0.0654 (paper). The `Scoring` test has three cases that tell the formulas apart.

### "opt. found" and "opt. proven"

These follow the paper's §4 wording. "opt. found" counts runs whose reference objective was reached: zero rounded penalty against z*. "opt. proven" counts runs on which the solver closed its own primal–dual gap, which for HiGHS means stopping within `mip_rel_gap` (default 1e-4). A run can therefore be proven but not found: HiGHS stops once its incumbent is within 1e-4 of its own bound, and that incumbent can still sit above z* by more than the 6-decimal rounding. On `tr12-30`, both arms stop with 130599 against z* = 130596, a relative gap of 2.3e-5. In mip-heuristics' 16-worker tree that happens on 9 patched and 8 vanilla runs. The reverse, found but not proven, is the ordinary case of reaching z* before the limit without closing the gap.

### Caveat: killed runs and wins

The harness's `count_wins` compares the final primal bound from HiGHS's Solving report. A run the harness killed has no report, so its bound is infinite, and the win or tie its last incumbent deserves goes to the other arm. In mip-heuristics' 16-worker tree this affects `neos-5114902-kasavu`: both arms were killed, the patched arm's last incumbent was 753 against vanilla's 2172, and no win is counted, so the patched arm's 49 wins would be 50. The Stage 0 table uses the harness's count, so it matches the harness's own tables. An issue for mip-heuristics is proposed.

## Tests

`bench/test_stage0.py` (standard-library `unittest`) runs in the normal ctest suite as `bench_stage0_*` (label `bench`, a few seconds), so the push gate covers it. Where a test needs a solve it uses a fake vanilla binary (a shell script that prints the banner) and at most the patched binary on a bundled model. The lock tests are event-driven: the fake solve blocks until the test releases it, so no step depends on timing.

- `DryRun`: both arms get the right binaries, `threads=1`, and the configured time limit, seeds, instance list, output tree, MIPLIB directory and job count; finished instances are not rerun; a dry run creates nothing.
- `Failures`: a missing build, a missing or wrongly pinned mip-heuristics source, a missing patched binary, a missing vanilla binary, a patched or wrong-version vanilla binary, a missing MIPLIB directory, and an instance not in it each stop with a clear message.
- `Resume`: a zero budget launches nothing; a resume with another time limit, another vanilla binary or a modified staged patched binary is refused; every invocation is recorded in the manifest.
- `RunFailure`: a run whose harness exits 0 but leaves no log (a `.log.err` instead) is reported as FAILED, and the driver exits 1.
- `Lock`: a run waits while another holds the lock; after the driver is killed with SIGKILL, its orphaned harness keeps the lock and a rerun waits for it rather than starting the same instance again.
- `Scoring`: a hand-made results tree of fake HiGHS logs scored by `report`. It includes a no-solution case, an opposite-sign case, a killed run, a log with neither a Solving report nor a kill marker, a time-limit stop reported just under the limit, a proof after the limit, and incumbents inside and outside the feasibility grace. Three cases score differently under the script's formula and the paper's: \|z\| and \|z*\| below 1, z* = 0 with z = 0.3, and an incumbent better than z*. A fourth, a near-zero incumbent against z* = 0, exercises the script's rounding; the paper's own rule for values below 1e-6 gives the same 0. Per-run integrals, feasibility, opt. found, opt. proven and scored times, the harness's headline SGMs, and the Stage 0 table match values worked out by hand.
- `EndToEnd`: both arms on two of HiGHS's bundled models (`flugpl`, `egout`) at a 5 s limit into a temporary tree, then `report`. It is reported as skipped where no unpatched HiGHS 1.15.1 is at `$VANILLA_HIGHS` or `/usr/local/bin/highs`.

No test solves a MIPLIB instance.

## Functionality check

`instances_functional.txt` lists 8 MIPFEAS instances that both arms solved to proven optimality within seconds in mip-heuristics' 600 s run; results must match the reference objectives. Not a benchmark: machine load does not matter, and its times and integrals are not a baseline. It passes when:

- every run completes, with no `.log.err`;
- every `.opts` and log has `threads = 1`, and the patch marker appears in every patched log and no vanilla log;
- every run is feasible, opt. found and opt. proven, with its primal bound at the reference objective (check `stage0_runs.csv`);
- `report` parses all 16 runs, prints both rows, and writes the CSV;
- the manifest has the fields listed under "What `run` does";
- a second `run` launches nothing and changes no file except `_harness/manifest.json`, which gains one invocation; `run --dry-run` reports `pending 0/8`.

One instance, `ex9`, is solved by presolve, so its log has no branch-and-bound "Thread count" line; `Set option threads to 1` is still there.

## How #3's acceptance is met

#3 asks that the harness reproduce a known vanilla-HiGHS primal integral. No benchmark is run for this. Two checks replace it:

- The `Scoring` test runs `report` on a hand-made results tree. The per-run integrals, the harness's headline SGMs and the Stage 0 table match values worked out by hand from the benchmark script's formula, including no-solution, opposite-sign and killed runs.
- `report` on mip-heuristics' own results tree (next section) reproduces that project's published headline exactly.

Together they show that `stage0.py` runs the harness's scoring unchanged, and that the scoring gives the published numbers from real logs.

## The mip-heuristics headline as an extra reference

mip-heuristics' published result is a 600 s run of the same two arms with HiGHS's default thread count (16 workers), not `threads=1`. It is useful context but not a Stage 0 baseline. Its results tree is not published and must not be committed here. Where a checkout has it, score it with the same command:

```bash
bench/stage0.py report --output <mip-heuristics checkout>/bench/results/mipfeas --csv /tmp/mh16.csv
```

A tree that `run` did not create has no manifest, so its time limit defaults to 600 s, and the per-run CSV is written only where `--csv` says. On the tree behind mip-heuristics' README (pin `abfd338`), this gives:

| arm | PI SGM | feasible | opt. found | opt. proven | time SGM [s] | wins |
|---|---|---|---|---|---|---|
| all | 0.0484 | 214 | 114 | 98 | 204.3 | 49 |
| vanilla | 0.0637 | 211 | 114 | 101 | 204.5 | 36 |

PI, feasible and wins match that README's full-set row (PI 0.0484 and 0.0637, feasible 214 and 211, wins 49 and 36). Its README reports no opt. found, opt. proven or time columns. Four runs in the tree were killed by the harness (three patched, one vanilla) and count at 600 s in the time SGM.
