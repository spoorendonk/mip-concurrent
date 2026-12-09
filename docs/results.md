# Results

The race against stock HiGHS and against SCIP's concurrent solve at equal
threads, on the 25 `mipfeas` instances with the largest primal integral of
stock HiGHS in mip-heuristics' 600 s run.

- **Setup:** 600 s, seed 0, 16 threads on an AMD Ryzen 9 3950X (16 cores,
  pinned one CPU per core, turbo on) with an NVIDIA GeForce RTX 5070 Ti; the
  race's first 16 portfolio entries (HiGHS v1.16.1 with mip-heuristics'
  heuristics and this repository's patch, built with CUDA, so its first seat
  also ran mip-heuristics' GPU feasibility-jump race) against stock HiGHS
  v1.16.1 with `threads = 16`, its parallel tree search, and against SCIP
  10.1.0's concurrent solve, 16 solvers on 16 threads with SoPlex 8.1.0 as
  its LP solver and its defaults otherwise. Neither HiGHS nor SCIP uses a GPU.
- **SCIP:** its default deterministic mode, run through a small driver over
  SCIP's library that times each new best solution any of its solvers finds
  (SCIP itself reports them only at its synchronisation rounds), and scored
  on the solutions it returned: its concurrent solve returns the winning
  solver's, so a better solution another solver found and SCIP did not return
  does not count.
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

Race PI / arm PI: the geometric mean over the instances of the race's primal integral divided by the arm's, each shifted by 0.001, with its 95% confidence interval; below 1 the race is better, and an interval that excludes 1 means the difference holds. Runs killed for not returning, scored on what they had found: Stock HiGHS 1, SCIP concurrent 1.
<!-- results:end -->

A tie is an instance where neither found a solution. The list was picked for
HiGHS's poor showing, so the ratio over HiGHS leans towards the race; the
list was not picked on SCIP, and neither ratio says anything about `mipfeas`
as a whole.

<!-- per-instance:start -->
| Instance | Primal integral: race | Stock HiGHS | SCIP concurrent | First solution [s]: race | Stock HiGHS | SCIP concurrent |
|---|---|---|---|---|---|---|
| `app1-2` | 0.920 | 2.000 | 0.202 | 164.3 | - | 11.9 |
| `bnatt400` | 0.400 | 0.232 | 0.429 | 119.9 | 69.5 | 128.7 |
| `cryptanalysiskb128n5obj16` | 0.853 | 2.000 | 2.000 | 255.9 | - | - |
| `fhnw-binpack4-48` | 0.007 | 2.000 | 2.000 | 2.0 | - | - |
| `germanrr` | 0.036 | 0.194 | 2.000 | 5.2 | 55.2 | - |
| `gfd-schedulen180f7d50m30k18` | 2.000 | 2.000 | 2.000 | - | - | - |
| `momentum1` | 0.050 | 2.000 | 0.105 | 14.8 | - | 4.8 |
| `neos-1354092` | 2.000 | 2.000 | 2.000 | - | - | - |
| `neos-2746589-doon` | 0.054 | 1.178 | 2.000 | 15.5 | 350.6 | - |
| `neos-3024952-loue` | 0.073 | 0.252 | 0.721 | 0.1 | 75.3 | 154.1 |
| `neos-3656078-kumeu` | 0.031 | 2.000 | 2.000 | 2.5 | - | - |
| `neos-4532248-waihi` | 0.109 | 0.206 | 2.000 | 2.4 | 42.4 | - |
| `neos-5104907-jarama` | 2.000 | 2.000 | 2.000 | - | - | - |
| `ns1644855` | 0.651 | 2.000 | 0.697 | 0.2 | - | 78.5 |
| `ns1760995` | 0.166 | 2.000 | 2.000 | 1.7 | - | - |
| `ns1952667` | 2.000 | 2.000 | 2.000 | - | - | - |
| `peg-solitaire-a3` | 2.000 | 2.000 | 2.000 | - | - | - |
| `physiciansched3-3` | 1.350 | 2.000 | 2.000 | 403.9 | - | - |
| `radiationm40-10-02` | 0.378 | 2.000 | 0.346 | 2.9 | - | 3.8 |
| `rail01` | 2.000 | 1.976 | 2.000 | - | 592.7 | - |
| `rail02` | 2.000 | 2.000 | 2.000 | - | - | - |
| `square41` | 0.642 | 2.000 | 1.093 | 5.1 | - | 148.7 |
| `square47` | 0.745 | 2.000 | 1.483 | 7.9 | - | 342.4 |
| `supportcase19` | 2.000 | 2.000 | 2.000 | - | - | - |
| `supportcase22` | 2.000 | 2.000 | 2.000 | - | - | - |
<!-- per-instance:end -->

## Known issues

- Equal threads are not equal busy threads: HiGHS's parallel tree search kept
  far fewer of its 16 threads busy than the race, SCIP's concurrent solve
  nearly as many (the table's busy threads column), so each ratio includes the CPU
  each side used.
- The race had a GPU and neither HiGHS nor SCIP did, so each ratio includes
  the GPU too.
- SCIP's LP solver is SoPlex, the others' HiGHS's own.
- SCIP's incumbent times are generous to it: they are those of whichever
  solver found the solution, which its deterministic mode does not report
  until a synchronisation round; and where the solution SCIP returned was
  never timed, as it was found after a better one another solver kept, it
  is dated at the earliest time it can have been found.
- The runs had turbo on, against the benchmark protocol's turbo off.
- HiGHS's runs were made a day or two before the race's, and SCIP's a day
  after, not interleaved with them; a few of the earlier runs, rerun after
  each later set, took about as long as the first time.

## Reproduce

```bash
# The hard run: both arms, 25 instances, in five chunks of five (about 1 h 40 min each).
bench/stages.py run --suite hard25 --pin --instances <chunk> --output <tree>
# SCIP's arm into the same tree (bench/README.md builds SCIP and its driver).
bench/stages.py run --suite hard25 --pin --arms scip --scip <driver> --instances <chunk> --output <tree>
# Its report, which writes the per-run rows <tree>/runs.csv.
bench/stages.py report --suite hard25 --output <tree>
# Append them to the committed extract under a name of their own (it keeps earlier runs).
bench/results_pages.py --add <tree>/runs.csv --run <name>
# The tables on this page and the README, from the run results_pages.py's RUN names.
bench/results_pages.py
```

The benchmark harness, its settings and the list's selection rule:
[`bench/README.md`](https://github.com/spoorendonk/mip-concurrent/blob/main/bench/README.md).
