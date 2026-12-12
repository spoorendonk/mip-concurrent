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
  (GPU ones included) and its tree search. It has two rows, two readings of
  the same solves: cuOpt, at the times the log prints, and cuOpt, common
  clock, with them moved onto the other solvers' clock, but for those printed
  during its start-up (see [Known issues](#known-issues)).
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
| cuOpt, common clock | 0.0795 | 23 | 8 / 7 | 6.1 | 0.0156 | 13.8 | 5.402 [2.624, 11.120] | 3 / 2 / 20 |

Race PI / arm PI: the geometric mean over the instances of the race's primal integral divided by the arm's, each shifted by 0.001, with its 95% confidence interval; below 1 the race is better, and an interval that excludes 1 means the difference holds. Runs killed for not returning, scored on what they had found: Stock HiGHS 1, SCIP concurrent 1.
<!-- results:end -->

A tie is an instance where neither found a solution. cuOpt is ahead of the
race on this list, which says nothing about how they compare elsewhere. The
list was picked for HiGHS's poor showing, so the ratio over HiGHS leans
towards the race; it was not picked on SCIP or cuOpt, and no ratio says
anything about `mipfeas` as a whole.

<!-- per-instance:start -->
| Instance | Primal integral: race | Stock HiGHS | SCIP concurrent | cuOpt | cuOpt, common clock | First solution [s]: race | Stock HiGHS | SCIP concurrent | cuOpt | cuOpt, common clock |
|---|---|---|---|---|---|---|---|---|---|---|
| `app1-2` | 0.920 | 2.000 | 0.202 | 0.005 | 0.010 | 164.3 | - | 11.9 | 1.5 | 3.0 |
| `bnatt400` | 0.400 | 0.232 | 0.429 | 0.006 | 0.011 | 119.9 | 69.5 | 128.7 | 1.7 | 3.2 |
| `cryptanalysiskb128n5obj16` | 0.853 | 2.000 | 2.000 | 0.037 | 0.041 | 255.9 | - | - | 11.1 | 12.4 |
| `fhnw-binpack4-48` | 0.007 | 2.000 | 2.000 | 0.001 | 0.001 | 2.0 | - | - | 0.2 | 0.2 |
| `germanrr` | 0.036 | 0.194 | 2.000 | 0.043 | 0.048 | 5.2 | 55.2 | - | 1.6 | 3.1 |
| `gfd-schedulen180f7d50m30k18` | 2.000 | 2.000 | 2.000 | 0.182 | 0.187 | - | - | - | 54.6 | 56.1 |
| `momentum1` | 0.050 | 2.000 | 0.105 | 0.385 | 0.389 | 14.8 | - | 4.8 | 74.3 | 75.6 |
| `neos-1354092` | 2.000 | 2.000 | 2.000 | 0.172 | 0.176 | - | - | - | 2.6 | 3.9 |
| `neos-2746589-doon` | 0.054 | 1.178 | 2.000 | 0.038 | 0.044 | 15.5 | 350.6 | - | 4.9 | 6.8 |
| `neos-3024952-loue` | 0.073 | 0.252 | 0.721 | 0.390 | 0.391 | 0.1 | 75.3 | 154.1 | 0.0 | 0.0 |
| `neos-3656078-kumeu` | 0.031 | 2.000 | 2.000 | 0.017 | 0.022 | 2.5 | - | - | 0.5 | 1.9 |
| `neos-4532248-waihi` | 0.109 | 0.206 | 2.000 | 0.003 | 0.005 | 2.4 | 42.4 | - | 0.8 | 1.0 |
| `neos-5104907-jarama` | 2.000 | 2.000 | 2.000 | 0.141 | 0.148 | - | - | - | 23.2 | 25.3 |
| `ns1644855` | 0.651 | 2.000 | 0.697 | 0.094 | 0.096 | 0.2 | - | 78.5 | 1.0 | 1.0 |
| `ns1760995` | 0.166 | 2.000 | 2.000 | 0.035 | 0.036 | 1.7 | - | - | 0.3 | 0.3 |
| `ns1952667` | 2.000 | 2.000 | 2.000 | 0.424 | 0.431 | - | - | - | 127.2 | 129.2 |
| `peg-solitaire-a3` | 2.000 | 2.000 | 2.000 | 2.000 | 2.000 | - | - | - | - | - |
| `physiciansched3-3` | 1.350 | 2.000 | 2.000 | 0.164 | 0.169 | 403.9 | - | - | 9.3 | 10.8 |
| `radiationm40-10-02` | 0.378 | 2.000 | 0.346 | 0.002 | 0.002 | 2.9 | - | 3.8 | 0.4 | 0.4 |
| `rail01` | 2.000 | 1.976 | 2.000 | 2.000 | 2.000 | - | 592.7 | - | - | - |
| `rail02` | 2.000 | 2.000 | 2.000 | 0.664 | 0.668 | - | - | - | 16.1 | 17.6 |
| `square41` | 0.642 | 2.000 | 1.093 | 0.150 | 0.159 | 5.1 | - | 148.7 | 1.9 | 4.9 |
| `square47` | 0.745 | 2.000 | 1.483 | 0.154 | 0.170 | 7.9 | - | 342.4 | 4.0 | 8.8 |
| `supportcase19` | 2.000 | 2.000 | 2.000 | 0.015 | 0.022 | - | - | - | 4.5 | 6.7 |
| `supportcase22` | 2.000 | 2.000 | 2.000 | 0.123 | 0.128 | - | - | - | 28.9 | 30.4 |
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
- cuOpt's printed times are generous to it: they are on its own solver
  clock, which starts once its start-up is done, one to five seconds after
  its model read ends, while the race's, HiGHS's and SCIP's clocks start
  when the model is read. The common clock row adds that gap to each run's
  times, and reads the run at 600 s on that clock. The gap is not logged: it
  is worked out from the times the log file was created and last written and
  the read and solve times it prints, and is slightly too long, by what
  passes between cuOpt's last reading of its clock and its last line.
- A solution cuOpt prints before its version banner is on a third clock,
  which starts somewhere between the other two. The common clock row leaves
  it at its printed time, as if that clock started when the model is read:
  the reading most favourable to cuOpt.
- cuOpt's printed times are close to those of `mipfeas`'s own cuOpt 26.10
  traces, though not on the same clock: the median difference within a run is
  hundredths of a second on most instances and a few seconds at most, while
  single solutions can differ by more. So the cuOpt row is timed nearly as
  the benchmark times cuOpt, and the common clock row as the other solvers
  here are, but for the solutions of the point above.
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
# When its log files were created and last written, recorded where they were written (a copy is created anew).
find <run> -name cuopt.log -printf '%p birth=%B@ mtime=%T@\n' > <log-times>
# Into the tree, as its cuopt arm, and as cuopt-aligned on the common clock.
bench/stages.py import-cuopt <run> --output <tree> --log-times <log-times>
# Its report, which writes the per-run rows <tree>/runs.csv.
bench/stages.py report --suite hard25 --output <tree>
# Append them to the committed extract under a name of their own (it keeps earlier runs).
bench/results_pages.py --add <tree>/runs.csv --run <name>
# The tables on this page and the README, from the run results_pages.py's RUN names for each arm.
bench/results_pages.py
```

The benchmark harness, its settings and the list's selection rule:
[`bench/README.md`](https://github.com/spoorendonk/mip-concurrent/blob/main/bench/README.md).
