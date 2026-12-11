# Results

The race against stock HiGHS, SCIP's concurrent solve and NVIDIA cuOpt at
equal threads, on the 25 `mipfeas` instances with the largest primal
integral of stock HiGHS in mip-heuristics' 600 s run.

- **Setup:** 600 s, seed 0, 16 threads on an AMD Ryzen 9 3950X (16 cores,
  pinned one CPU per core, turbo on) with an NVIDIA GeForce RTX 5070 Ti; the
  race's first 16 portfolio entries (HiGHS v1.16.1 with mip-heuristics'
  heuristics and this repository's patch, built with CUDA, so its first seat
  also ran mip-heuristics' GPU feasibility-jump race) against stock HiGHS
  v1.16.1 with `threads = 16`, its parallel tree search, and against SCIP
  10.1.0's concurrent solve, 16 solvers on 16 threads with SoPlex 8.1.0 as
  its LP solver and its defaults otherwise, and against cuOpt 26.10.1's MIP
  solver (GPU heuristics beside a CPU branch-and-bound) at 16 CPU threads
  and the same GPU, on the same 16 CPUs. Neither HiGHS nor SCIP uses a GPU.
- **SCIP:** its default deterministic mode, run through a small driver over
  SCIP's library that times each new best solution any of its solvers finds
  (SCIP itself reports them only at its synchronisation rounds), and scored
  on the solutions it returned: its concurrent solve returns the winning
  solver's, so a better solution another solver found and SCIP did not return
  does not count.
- **cuOpt:** the release's `cuopt_cli` with its defaults but the threads,
  limit and seed, so in its opportunistic (not deterministic) mode; its
  incumbents are the new solutions its log reports, from its heuristics
  (GPU ones included) and its tree search, each timed on its solver clock.
