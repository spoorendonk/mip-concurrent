# Options

`mip-concurrent --help`, verbatim. [Method](method.md) explains the race these
options steer and the keys of a `--config` portfolio file. In Python,
`mip_concurrent.solve` takes each option as a keyword with underscores
(`lns_time_limit=3` for `--lns-time-limit 3`, `True` for a flag), with the same
defaults. A model is read as HiGHS reads it: `.mps` or `.lp`, gzipped or not.

The physical cores `--threads` defaults to are those the process may run on,
every kind counted alike: on a hybrid machine the efficiency cores count as the
performance cores do, so one with 10 of each races 20 threads. Set `--threads`
to race fewer. In a Linux container a CPU set (`--cpuset-cpus`) lowers the
default, a CPU quota (`--cpus`) does not.

<!-- mip-concurrent --help: begin -->
```text
usage: mip-concurrent <model> [--time-limit s] [--threads t] [--seed s]
                      [--seat-threads k] [--memory-limit mb] [--config file] [--log-dir dir]
                      [--solution-file file] [--solution-dir dir]
                      [--mip-rel-gap g] [--mip-abs-gap g] [--no-heuristics]
                      [--early-fj]
                      [--no-exchange] [--no-solution-exchange] [--no-bound-sharing]
                      [--integer-bounds-only]
                      [--bound-import-any]
                      [--confine-dual-reductions] [--dual-worker-import-only]
                      [--import-tries n] [--repair-imports]
                      [--no-permute-rows] [--no-seat-local-search] [--dfs-seats]
                      [--no-local-mip-violation-patience]
                      [--no-heuristic-presolve] [--crossover-restarts]
                      [--no-lns-least-violated-start]
                      [--lns-time-limit s] [--lns-min-improve r] [--lns-live-cutoff]
                      [--lns-extended-operators]
                      [--no-lns-pool-bounds] [--fj-effort e] [--fj-patience p]
                      [--local-mip-effort e] [--local-mip-patience p]
                      [--local-mip-restart r] [--local-mip-restart-weights]
                      [--root-lp-race m] [--root-lp-race-min-nonzeros n]
       mip-concurrent --version

  --version       print 'mip-concurrent <version>' and exit
  --time-limit s  wall-clock limit for the whole race, in seconds (default: none)
  --threads t     the portfolio's first t entries, a thread each: HiGHS seats,
                  LocalMIP and LNS workers in one priority list, cycling with new
                  seeds past its end (the built-in list has 24 entries, on the
                  Method page); warns above the physical cores (default: the
                  physical cores)
  --seat-threads k
                  HiGHS seats search on k threads each (HiGHS's parallel tree
                  search), in the same t threads: the other entries among the t
                  keep theirs, and the HiGHS entries' threads go to the first of
                  them k at a time, the last taking what is left (default: 1)
  --seed s        base random seed; each seat adds its own offset (default: 0)
  --memory-limit mb
                  drop trailing entries until each thread's estimated memory
                  fits in mb megabytes, at least one thread kept (default: the
                  memory available at the start)
  --config file   a portfolio: '[seat]' sections of 'name = value' engine options
                  and 'worker = highs | lns | local-mip | fj', replacing the
                  built-in list, with options before the first section shared by
                  its HiGHS seats; a file without sections overrides every
                  built-in HiGHS seat with its options
  --log-dir dir   write worker i's log to dir/worker_<i>.log (default: no logs)
  --solution-file file
                  write the race's reported solution to file once the race is
                  over, in HiGHS's raw solution style (HiGHS reads it back with
                  its read_solution_file), over the model's own columns, with
                  HiGHS's "None" without a solution; it replaces a file there
                  (default: none)
  --solution-dir dir
                  write each new incumbent, as the table's rows have them, to
                  dir/sol-<n>.sol, n from 0001, in the same style, its third
                  line '# sequence=n time_s=t worker=w source=c', the time in
                  seconds since the race started, and its Objective line the
                  table's objective.  One file per incumbent row: when the race
                  reports the last one's objective found again, by another
                  solution or in the last digits, only --solution-file has it.
                  A thread of its own writes them in order once the race has
                  recorded each, so a file's date trails its time by its own
                  write and those of the files queued before it: milliseconds
                  for a small model, more for one with millions of columns.
                  Made if missing; one already holding sol-*.sol files is
                  refused (default: none)
  --mip-rel-gap g race-wide relative optimality gap, as HiGHS's option
                  (default: 1e-4); a config may not set it per seat
  --mip-abs-gap g race-wide absolute optimality gap (default: 1e-6)
  --no-heuristics drop the LocalMIP and FJ workers among the t entries, so fewer
                  threads run; LNS workers stay
  --early-fj      the first LocalMIP entry runs as an FJ worker: FJ from the
                  start, on the model the heuristic workers search, while the
                  HiGHS seats presolve, until the pool holds a solution (without
                  solution exchange, until FJ found one), then LocalMIP
                  (default: LocalMIP from the start; nothing without a LocalMIP
                  entry among the t)
  --no-solution-exchange
                  the paper's ablation without solution exchange: every worker
                  still publishes to the pool, the race's record, but none reads
                  it (HiGHS imports no solution and no cutoff, LocalMIP and FJ
                  restart from their own best); each LNS entry a default HiGHS
                  seat instead, so the thread count stays
  --no-bound-sharing, --no-bound-exchange
                  the paper's ablation without bound exchange: the HiGHS workers
                  share no variable bounds, and every one keeps its dual presolve
                  reductions and symmetry handling
  --no-exchange   both ablations at once (with --no-heuristics, the HiGHS
                  workers race alone)
  --integer-bounds-only
                  share the integer columns' bounds only (default: every
                  column's, exactly, as SCIP shares them); a usage error
                  without bound sharing
  --bound-import-any
                  apply every pooled bound that tightens a worker's (default:
                  only one that moves the column's sign or tightens by more
                  than 0.05 x max(min(range, |bound|), 1e-3), SCIP's filter);
                  a usage error without bound sharing
  --confine-dual-reductions
                  every dual presolve reduction stays with the first HiGHS
                  seat (default: only the strong ones, which keep only some
                  optimal solutions, as SCIP confines them, every seat
                  keeping the weak ones); a usage error
                  without bound sharing
  --dual-worker-import-only
                  the first HiGHS seat, which keeps the confined reductions,
                  imports bounds but exports none (default: it exports, as
                  SCIP's concurrent solver's first solver does); a usage error
                  without bound sharing
  --import-tries n
                  offer a HiGHS worker at most n pooled solutions per change of
                  the pool, best first; 0 offers every one that beats its
                  incumbent, as the paper and SCIP do (default: 0)
  --repair-imports
                  a HiGHS worker that cannot map a pooled solution repairs it
                  by an LP with the integer columns fixed, as HiGHS repairs a
                  user solution, before refusing it, and publishes what it
                  adopts; one LP over the whole model per such solution, so
                  a large model's poll can take seconds (default: refuse at
                  once)
  --no-permute-rows
                  every HiGHS worker sees the model's rows in their order
                  (default: worker i's are permuted with seed i, as SCIP's
                  concurrent solver does; worker 0 keeps the order)
  --no-seat-local-search
                  no FJ and LocalMIP inside the HiGHS workers' own searches:
                  by default every built-in seat runs them before each root
                  node, and the feasibility and periodic seats also every 20
                  levels of the tree, as SCIP's B&B seats do (HiGHS's
                  mip_local_search_freq)
  --no-local-mip-violation-patience
                  the HiGHS workers' LocalMIP counts only a better solution
                  as progress, and restarts from the incumbent when its
                  random walks run out (default: also a 10% cut in its
                  violated rows, in one run, as SCIP's localsearch, so a
                  run with no incumbent goes on while its violations fall)
  --dfs-seats     the fast-branching and heuristic-heavy seats search
                  depth-first-like, each with its own child rule (HiGHS's
                  mip_best_bound_interval and mip_child_selection); by
                  default every seat selects nodes and children as HiGHS does
  --no-heuristic-presolve
                  the LocalMIP and FJ workers search the original model as it
                  is (default: minimally presolved, fixed columns removed and
                  empty and singleton rows dropped, as the paper's local search)
  --crossover-restarts
                  a stalled LocalMIP or FJ search restarts from a crossover of
                  pooled solutions or a pooled copy drawn towards the better
                  ones (default: from the pool's best, as the paper's local
                  search)
  --no-lns-least-violated-start
                  the LNS worker waits for the pool's first solution (default:
                  until then it searches around LocalMIP's latest point of
                  smallest constraint violation, as the paper's LNS)

The LNS, LocalMIP and FJ workers' tunables.  The LNS limit's default was chosen
on benchmark runs, the efforts' and patiences' are mip-heuristics' presolve
defaults.  Efforts are above 0, patiences at least 0, both at most 1e6; a
LocalMIP or FJ worker whose effort comes to no work on the model (below
1 / (nnz << 10)) ends at once with an error:
  --lns-time-limit s
                  one LNS neighbourhood's sub-solve time limit in seconds, 'inf'
                  for its node limit alone (default: 5)
  --lns-min-improve r
                  the share, in [0, 1), of the gap between the pool's best and
                  the race's dual bound a neighbourhood must close, as SCIP's
                  ALNS minimprove; 0 searches below the pool's best itself
                  (default: 0.01)
  --lns-live-cutoff
                  a neighbourhood's sub-solve follows the pool's best as its
                  cutoff while it runs (default: only the best at its start)
  --lns-extended-operators
                  the LNS bandit also chooses SCIP ALNS's RINS, around the root
                  LP solution, and local branching; beyond the paper (default:
                  mutation and crossover only)
  --no-lns-pool-bounds
                  do not clamp each LNS neighbourhood to the shared bounds
                  (default: clamp, dropping the fixings they exclude, as
                  SCIP's ALNS does; nothing to clamp to without bound sharing)
  --fj-effort e   FJ's effort, in multiples of nnz << 10 of counted work: a tenth
                  of it is one attempt, a quarter caps the patience
                  (default: 0.3317)
  --fj-patience p work without improvement after which FJ restarts from the
                  pool, in the effort's unit; 0 never restarts (default: 0)
  --local-mip-effort e
                  LocalMIP's effort, as --fj-effort (default: 3.2865)
  --local-mip-patience p
                  LocalMIP's patience, as --fj-patience (default: 3.1943)
  --local-mip-restart r
                  what a stalled LocalMIP search makes of its restart point (the
                  pool's best, or with --crossover-restarts a draw): 'default'
                  perturbs it, 'best' takes it as is, 'hybrid' gives each column
                  with both bounds finite, on an even coin, a random value within
                  them (Local-MIP v2's hybrid restart) (default: default)
  --local-mip-restart-weights
                  a restarted LocalMIP search starts its weights, with
                  probability one half, at draws from {1, 2} instead of 1
                  (CP-SAT's restart weight draw; default: at 1)
  --root-lp-race m
                  'on': IPX and PDLP with crossover race the original LP relaxation
                  on two threads beyond --threads, and the first optimal basis
                  goes to every HiGHS seat's first root LP; 'auto': only when the
                  model has --root-lp-race-min-nonzeros nonzeros; off when its two
                  threads do not fit the memory guard (default: off)
  --root-lp-race-min-nonzeros n
                  the nonzeros 'auto' needs (default: 100000)

Output: while the race runs, a header (the model, the workers, the limits) and a
table with a row per new incumbent, the race's best solution so far:
  <letter> <time> <objective> <dual bound> <gap> <nodes> <worker> <seat>
The letter says what found it: L an LNS worker, M a LocalMIP worker, J an FJ
worker, or the letter HiGHS's own log gives a HiGHS seat's solution, * for none;
the header lists them, and the worker and seat tell a letter both use apart.
The time is in seconds since the race started, the nodes are the HiGHS seats'
together, and '-' is a value not known yet.  After 10 s without a row comes one
with no letter, worker or seat: the race as it stands.
Once the race is over: a line per worker; the race's status, objective, dual
bound, gap, time and winner; then per-worker statistics.

Exit status: 0 when at least one HiGHS worker ended without an error, 1 when
every HiGHS worker failed or the model or config could not be used, 2 for a
usage error.
```
<!-- mip-concurrent --help: end -->
