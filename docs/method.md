# Method

The race follows *Race, Exchange, Improve* (Mexi and Rehfeldt,
[arXiv:2609.05954](https://arxiv.org/abs/2609.05954)); four further HiGHS
seats and several details come from SCIP's concurrent solver. Every exchanged object
(solution, objective, bound) lives in the original model's space; each HiGHS
seat maps it through its own presolve. There is no coordinator thread: each
worker reads and writes the pools itself. The algorithms show each
component's core and leave out guards, tolerances and caps, which are in the
source.

| Feature | Default | Options |
|---|---|---|
| [Portfolio](#portfolio) | the built-in 24 entries, one per thread | `--threads`, `--config`, `--seed`, `--seat-threads` |
| Row permutation per HiGHS seat | on | `--no-permute-rows` |
| [Solution exchange](#solution-exchange) | on | `--no-solution-exchange`, `--import-tries`, `--repair-imports` |
| [Bound exchange](#bound-exchange) | on, every column | `--no-bound-sharing`, `--integer-bounds-only`, `--bound-import-any` |
| Dual reductions confined to one seat | the strong ones | `--confine-dual-reductions`, `--dual-worker-import-only` |
| Local search inside the seats | at roots, every 20 levels in some seats | `--no-seat-local-search`, `--no-local-mip-violation-patience` |
| Depth-first seats | off | `--dfs-seats` |
| [Heuristic workers](#heuristic-workers) | LocalMIP entries | `--no-heuristics`, `--early-fj`, `--crossover-restarts`, `--local-mip-restart`, `--local-mip-restart-weights`, `--no-heuristic-presolve` |
| [LNS workers](#lns-workers) | mutation and crossover | `--lns-time-limit`, `--lns-min-improve`, `--lns-live-cutoff`, `--lns-extended-operators`, `--no-lns-pool-bounds`, `--no-lns-least-violated-start` |
| Root LP race | off | `--root-lp-race`, `--root-lp-race-min-nonzeros` |
| Memory guard | the memory available at the start | `--memory-limit` |

Every option, its default and its exact meaning: [Options](options.md).

## Portfolio

A seat is a worker kind (HiGHS, LNS, LocalMIP or FJ), for a HiGHS seat an
option set, and a seed offset. `--threads t` takes the first `t` of the
portfolio's `S` seats; more threads cycle through them again.

- **Seeds.** A worker's seed is `--seed` + its seat's offset + one stride per
  completed cycle (the larger of `S` and the largest offset + 1), wrapped to
  $[0, 2^{31})$: a cycled copy differs from its seat by the seed alone.
- **Row order.** The HiGHS seat of worker `i` sees the rows in an order drawn
  from seed `i`, as SCIP's concurrent solver does; worker 0 keeps the model's
  order. The columns keep theirs, so a solution needs no mapping.
  `--no-permute-rows` keeps the model's order for every seat.
- **Imports.** Whenever the pool changes, a HiGHS seat is offered every pooled
  solution that beats its incumbent, best first, until it imports one, as the
  paper and SCIP's sync heuristic try them (`--import-tries n` caps it).
- **Local search in the tree.** As SCIP's concurrent seats do, every HiGHS seat
  runs FJ and LocalMIP (mip-heuristics') at each root, a restart's included;
  the feasibility and periodic seats also at every node whose depth is a
  multiple of 20 (`mip_local_search_freq`). The mip-heuristics presolve chain
  (FJ, FPR, LocalMIP before the root) runs in the default and feasibility seats
  and their copies.
- **Memory guard.** SCIP caps a concurrent solve's threads by its estimate of
  the LP solver's memory (`externmemestim` = max(1, 8.5e-4 rows + 7.6e-4
  columns + 3.5e-5 nonzeros) MB), four of them per copy; the race drops
  trailing entries until one estimate per thread fits `--memory-limit`
  (default: the memory available at the start), keeping at least one.

The built-in list has 24 entries, so `--threads 10`, `16` and `24` each race a
sensible portfolio. HiGHS has no emphasis settings and fixes its node and child
selection, so each seat is rebuilt from the switches HiGHS v1.16.1 has.

| # | entry | runs | source |
|---|---|---|---|
| 1 | `default` | HiGHS's defaults, chain on | paper: default; SCIP config 0 |
| 2 | `light-separation` | no cut separation below the root; presolve without sparsify, probing and enumeration; no restart | paper: no separation, fast presolve; SCIP config 4 |
| 3 | `feasibility` | `mip_heuristic_effort = 0.2`, no cut separation below the root, no strong branching, FJ and LocalMIP every 20 levels, chain on | paper: feasibility emphasis; SCIP config 2 |
| 4 | `feasibility-2` | `feasibility`, another seed | paper: second feasibility emphasis; SCIP config 3 |
| 5 | `no-presolve` | `presolve = off` | paper: no presolve; SCIP config 7 |
| 6 | `periodic-fj` | defaults, FJ alone every 20 levels | paper: periodic feasibility jump |
| 7 | `periodic-ls` | defaults, LocalMIP alone every 20 levels | paper: periodic local search |
| 8 | `heuristic-heavy` | `mip_heuristic_effort = 0.5`, ZI round and shifting on | paper: DFS with aggressive restarts and heuristics, without the DFS |
| 9 | `local-mip` | LocalMIP worker | paper: ReXiLS, perpetual local search |
| 10 | `lns` | LNS worker | paper: ReXiLNS, in place of the SAT-like DFS seat |
| 11 | `fast-branching` | no strong branching, no symmetry detection | paper: SAT-like DFS without LP; SCIP configs 5, 8 |
| 12 | `default-2` | defaults, another seed, chain off | SCIP config 1 |
| 13 | `lns-improver` | `mip_heuristic_effort = 0.25`, no cut separation below the root | SCIP config 6 |
| 14 | `heavy-separation` | `mip_pscost_minreliable = 16`, cuts kept twice as long, twice the pool's soft limit | SCIP config 9 |
| 15 | `lns-2` | LNS worker | more LNS |
| 16 | `local-mip-2` | LocalMIP worker | more ReXiLS |
| 17-23 | `default-3`, `feasibility-3`, `no-presolve-2`, `light-separation-2`, `periodic-fj-2`, `periodic-ls-2`, `heuristic-heavy-2` | copies of entries 1, 3, 5, 2, 6, 7, 8 | new seeds and row orders |
| 24 | `lns-3` | LNS worker | more LNS |

Departures from the paper and SCIP:
- HiGHS cannot run the paper's SAT-like LP-free depth-first seat; the LNS worker
  takes its place at 10 threads, and `fast-branching` approximates it.
- There is no FJ thread; the periodic-FJ seat covers FJ.
- SCIP's cut-round counts in configs 6 and 9 have no HiGHS counterpart; the
  nearest HiGHS switches stand in.

[`src/highs_portfolio.h`](https://github.com/spoorendonk/mip-concurrent/blob/main/src/highs_portfolio.h)
holds the list as a portfolio file, with each entry's reasoning.

### Portfolio files

`--config` reads HiGHS options-file lines (`name = value`, `#` comments), with
`[seat]` headers starting seats. Seats in the file replace the built-in list;
options before the first header are shared by its HiGHS seats. A file without
headers overrides every built-in HiGHS seat. Keys of the portfolio's own, at
most once per seat:

| key | values | default |
|---|---|---|
| `seed` | 0 to 2^20 − 1, the seat's offset | its index |
| `worker` | `highs`, `lns`, `local-mip`, `fj` | `highs` |
| `tree_local_search` | `both`, `fj`, `local-mip` (a `highs` seat, below the root) | `both` |
| `like` | an earlier seat, as the first line: start from its settings | — |

The race sets `threads`, `parallel`, `random_seed`, `time_limit`, logging and
the gaps itself, and refuses them in a file, as it refuses options that change
what a result means (`objective_bound`, `solve_relaxation`,
`user_objective_scale`, `user_bound_scale`), the model HiGHS solves
(`infinite_cost`, `infinite_bound`, `small_matrix_value`, `large_matrix_value`,
`presolve_fm_obj_reformulation`) or make HiGHS write a file.

## Solution exchange

One pool holds the best solutions in the original model's columns. Its
version and best objective are atomics, so a worker whose pool has not changed
pays one atomic load per poll.

```{pcode}
\begin{algorithm}
\caption{A HiGHS seat's poll, after every node}
\begin{algorithmic}
\Procedure{Poll}{seat $s$, pool $\mathcal{P}$}
  \If{the version of $\mathcal{P}$ is the one $s$ last saw}
    \State \Return
  \EndIf
  \State $z^* \gets$ the best objective in $\mathcal{P}$; take $z^*$ as the cutoff of $s$
  \For{$x \in \mathcal{P}$ better than the incumbent of $s$, not found by $s$, best first}
    \If{$x$, mapped through the presolve of $s$, is feasible there}
      \State install $x$ as the incumbent of $s$; \textbf{break}
    \EndIf
  \EndFor
\EndProcedure
\end{algorithmic}
\end{algorithm}
```

- A HiGHS seat publishes every incumbent it finds, a heuristic or LNS worker
  each solution that beats the pool's best; the pool checks each against the
  original model and keeps the best few, not only a new best.
- HiGHS, patched, polls the pool after every node: it imports the best solution
  it did not find and applies the pool's best objective as a cutoff. A poll that
  finds the pool unchanged costs one atomic load.
- A worker that ends infeasible after importing a solution has proved that
  solution optimal, as in SCIP's concurrent mode.
- Proofs and dual bounds count only from workers at the race's feasibility
  tolerance, the loosest any seat runs with.
- `--no-solution-exchange` is the paper's ablation: every worker still
  publishes, but none reads the pool; each LNS entry becomes a default seat.

## Bound exchange

The HiGHS seats share globally valid variable bounds through a bound pool over
the original columns: 32 shards of contiguous columns, each with a lock and a
version, behind one global version counter.

```{pcode}
\begin{algorithm}
\caption{Bound exchange of a HiGHS seat}
\begin{algorithmic}
\Procedure{Export}{seat $s$, tightened columns $J$}
  \If{$\mathcal{P}$ has refused a solution of $s$}
    \State \Return
  \EndIf
  \For{$j \in J$ that presolve kept, $x_j = d\,z + c$}
    \State map the bounds of $z$ to $x_j$ (swap if $d < 0$, round inward if integral)
    \State tighten $[l_j, u_j]$ in the shard of $j$ under its lock; bump the versions
  \EndFor
\EndProcedure
\Procedure{Import}{seat $s$}
  \If{the global version is the one $s$ last saw}
    \State \Return
  \EndIf
  \For{each shard whose version changed, each column $j$ in it}
    \If{the pooled bound moves the sign of $x_j$ or tightens bound $b$ by more than $0.05 \max(\min(u_j - l_j, |b|), 10^{-3})$}
      \State map it into the presolved column of $s$ and tighten its global domain
    \EndIf
  \EndFor
  \State propagate
\EndProcedure
\end{algorithmic}
\end{algorithm}
```

- **Export.** The bounds HiGHS's presolve and global domain propagation tighten:
  after setup, at the root node's solution-exchange points and on every change
  to its global domain.
- **Import.** After setup, on restart, at those root points (propagating at
  once) and after each sync of its global domain.
- **Mapping.** Every column presolve keeps shares its bounds through the affine
  map presolve replaced it by ($x = d z + c$; a negative $d$ swaps lower and
  upper, an integral column rounds inward); a column merged with a duplicate
  does not.
- **Filter.** A worker applies a pooled bound only if it moves the column's sign
  or tightens its own bound $b$ by more than
  $0.05 \max(\min(u - l, |b|), 10^{-3})$, SCIP's `numerics/boundstreps`
  (`--bound-import-any` applies every one). Continuous bounds are shared
  exactly, as SCIP shares them (`--integer-bounds-only` shares integer columns'
  alone).
- **Dual reductions.** Two seats' dual reductions or symmetry handling could
  together cut off every optimum, so only the first HiGHS seat (`default`, the
  dual worker) keeps HiGHS's strong dual reductions, those that keep only some
  optimal solutions, and symmetry detection. Every seat keeps the weak ones,
  which keep every optimum, and the cutoff-based ones, which hold for every
  solution better than the pool's best. The dual worker exports its bounds, as
  SCIP's first concurrent solver does: at most one such seat keeps the pool
  holding an optimum. A worker stops exporting once the pool refuses one of its
  solutions.
- `--no-bound-sharing` is the paper's ablation; `--no-exchange` drops both
  exchanges.

## Heuristic workers

A `local-mip` entry (an `fj` entry in a portfolio file) runs mip-heuristics'
continuous runner for the whole race, as the paper's perpetual local search:

```{pcode}
\begin{algorithm}
\caption{Heuristic worker}
\begin{algorithmic}
\Procedure{HeuristicWorker}{the minimally presolved model}
  \State $x \gets$ the pool's best if any, else the search's own start
  \While{the race runs}
    \If{this is an FJ worker and the pool holds a solution}
      \State turn to LocalMIP
    \EndIf
    \State search from $x$ until the search stalls; publish each solution that beats the pool's best
    \If{the pool holds a solution}
      \State $x \gets$ the pool's best (or a crossover of pooled solutions), perturbed by default
    \EndIf
  \EndWhile
\EndProcedure
\end{algorithmic}
\end{algorithm}
```

- It publishes every solution that beats the pool's best.
- When it stalls it restarts from the pool's best (`--crossover-restarts`: a
  crossover of pooled solutions, or a pooled copy drawn towards the better
  ones); `--local-mip-restart` says what LocalMIP makes of that point.
- An FJ worker runs FJ until the pool holds a solution, then LocalMIP
  (`--early-fj` makes the first LocalMIP entry one).
- It searches the model minimally presolved (fixed columns removed, empty and
  singleton rows dropped), as the paper's local search does, at the tightest
  HiGHS seat's feasibility tolerance. It proves nothing.

## LNS workers

An `lns` entry runs the paper's LNS worker on a thread of its own. The paper
gives no fixing rate, operator choice or sub-MIP limit; they are SCIP's ALNS
(a target fixing rate per operator between 0.3 and 0.9, a node limit from 50
to 5000, an Exp3-IX bandit). With $z^*$ the pool's best, $\underline z$ the
race's dual bound and $r$ `--lns-min-improve`, a sub-solve searches below

$$
z^* - r\,(z^* - \underline z).
$$

```{pcode}
\begin{algorithm}
\caption{LNS worker}
\begin{algorithmic}
\Procedure{LnsWorker}{the original model}
  \While{the race runs}
    \State $o \gets$ the bandit's draw among mutation and crossover; $\rho \gets$ the fixing rate of $o$
    \If{$o$ is mutation}
      \State $F \gets$ each integer column of the pool's best (or of LocalMIP's least violated point), fixed with probability $\rho$
    \Else
      \State $F \gets$ the integer columns two pooled solutions agree on, filled up or cut down to a share $\rho$
    \EndIf
    \State drop from $F$ the fixings outside the bound pool
    \State solve the model with $F$ fixed, cutoff $z^* - r(z^* - \underline z)$, within the node and time limits; publish each improvement
    \If{it improved, or proved nothing better}
      \State $\rho \gets$ smaller \Comment{a larger neighbourhood}
    \ElsIf{it hit its limit}
      \State $\rho \gets$ larger; grow the node limit
    \EndIf
    \State reward $o$ in the bandit
  \EndWhile
\EndProcedure
\end{algorithmic}
\end{algorithm}
```

- It fixes part of a pooled solution (mutation, or crossover of two) and solves
  the rest as a sub-MIP with a separate HiGHS, publishing each improvement as
  the sub-solve finds it.
- The sub-solve searches below the pool's best by a share of the gap to the
  race's dual bound (`--lns-min-improve`, 0.01 as SCIP's ALNS `minimprove`).
- With bound sharing each neighbourhood is clamped to the bound pool, a fixing
  outside it dropped, as SCIP's ALNS does.
- While the pool is empty it mutates the latest point of smallest constraint
  violation a LocalMIP worker passed through, as the paper's LNS does.

## Stop

```{pcode}
\begin{algorithm}
\caption{The race}
\begin{algorithmic}
\Procedure{Race}{model, $t$ threads}
  \State start the first $t$ portfolio entries, one thread each, each on its own seed and row order
  \State \textbf{wait until} a HiGHS seat proves optimality or infeasibility, \textbf{or} $z^* - \underline z$ is within the gap, \textbf{or} the time limit, \textbf{or} every HiGHS seat has returned
  \State stop every worker; \Return the pool's best, re-checked against the model, $\underline z$ and the gap
\EndProcedure
\end{algorithmic}
\end{algorithm}
```

The race stops when a worker proves the model optimal, infeasible or unbounded,
when the pool's best and the best proven dual bound are within the race's gap
(`--mip-rel-gap`, `--mip-abs-gap`, HiGHS's defaults), at the time limit, or
when every HiGHS worker has returned. Heuristic and LNS workers run until then.

## HiGHS changes

This repository's patch adds, beyond mip-heuristics' heuristics:

- the pool polls (solutions, cutoff, bounds) inside HiGHS's search;
- `presolve_strong_dual_reductions` (default true): set false, every dual
  presolve argument that keeps only some optimal solutions returns before
  acting; the race sets it false on every seat but the dual worker;
- the pairwise dominated-column pass gated on its `presolve_rule_off` bit (32),
  and the implied row-dual arguments under the dual-fixing bit (131072);
- `mip_best_bound_interval` and `mip_child_selection` for the top-level search
  (`--dfs-seats` uses them), and `mip_local_search_freq` for FJ and LocalMIP in
  the tree.

## References

1. **Mexi, Rehfeldt (2026)**: *Race, Exchange, Improve: Finding high-quality MIP solutions quickly*. [arXiv:2609.05954](https://arxiv.org/abs/2609.05954): the race's design, its ten seats, the pools, ReXiLS and ReXiLNS.
2. **SCIP's concurrent solver and ALNS** ([scipopt/scip](https://github.com/scipopt/scip), `concsolver_scip.c`, `heur_alns.c`): the seats beyond the paper's, row permutation, the memory estimate, the bound filter, and the LNS worker's fixing rates, node limits and bandit.
3. **Lin, Zou, Cai (2024)**: *An Efficient Local Search Solver for Mixed Integer Programming*. [DOI 10.4230/LIPIcs.CP.2024.19](https://doi.org/10.4230/LIPIcs.CP.2024.19): LocalMIP.
4. **Luteberget, Sartor (2023)**: *Feasibility Jump: an LP-free Lagrangian MIP heuristic*. [DOI 10.1007/s12532-023-00234-8](https://doi.org/10.1007/s12532-023-00234-8): FJ.
5. **mip-heuristics** ([spoorendonk/mip-heuristics](https://github.com/spoorendonk/mip-heuristics)): the LocalMIP and FJ implementations and HiGHS's presolve chain.