- **Metric:** the primal integral of each run over its first 600 s, as
  `mipfeas` defines it (see [Problem](index.md#problem)); each ratio is the
  race's over the other solver's, paired by instance: the geometric mean of
  the per-instance ratios, each integral shifted by 0.001, with a 95%
  confidence interval (below 1: the race ahead). A run that returned more
  than 1 s after 600 s is read as it stood at 600 s.
- **Columns:** PI SGM, the shifted geometric mean of the primal integrals
  (shift 0.001); feasible, the runs with a solution by 600 s; optimal, the
  runs whose solution at 600 s reached `mipfeas`'s reference objective and
  those that proved optimality by then; first solution, the shifted
  geometric mean of the time to the first solution over the feasible runs
  (shift 1 s); gap SGM, that of the primal gap at 600 s (shift 0.001); busy
  threads, the median over the instances of each run's CPU time over its
  wall time. The last two columns pair the race with the row's solver; the
  better / tied / worse counts are the instances where the race's integral
  is lower, equal or higher.

<!-- results:start -->
| Arm | PI SGM | Feasible | Optimal: found / proven | First solution [s] | Gap SGM | Busy threads | Race PI / arm PI [95% CI] | Race better / tied / worse |
|---|---|---|---|---|---|---|---|---|
| The race | 0.4339 | 16 | 4 / 4 | 10.5 | 0.1031 | 15.8 | - | - |
| Stock HiGHS | 1.3754 | 6 | 4 / 2 | 117.3 | 0.3668 | 2.9 | 0.316 [0.168, 0.596] | 15 / 8 / 2 |
| SCIP concurrent | 1.2626 | 8 | 2 / 2 | 47.3 | 0.6946 | 14.1 | 0.344 [0.168, 0.705] | 14 / 9 / 2 |
| cuOpt | 0.0701 | 23 | 8 / 7 | 4.7 | 0.0156 | 13.8 | 6.119 [2.845, 13.158] | 3 / 2 / 20 |

Race PI / arm PI: the geometric mean over the instances of the race's primal integral divided by the arm's, each shifted by 0.001, with its 95% confidence interval; below 1 the race is better, and an interval that excludes 1 means the difference holds. Runs killed for not returning, scored on what they had found: Stock HiGHS 1, SCIP concurrent 1.
<!-- results:end -->

A tie is an instance where neither found a solution. cuOpt is ahead of the
race on this list, which says nothing about how they compare elsewhere. The
list was picked for HiGHS's poor showing, so the ratio over HiGHS leans
towards the race; it was not picked on SCIP or cuOpt, and no ratio says
anything about `mipfeas` as a whole.

<!-- per-instance:start -->
| Instance | Primal integral: race | Stock HiGHS | SCIP concurrent | cuOpt | First solution [s]: race | Stock HiGHS | SCIP concurrent | cuOpt |
|---|---|---|---|---|---|---|---|---|
| `app1-2` | 0.920 | 2.000 | 0.202 | 0.005 | 164.3 | - | 11.9 | 1.5 |
| `bnatt400` | 0.400 | 0.232 | 0.429 | 0.006 | 119.9 | 69.5 | 128.7 | 1.7 |
| `cryptanalysiskb128n5obj16` | 0.853 | 2.000 | 2.000 | 0.037 | 255.9 | - | - | 11.1 |
| `fhnw-binpack4-48` | 0.007 | 2.000 | 2.000 | 0.001 | 2.0 | - | - | 0.2 |
| `germanrr` | 0.036 | 0.194 | 2.000 | 0.043 | 5.2 | 55.2 | - | 1.6 |
| `gfd-schedulen180f7d50m30k18` | 2.000 | 2.000 | 2.000 | 0.182 | - | - | - | 54.6 |
| `momentum1` | 0.050 | 2.000 | 0.105 | 0.385 | 14.8 | - | 4.8 | 74.3 |
| `neos-1354092` | 2.000 | 2.000 | 2.000 | 0.172 | - | - | - | 2.6 |
| `neos-2746589-doon` | 0.054 | 1.178 | 2.000 | 0.038 | 15.5 | 350.6 | - | 4.9 |
| `neos-3024952-loue` | 0.073 | 0.252 | 0.721 | 0.390 | 0.1 | 75.3 | 154.1 | 0.0 |
| `neos-3656078-kumeu` | 0.031 | 2.000 | 2.000 | 0.017 | 2.5 | - | - | 0.5 |
| `neos-4532248-waihi` | 0.109 | 0.206 | 2.000 | 0.003 | 2.4 | 42.4 | - | 0.8 |
| `neos-5104907-jarama` | 2.000 | 2.000 | 2.000 | 0.141 | - | - | - | 23.2 |
| `ns1644855` | 0.651 | 2.000 | 0.697 | 0.094 | 0.2 | - | 78.5 | 1.0 |
| `ns1760995` | 0.166 | 2.000 | 2.000 | 0.035 | 1.7 | - | - | 0.3 |
| `ns1952667` | 2.000 | 2.000 | 2.000 | 0.424 | - | - | - | 127.2 |
| `peg-solitaire-a3` | 2.000 | 2.000 | 2.000 | 2.000 | - | - | - | - |
| `physiciansched3-3` | 1.350 | 2.000 | 2.000 | 0.164 | 403.9 | - | - | 9.3 |
| `radiationm40-10-02` | 0.378 | 2.000 | 0.346 | 0.002 | 2.9 | - | 3.8 | 0.4 |
| `rail01` | 2.000 | 1.976 | 2.000 | 2.000 | - | 592.7 | - | - |
| `rail02` | 2.000 | 2.000 | 2.000 | 0.664 | - | - | - | 16.1 |
| `square41` | 0.642 | 2.000 | 1.093 | 0.150 | 5.1 | - | 148.7 | 1.9 |
| `square47` | 0.745 | 2.000 | 1.483 | 0.154 | 7.9 | - | 342.4 | 4.0 |
| `supportcase19` | 2.000 | 2.000 | 2.000 | 0.015 | - | - | - | 4.5 |
| `supportcase22` | 2.000 | 2.000 | 2.000 | 0.123 | - | - | - | 28.9 |
<!-- per-instance:end -->

## Known issues

- Equal threads are not equal busy threads: HiGHS's parallel tree search kept
  far fewer of its 16 threads busy than the race, SCIP's concurrent solve and
  cuOpt nearly as many (the table's busy threads column), so each ratio
  includes the CPU each side used.
- The race and cuOpt had a GPU and neither HiGHS nor SCIP did, so each ratio
  includes the GPU too. How much the race and cuOpt used it was not
  measured.
- SCIP's LP solver is SoPlex, the others' HiGHS's own.
- SCIP's incumbent times are generous to it: they are those of whichever
  solver found the solution, which its deterministic mode does not report
  until a synchronisation round; and where the solution SCIP returned was
  never timed, as it was found after a better one another solver kept, it
  is dated at the earliest time it can have been found.
- The runs had turbo on, against the benchmark protocol's turbo off.
- HiGHS's runs were made a day or two before the race's, and SCIP's a day
  after, not interleaved with them; a few of the earlier runs, rerun after
  each later set, took about as long as the first time. cuOpt's runs were
  made later still, as a set of their own.
- cuOpt's incumbent times are generous to it: they are on its own solver
  clock, which starts once its start-up is done, a few seconds after its
  model read ends (by its logs and the times its files were written), while
  the race's, HiGHS's and SCIP's clocks start when the model is read. On
  their clock cuOpt's primal integrals are somewhat higher and its lead
  smaller; it stays well ahead.
- cuOpt's log prints objectives to 7 significant digits, so its objectives
  are known to about 5e-7, relative, and one that close to the reference
  objective counts as optimal found.

## Reproduce

```bash
# The hard run: both arms, 25 instances, in five chunks of five (about 1 h 40 min each).
bench/stages.py run --suite hard25 --pin --instances <chunk> --output <tree>
# SCIP's arm into the same tree (bench/README.md builds SCIP and its driver).
bench/stages.py run --suite hard25 --pin --arms scip --scip <driver> --instances <chunk> --output <tree>
# cuOpt's arm, one solve at a time (cuopt_cli from the libcuopt-cu13 wheel), each into <run>/<instance>/seed0/.
/usr/bin/time -v -o <run>/<instance>/seed0/time taskset -c 0-15 cuopt_cli --num-cpu-threads 16 \
  --time-limit 600 --random-seed 0 --log-file <run>/<instance>/seed0/cuopt.log --log-to-console false <instance>.mps.gz
# Into the tree, as its cuopt arm.
bench/stages.py import-cuopt <run> --output <tree>
# Its report, which writes the per-run rows <tree>/runs.csv.
bench/stages.py report --suite hard25 --output <tree>
# Append them to the committed extract under a name of their own (it keeps earlier runs).
bench/results_pages.py --add <tree>/runs.csv --run <name>
# The tables on this page and the README, from the run results_pages.py's RUN names for each arm.
bench/results_pages.py
```

The benchmark harness, its settings and the list's selection rule:
[`bench/README.md`](https://github.com/spoorendonk/mip-concurrent/blob/main/bench/README.md).
