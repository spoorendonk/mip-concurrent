# mip-concurrent

<!-- docs:start -->
*Concurrent mixed-integer programming solver*

[![Docs](https://img.shields.io/badge/docs-spoorendonk.dk%2Fmip--concurrent-c2410c.svg)](https://spoorendonk.dk/mip-concurrent/)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](https://github.com/spoorendonk/mip-concurrent/blob/main/LICENSE)
[![DOI](https://zenodo.org/badge/DOI/10.5281/zenodo.25057945.svg)](https://doi.org/10.5281/zenodo.25057945)

Diversified [HiGHS](https://github.com/ERGO-Code/HiGHS) solvers race one mixed-integer program, exchange solutions and variable bounds through shared pools without a coordinator thread, and local-search and large-neighbourhood-search workers keep improving the pooled solutions. It follows *Race, Exchange, Improve* (Mexi and Rehfeldt, [arXiv:2609.05954](https://arxiv.org/abs/2609.05954)). Use it as a command-line solver, from Python or as a C++ library.

<!-- figure:start -->
<p align="center"><picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/figures/race-dark.svg">
  <img src="docs/figures/race-light.svg" alt="Sixteen horizontal lanes, one per worker, on a log time axis from 10 to 600 seconds: a thick band passes from lane to lane through 14 orange dots, held in turn by five HiGHS seats, two LocalMIP and two LNS workers; the three largest dots fall around 30 s, a HiGHS seat's first solution and the two LNS workers' (lns and lns-2) improvements on it, and the later dots are smaller, some only specks." width="640">
</picture></p>
<p align="center"><em>One race on <code>momentum1</code> (MIPLIB 2017), 16 threads for 600 s, a lane per worker, time on a log scale: an orange dot is a new best for the whole race, on the lane of the worker that found it, sized by how much it improved on the one before, and the thick band the lead. A HiGHS seat finds the first solution at 30 s, the two LNS workers (<code>lns</code> and <code>lns-2</code>) improve it by a tenth within seconds, and the lead then passes between HiGHS seats and LocalMIP workers in steps hundreds of times smaller.</em></p>
<!-- figure:end -->

## Problem

A mixed-integer program in HiGHS's form:

$$
\begin{aligned}
\min \quad & c^\top x \\
\text{s.t.} \quad
& L_i \le a_i^\top x \le U_i && \forall i \in \{1, \dots, m\} \\
& l_j \le x_j \le u_j && \forall j \in \{1, \dots, n\} \\
& x_j \in \mathbb{Z} && \forall j \in I
\end{aligned}
$$

- `x`: the values of the `n` columns; `c`: their objective coefficients; `a_i`: row `i` of the `m × n` matrix `A`; `L_i`, `U_i`: its row bounds; `l_j`, `u_j`: column bounds; `I`: the integer columns. Any bound may be infinite.

The race returns the best solution any worker found, the best dual bound any worker proved and their gap. It is scored by its primal integral $P = \frac{1}{T}\int_0^T \gamma(t)\,dt$, with $T$ the time limit and $\gamma(t)$ the primal gap of the race's incumbent at time $t$, as the `mipfeas` benchmark defines it: $\max\{0,\ (z - z^*) / \max(|z|, |z^*|, 1)\}$ against the reference objective $z^*$, 1 when the two have opposite signs, and 2 before the first incumbent. $P$ lies in $[0, 2]$; lower is better.

## Method

The race follows Mexi and Rehfeldt's design, with four more HiGHS seats taken from SCIP's concurrent solver. New here is HiGHS as the engine, patched to read and write the pools during its search.

1. **Race.** `--threads t` takes the first `t` entries of one priority list: eight HiGHS seats with diversified options, a LocalMIP and an LNS worker (the paper's ten), then SCIP's four further seats, more LNS and LocalMIP workers and reseeded copies. Each HiGHS seat but the first sees the rows in its own random order.
2. **Exchange solutions.** Every worker publishes the solutions it finds to one shared pool, checked against the original model. HiGHS polls it after every node, imports the best solution it did not find and takes the pool's best objective as its cutoff.
3. **Exchange bounds.** The HiGHS seats share globally valid variable bounds, mapped through each seat's presolve into the original model's columns. The strong dual reductions and symmetry handling, which keep only some optimal solutions, stay with one seat.
4. **Improve.** LocalMIP workers search all race long and restart from the pool's best when they stall; LNS workers fix part of a pooled solution and solve the rest as a sub-MIP below the pool's best.
5. **Stop.** The race ends when a worker proves the model optimal, infeasible or unbounded, when the pool's best and the best dual bound are within the gap, when every HiGHS seat has returned, or at the time limit.

Details, the portfolio and pseudocode: [Method](docs/method.md).

## Results

The race, stock HiGHS, SCIP's concurrent solve and NVIDIA cuOpt at equal threads:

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

Setup: the 25 `mipfeas` instances with the largest primal integral of stock HiGHS in mip-heuristics' 600 s run, 600 s, seed 0, 16 threads on an AMD Ryzen 9 3950X (16 cores, turbo on) with an NVIDIA GeForce RTX 5070 Ti: the race's first 16 entries, its first also running mip-heuristics' GPU feasibility-jump race, against HiGHS v1.16.1's parallel tree search and against SCIP 10.1.0's concurrent solve (16 solvers, SoPlex 8.1.0), neither of which uses a GPU, and against cuOpt 26.10.1, whose MIP solver runs GPU heuristics beside a CPU branch-and-bound, at 16 CPU threads and the same GPU.
cuOpt is well ahead of the race on this list. The list was picked for HiGHS's poor showing, so the ratio over HiGHS leans towards the race and says nothing about how the race and cuOpt compare elsewhere; [Results](docs/results.md) has the per-instance table and how to reproduce it.
Known issues: equal threads are not equal busy threads (the table's busy threads column), and HiGHS and SCIP had no GPU, so each ratio includes the CPU and GPU each side used. SCIP ran in its default deterministic mode through a small driver over its library that times each new best solution of its solvers, and is scored on the solutions it returned. cuOpt ran in its default opportunistic (not deterministic) mode, scored on the solutions its log reports. Its row has them at the times the log prints. After its start-up those are on a clock that starts only then, one to five seconds after the model read that starts the others' clocks, which favours cuOpt; the common clock row has the same solves with those times moved onto the others' clock. Solutions it prints during its start-up, on a clock whose start is not logged, keep their printed times in both rows: the reading most favourable to cuOpt.

## Usage

```bash
pip install git+https://github.com/spoorendonk/mip-concurrent    # the Python module; compiles HiGHS
```

In a clone, with `./build/mip-concurrent` built as in the [quick reference](docs/quickref.md), on one of HiGHS's bundled models:

```console
$ ./build/mip-concurrent build/_deps/highs-src/check/instances/flugpl.mps --threads 4 --mip-rel-gap 0
...
objective   1201500
...
gap         0%
...
exchange    on
...
```

```python
import mip_concurrent

result = mip_concurrent.solve("model.mps", time_limit=60, threads=10)
print(result.status, result.objective, result.gap, result.winner_seat)
```

`solve` also takes a [highspy](https://pypi.org/project/highspy/) `Highs` object: it writes the object's model to a temporary MPS file, every number at 17 significant digits, and races that file on mip-concurrent's own HiGHS, not the object's, leaving the object as it was.
When the race found a solution, `h.setSolution(n, range(n), result.solution)`, with `n = len(result.solution)`, hands it back to the object.

The C++ library races a HiGHS model in-process, through `mip_concurrent::solve` from `highs_api.h`: [C++ reference](docs/cpp.md).

More: [Quick reference](docs/quickref.md) · [Options](docs/options.md) · [Results](docs/results.md) · [Method](docs/method.md) · [C++ reference](docs/cpp.md).

## Citing

Cite the paper for the design and this repository for the code. GitHub's *Cite this repository* reads [`CITATION.cff`](https://github.com/spoorendonk/mip-concurrent/blob/main/CITATION.cff).

```bibtex
@misc{mexi2026race,
  title         = {Race, Exchange, Improve: Finding high-quality {MIP} solutions quickly},
  author        = {Mexi, Gioni and Rehfeldt, Daniel},
  year          = {2026},
  eprint        = {2609.05954},
  archivePrefix = {arXiv},
  primaryClass  = {math.OC},
  url           = {https://arxiv.org/abs/2609.05954}
}
```

```bibtex
@software{spoorendonk2026mipconcurrent,
  title     = {mip-concurrent: a concurrent mixed-integer programming solver},
  author    = {Spoorendonk, Simon},
  year      = {2026},
  version   = {0.1.2},
  publisher = {Zenodo},
  doi       = {10.5281/zenodo.25057945},
  url       = {https://doi.org/10.5281/zenodo.25057945}
}
```

The heuristics are mip-heuristics' ([spoorendonk/mip-heuristics](https://github.com/spoorendonk/mip-heuristics)); the `mipfeas` benchmark and its metric are Bussieck and Dirkse's ([*Expanding the Focus*](https://www.gams.com/blog/2026/03/expanding-the-focus-introducing-the-mipfeas-benchmark/), GAMS, 2026).

## License

MIT. See [LICENSE](https://github.com/spoorendonk/mip-concurrent/blob/main/LICENSE).
