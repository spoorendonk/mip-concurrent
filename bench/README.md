# Benchmarks: a smoke run per stage, the final run at the last

Every stage is measured on the same **smoke benchmark**: the 10 MIPFEAS instances in [`smoke/instances.txt`](smoke/instances.txt), at 60 s, seeds 0 to 4. One results tree holds every arm measured so far: Stage 0's vanilla and patched HiGHS, then each stage's race arms, added as the stage lands, and the newest stage's A/A control. `report` scores them side by side with the harness's own metrics, and compares the pairs a stage is judged on with a paired interval. **A stage's verdict is the interval: a change is claimed only when the 95% interval of the paired ratio excludes 1 (no change)**, and read next to the A/A control's interval, which shows the run-to-run noise of the same session. **A stage is judged only on its own named pairs** (its entries in `COMPARISONS`, written before its runs), not on whichever of the other pairs happens to come out decided. One seed of 10 instances could not tell an effect from noise: an A/A pair differed by 11% there, and one instance alone swung an aggregate by 24% (#39).

The smoke list hides most of what bound sharing and the heuristic workers change: it keeps instances HiGHS finds feasible within a second, with small files, still open at 60 s. The **feature list**, [`feature/instances.txt`](feature/instances.txt), holds 10 other MIPFEAS instances chosen for the property each feature needs (a late first incumbent, general integers with nonzero lower bounds, big-M rows over continuous columns, symmetry, more than 10⁵ columns, a proof within 60 s), measured the same way into a tree of its own (`--suite feature`, see [The feature list](#the-feature-list)).

The **final run**, each stage's main arm, Stage 1's ablations, Stage 4's bound-sharing ablation and A/A twin on the 50 MIPFEAS instances of [`final/instances.txt`](final/instances.txt) (the smoke and feature lists and 30 drawn ones) at the smoke settings but seeds 0 to 2, runs once, at the last stage (see [The final run](#the-final-run-last-stage-only)).

| arm | binary | options | threads | busy threads |
|---|---|---|---|---|
| `vanilla` | unpatched HiGHS 1.15.1 (`$VANILLA_HIGHS`, default `/usr/local/bin/highs`) | `threads=W+2`, `random_seed=<seed>` | W + 2 | 1 |
| `all` | patched HiGHS from the pinned mip-heuristics (`build/bin/highs`) | `threads=W+2`, `random_seed=<seed>`; every heuristic at its shipped default | W + 2 | 1 + W + 2 in bursts |
| `stage1` | `mip-concurrent` (`build/mip-concurrent`) | `--workers W --seed <seed>`: W HiGHS seats plus one LocalMIP and one FJ worker | W + 2 | W + 2 |
| `stage1-noexchange` | same | `--no-exchange --no-heuristics`: W HiGHS seats racing independently | W | W |
| `stage1-noheur` | same | `--no-heuristics`: W HiGHS seats sharing solutions | W | W |
| `stage2` | same, built with Stage 2's HiGHS exchange patches | as `stage1` | W + 2 | W + 2 |
| `stage3` | same, built with Stage 3's LNS worker | `--workers W --seed <seed>`: W − 1 HiGHS seats, an LNS worker in the last seat's place (the paper's replacement of one branch-and-bound seat), plus one LocalMIP and one FJ worker | W + 2 | W + 2 |
| `stage4` | same, built with Stage 4's bound sharing | as `stage3`; the HiGHS workers share variable bounds through the bound pool, and only the first keeps the strong dual presolve reductions and symmetry handling (#46). From #67 on, `--threads W+2`: the first W + 2 entries of the built-in priority list, at the default the paper's ten threads (eight HiGHS seats, a LocalMIP and an LNS worker, no FJ) | W + 2 | W + 2 |
| `stage4-nobounds` | same | `--no-bound-sharing`: as `stage4` without bound sharing, every HiGHS seat keeping its dual reductions and symmetry handling (Stage 3's race, but for #50's LNS defaults) | W + 2 | W + 2 |
| `stage4-alldual` | same | `--confine-dual-reductions`: as `stage4` with every dual presolve reduction confined to the first seat, Stage 4's original confinement; `stage4` itself confines only the strong ones, every seat keeping the weak ones (#46) | W + 2 | W + 2 |
| `stage4-lnsold` | same | `--lns-min-improve 0 --no-lns-pool-bounds`: as `stage4` without SCIP's ALNS minimum improvement and without clamping the LNS neighbourhoods to the bound pool, Stage 3's LNS (#50) | W + 2 | W + 2 |
| `stage4-lnslive` | same | `--lns-live-cutoff`: as `stage4` with the LNS sub-solve following the pool's best while it runs (#50) | W + 2 | W + 2 |
| `stage4-import3` | same | `--import-tries 3`: as `stage4` with at most three pooled solutions offered per change of the pool, the cap before #70; `stage4` offers every one, as the paper and SCIP do | W + 2 | W + 2 |
| `stage4-noperm` | same | `--no-permute-rows`: as `stage4` with every HiGHS worker on the model's row order; `stage4` permutes worker i's rows with seed i, as SCIP does (#70) | W + 2 | W + 2 |
| `stage4-dualimport` | same | `--dual-worker-import-only`: as `stage4` with the dual worker importing bounds only; `stage4` lets it export, as SCIP does (#44) | W + 2 | W + 2 |
| `stage4-intbounds` | same | `--integer-bounds-only`: as `stage4` sharing integer columns' bounds alone; `stage4` shares continuous ones too, exactly, as SCIP does (#63) | W + 2 | W + 2 |
| `stage4-importany` | same | `--bound-import-any`: as `stage4` applying every pooled bound that tightens; `stage4` applies only what SCIP's strengthening filter accepts (#63) | W + 2 | W + 2 |
| `stage4-nosolx` | same | `--no-solution-exchange`: the paper's ablation without solution exchange, every worker publishing to the pool and none reading it, the LNS seat a `default` seat (#68) | W + 2 | W + 2 |
| `stage4-noexchange` | same | `--no-exchange`: `stage4-nosolx` without bound sharing too, the paper's ablation without any exchange at ten threads (#68) | W + 2 | W + 2 |
| `stage4-noseatls` | same | `--no-seat-local-search`: as `stage4` without FJ and LocalMIP inside the HiGHS seats' searches, at their roots and every 20 levels in the feasibility seats (#66) | W + 2 | W + 2 |
| `stage4-nohpresolve` | same | `--no-heuristic-presolve`: as `stage4` with the LocalMIP and FJ workers on the original model rather than the minimally presolved one (#69) | W + 2 | W + 2 |
| `stage4-xrestart` | same | `--crossover-restarts`: as `stage4` with the LocalMIP and FJ workers restarting from a crossover or a drawn pooled copy; `stage4` restarts them from the pool's best, as the paper does (#52) | W + 2 | W + 2 |
| `stage4-lnswait` | same | `--no-lns-least-violated-start`: as `stage4` with the LNS worker waiting for the pool's first solution; `stage4` searches around LocalMIP's least-violated point until then, as the paper does (#52) | W + 2 | W + 2 |
| `stage4-split7` | same | `--config bench/configs/split7.txt`: as `stage4` with the thread split before #67, seven HiGHS seats with their options then, an LNS, a LocalMIP and an FJ worker (#67) | W + 2 | W + 2 |
| `stage4-repair` | same | `--repair-imports`: as `stage4` with HiGHS's repair LP, the integer columns fixed, for a pooled solution a HiGHS worker cannot map; `stage4` refuses it at once (#61) | W + 2 | W + 2 |
| `stage4-lnsext` | same | `--lns-extended-operators`: as `stage4` with the LNS bandit also choosing RINS, around the root LP solution one seat publishes, and local branching; beyond the paper (#76) | W + 2 | W + 2 |
| `stage4-dfs` | same | `--dfs-seats`: as `stage4` with the `fast-branching` and `heuristic-heavy` seats depth-first-like, never selecting the best-bound node, each with its own child rule (#53) | W + 2 | W + 2 |
| `stage4-lmbest` | same | `--no-local-mip-violation-patience`: as `stage4` with the seats' LocalMIP patience restarted only by a better solution, and a LocalMIP whose random walks run out rebuilt from the incumbent, as before #89; `stage4` also restarts the patience on a 10% cut in violated rows and ends the call there instead, SCIP localsearch's one run (both end the call at a stall) | W + 2 | W + 2 |
| `stage4-earlyfj` | same | `--early-fj`: as `stage4` with the first LocalMIP entry an FJ worker, FJ on the heuristic workers' model from the start while the seats presolve, then LocalMIP from a perturbed start once the pool holds a solution; until then the LNS has no least-violated point to start from, as in `stage4-lnswait` (#92, cuOpt's early FJ) | W + 2 | W + 2 |
| `stage4-aa` | `stage4`'s binary | as `stage4` at `--seed <seed + 1000>`: the A/A control, the same arm under a second label | W + 2 | W + 2 |

W is `--workers`, 8 by default and recorded per arm in the manifest; use 8 in every stage so the stages line up row for row. A race binary from #67 on takes `--threads W+2` instead of `--workers W` (the driver reads which from its usage), so every race keeps W + 2 threads. The HiGHS arms run with the default race's thread count, W + 2, so one HiGHS and the race are compared at equal threads; a tree refuses a run whose `--workers` would put its HiGHS arms at another count. Equal threads are not equal **busy threads**, the threads an arm keeps running. A race keeps every thread busy until it ends. A HiGHS arm searches with one worker: HiGHS 1.15.1's MIP solver searches in parallel only with its `parallel` option on (`HighsMipSolver::getMaxNumWorkers`), which neither arm sets, and its logs say `Using 1 max workers. Parallel search off`. Its `threads` still sizes the task pool, and `all`'s heuristics run on all of it: mip-heuristics sizes each heuristic dispatch's workers from HiGHS's thread count (`make_exec` in its `src/highs_context.h`), so FJ, FPR and Scylla run on up to W + 2 threads in bursts. `all` is declared `1+10` at the default `--workers` (`busy_threads` 1, `heuristic_threads` W + 2 in the manifest), `vanilla` `1`; what either arm actually used is measured per run (see [the report](#the-report)). An ablation without the heuristic workers keeps two fewer threads busy than its stage's main arm, so `stage1` against `stage1-noheur` also gives the HiGHS workers less CPU to share. The arms are not padded to equal busy threads: a HiGHS arm at W + 2 busy threads would be HiGHS's parallel search, another solver than the one the stages build on, and an ablation's replacement seat would be another flag set than the trees already hold. Instead every arm's busy threads are recorded in the manifest (`busy_threads`) and the report labels each pair whose arms differ (`busy threads 10/8`, or `10/1+10` against `all`, in its verdict), so a pair's difference is read as including the CPU each arm had. `stage1-noexchange` against `stage1-noheur` isolates the exchange, since only it differs between them; `stage1-noheur` against `stage1` isolates the heuristic threads. `stage3` against `stage2` isolates the LNS worker at the same thread count. `stage4` against `stage4-nobounds` isolates bound sharing, with the dual/symmetry confinement it needs; `stage4` against `stage4-alldual` isolates the weak dual reductions the default confinement gives back; `stage4` against `stage4-lnsold` isolates #50's SCIP minimum improvement and pool bounds, `stage4-lnslive` against `stage4` its live cutoff; `stage4` against `stage4-import3` and against `stage4-noperm` isolate #70's uncapped imports and row permutation, against `stage4-dualimport` #44's exporting dual worker, against `stage4-intbounds` and `stage4-importany` #63's continuous bounds and import filter, and against `stage4-nosolx` and `stage4-noexchange` the paper's exchange ablations at equal threads (#68), against `stage4-noseatls` the seats' own FJ and LocalMIP (#66), against `stage4-nohpresolve` the heuristic workers' minimal presolve (#69), against `stage4-xrestart` and `stage4-lnswait` #52's best-only restarts and the LNS's empty-pool start, and against `stage4-split7` #67's seat plan at the paper's ten threads; `stage4-repair` against `stage4` isolates #61's repair LP for imports. `stage4-lnsext` against `stage4` isolates #76's extended LNS operators, RINS and local branching; `stage4-dfs` against `stage4` #53's depth-first-like seats. `stage4` against `stage4-lmbest` isolates #89's SCIP localsearch rule in the seats: the violation-aware patience together with the one run. `stage4-earlyfj` against `stage4` isolates #92's FJ worker in the first LocalMIP entry's place: FJ during the seats' presolve together with the perturbed first start of the LocalMIP that follows it and the LNS's wait while the pool is empty (FJ offers it no least-violated point); read its time to first feasible beside the primal integral. Worker i's row permutation is drawn from seed i, not from `--seed`, as SCIP's is, so the A/A twin at seed + 1000 runs the same permutations as its arm: the A/A interval holds no row-order noise, and `stage4-noperm`'s interval is read as the effect of these permutations, not of row permutation in general. `stage4-aa` against `stage4` is the A/A control: one binary, one flag set, two labels. The twin runs at seed + 1000 (logged under the arm's seed, so `stage4-aa/seed3` pairs with `stage4/seed3`): its difference from its arm is then the noise two arms see, run-to-run timing plus what a different seed changes, not timing alone. The twin's manifest record carries its `seed_offset`, and a tree whose twin ran at another offset is refused. On a tree whose seed 0 ran in an earlier session (today's smoke tree), seed 0 of the A/A pair and of every stage pair spans two sessions; only seeds 1 to 4 are interleaved in one. While a twin is only partly run, `report`'s common-instance set (instances every reported arm has) shrinks every pair with it: mid-campaign, report with `--arms` that leave the twin out. Every stage's main arm has such a twin (`stage1-aa` ... `stage4-aa`); `run` runs the newest stage's by default. A twin of an arm already in the tree runs that arm's staged binary and needs no build. A later stage adds its arms to `STAGE_ARMS` in `stages.py` (name and flags), which gives its main arm a twin, and the pairs it is judged on to `COMPARISONS`.

`bench/stages.py` drives mip-heuristics' benchmark harness (`run_benchmark.py`, `analyze_results.py`, `parse_highs_log.py`) from the pinned dependency for the HiGHS arms, runs the races itself, and scores every arm with the harness's functions. Nothing from mip-heuristics is copied into this repository.

## Requirements

- A configured and built tree (`cmake -B build ... && cmake --build build`, see the top-level README). It provides the patched binary, `mip-concurrent` and the fetched mip-heuristics source at the pinned commit. `run` fails if what it must stage is missing, or if the fetched tree is not at the pin in `CMakeLists.txt`.
- For `vanilla`, an unpatched HiGHS of the same tag. `run` probes both HiGHS binaries with the harness's own check and refuses a patched vanilla binary, an unpatched patched one, or another version. It refuses a `mip-concurrent` whose usage does not document the incumbent trace (one built before it).
- The MIPLIB 2017 collection as `.mps.gz`. `--data-dir` names it; otherwise the harness's search applies: `$MIPLIB_DIR`, then `~/data/miplib`, then `/tmp/miplib`. mip-heuristics' `bench/download_miplib.sh` fetches it (3.5 GB). `run` refuses a missing directory, or an instance list with names not found in it.
- Python 3.10.12 or later, standard library only. Nothing to install.

## The smoke benchmark (every stage)

```bash
# Set BENCH_LOCK to the lock the machine's other benchmark suites use, and
# VANILLA_HIGHS to an unpatched HiGHS 1.15.1.
export BENCH_LOCK=<that suite's lock file>
export VANILLA_HIGHS=<unpatched highs>

# Check the inputs and print every command; stages and solves nothing.
bench/stages.py run --dry-run

# The default arms, 10 instances, 60 s, seeds 0-4 interleaved, --workers 8,
# into bench/results/smoke.
bench/stages.py run
bench/stages.py report        # wins and losses against `all`; --reference ARM for another
bench/stages.py report --pairs stage4/all stage3/all   # other pairs than COMPARISONS

# Every arm in the tree at every seed, with the newest stage's A/A control,
# one session, every arm interleaved per instance and seed.  Arms already in
# the tree run their staged binaries, so this needs no older build.
bench/stages.py run --arms vanilla all stage1 stage1-noexchange stage1-noheur \
    stage2 stage3 stage4 stage4-aa stage4-nobounds stage4-alldual stage4-lnsold stage4-lnslive stage4-import3 stage4-noperm stage4-dualimport stage4-intbounds stage4-importany stage4-nosolx stage4-noexchange stage4-noseatls stage4-nohpresolve stage4-xrestart stage4-lnswait stage4-split7 stage4-repair stage4-lnsext stage4-dfs stage4-lmbest stage4-earlyfj

# A later stage: add its arms to STAGE_ARMS, rebuild, and run them into the
# same tree.  Arms already there keep their staged binaries and their logs.
bench/stages.py run --arms stage3 ...

# An earlier stage's arms, from that stage's build: by default `run` runs only
# Stage 0's and the newest stage's, so today's build is never staged under an
# older stage's label.
bench/stages.py run --arms stage1 stage1-noexchange stage1-noheur --build-dir build-stage1
```

Defaults: `--suite smoke` (`smoke/instances.txt`, 60 s, `--output bench/results/smoke`), `--seeds 0 1 2 3 4`, `--workers 8`, Stage 0's arms and the newest stage's with its A/A twin (today `vanilla all stage4 stage4-aa stage4-nobounds stage4-alldual stage4-lnsold stage4-lnslive stage4-import3 stage4-noperm stage4-dualimport stage4-intbounds stage4-importany stage4-nosolx stage4-noexchange stage4-noseatls stage4-nohpresolve stage4-xrestart stage4-lnswait stage4-split7 stage4-repair stage4-lnsext stage4-dfs stage4-lmbest stage4-earlyfj`), and `--jobs` 1 (see [the load rule](#parallelism-and-the-load-rule)). An explicit `--instances`, `--time-limit` or `--output` overrides the suite's; a tree keeps the time limit it was started with. `bench/results/` is gitignored; committed results are tables, in [`smoke/results.md`](smoke/results.md).

Each arm takes at most 10 min per seed (10 solves of at most 60 s, one at a time), and most smoke solves run to the limit by the list's construction: the default twenty-five arms at five seeds take about 20.8 h, and every arm (thirty, with the A/A twin) about 25 h, less what the tree already holds (seed 0 of the nine arms measured before #39: 1.5 h). Seed 0 of those arms was run in an earlier session, so seeds 1 to 4 are the interleaved part; a pair is compared on the seeds both its arms have.

`smoke/instances.txt` gives its selection rule in its header: instances single-thread HiGHS finds feasible within a second, still open at 60 s in mip-heuristics' 600 s headline run, with small files, across MIPLIB's families.

## The feature list

```bash
bench/stages.py run --suite feature --dry-run
bench/stages.py run --suite feature          # into bench/results/feature
bench/stages.py report --suite feature
```

`--suite feature` is `feature/instances.txt` at the smoke run's settings: 60 s, seeds 0 to 4, `--workers 8`, the default arms with the newest stage's A/A twin, every solve alone. It has a tree of its own, so its interleaving and its manifest are its own, and its verdicts are read as the smoke list's are: a stage's named pairs, each interval against the A/A control's. A stage is judged on both lists, each list on its own pairs; neither list's interval is pooled with the other's. Like the smoke list, the list, its limit, seeds and worker count do not change between stages.

The rule is executable: `bench/select_instances.py feature` prints the list's lines, and its docstring states the rule (per property: a filter, a ranking key, ties by name, how many). Candidates are the MIPFEAS instances not on the smoke list, so the benchmark's reference objective scores each; per property in a fixed order, an instance is taken at most once and no two share a MIPLIB group. It reads three sources: the pinned harness's `mipfeas_optimal_objective.csv` (MIPLIB 2017's collection table: columns, continuous columns, rows, group), its `headline/tables.txt` (mip-heuristics' 600 s headline run: time to first incumbent, gaps at 10 s and 60 s, status, per arm), and the instances' own `.mps.gz` (general integer columns with a nonzero lower bound; big-M rows, pairing a binary with a continuous column at a coefficient ratio of at least 10³). The headline run has no solve times, so the proof property reads a recorded screen (`SCREEN` in the script: one solve per candidate, patched HiGHS at 10 threads, 60 s), taken in rank order; the script names the next candidate to screen when the recorded ones do not fill the list. Reading every model takes about two minutes. `Selection` tests the rule on hand-made rows.

| property | feature | tuning | what it shows |
|---|---|---|---|
| first incumbent after 10 s | 2 | 2 | time to first solution, the heuristic workers' start-up, a long presolve or root duplicated in every seat |
| general integers with nonzero lower bounds | 2 | 2 | bound sharing beyond binaries, where a tightened bound is not a fixing |
| big-M rows over continuous columns | 1 | 2 | bound sharing on continuous columns, the cost of confining dual reductions |
| symmetric (timetabling, colouring) | 2 | 1 (no colouring: its one group is the feature list's) | the cost of keeping symmetry handling in one seat only |
| more than 10⁵ columns | 1 | 2 | large-model costs: pool copies, presolve in every seat, the LNS's re-presolve per neighbourhood |
| proven within 60 s | 2 | 2 | the proof side of the cutoff and the shared bounds: opt. proven and time SGM, not only the integral |

Every run of the report prints, per instance, the bounds each race arm exported and imported there, summed over its seeds, beside its primal integral (see [The report](#the-report)), so a verdict on bound sharing can be read against whether sharing fired on that instance at all.

## Tuning the race's constants

The race's heuristic tunables are command-line options of `mip-concurrent` (its usage documents them):

| option | default | from |
|---|---|---|
| `--lns-time-limit` | 5 s | a twelfth of the 60 s smoke race, chosen on the smoke list |
| `--fj-effort`, `--fj-patience` | 0.3317, 0 | mip-heuristics' presolve defaults at the pin (`mip_heuristic_fj_effort`, `_patience`) |
| `--local-mip-effort`, `--local-mip-patience` | 3.2865, 3.1943 | mip-heuristics' presolve defaults at the pin (`mip_heuristic_local_mip_effort`, `_patience`) |
| `--local-mip-restart`, `--local-mip-restart-weights` | default, off | mip-heuristics' presolve defaults at the pin (`mip_heuristic_local_mip_restart`, `_restart_weights`) |

**None of these defaults is tuned on held-out instances yet.** The LNS limit was chosen on the smoke list, which therefore cannot validate it, and the four budgets were tuned by mip-heuristics for one presolve-time call, not for a worker that searches until the race stops. A test pins the four budgets and the two LocalMIP restart options to mip-heuristics' values at the pin, so a pin bump that changes them fails until the race's defaults change on purpose.

Tuning is done on instances outside both lists, so that both lists stay able to validate the result. The tuning list, [`tuning/instances.txt`](tuning/instances.txt), is committed before any tuning run: 11 MIPFEAS instances on neither list and sharing no MIPLIB group with either, drawn by the same rule (`bench/select_instances.py tuning`, the counts above). The tuning run itself is still to do:

1. For each value tried, add a race arm of the newest stage with that flag to `STAGE_ARMS` (for example `"stage4-lns2": ("--lns-time-limit", "2")`), in the working copy only and never committed: an arm named after the newest stage joins `DEFAULT_RUN_ARMS`, so a committed tuning arm would run in every default smoke and feature run. A stage's arms share one build, so all of them run the main arm's binary.
2. Run them by name only, with the main arm and its A/A twin, into a tree of their own: `bench/stages.py run --instances bench/tuning/instances.txt --output bench/results/tuning --arms stage4 stage4-aa stage4-lns2 ...` (60 s, seeds 0 to 4, as the smoke run).
3. Compare each against the main arm, beside the A/A pair: `report --output bench/results/tuning --pairs stage4/stage4-aa stage4-lns2/stage4 ...`. A default changes only when its pair's interval excludes 1 there, read against the A/A interval.
4. Change the default in `HeuristicSettings` (`src/race.h`) and the usage, drop the tuning arms, and confirm on the smoke and feature lists with the next stage's runs.

## The final run (last stage only)

The final run measures every stage on [`final/instances.txt`](final/instances.txt): 50 MIPFEAS instances at the smoke settings but three seeds (60 s, seeds 0 to 2, `--workers 8`, one solve at a time), every arm interleaved per instance and seed in one tree, `bench/results/final`. It takes the place of the full suite (233 instances at 600 s, several seeds), which at its size does not fit the stages' arms. The list is the smoke list, the feature list and 30 instances drawn rather than chosen (`bench/select_instances.py final` prints it and states the rule), so seeds 0 to 2 of the smoke and feature verdicts are rows of it and the draws keep it representative of MIPFEAS; it shares no instance, and its draws no MIPLIB group, with the tuning list. Its arms (`--suite final`'s default, `SUITES["final"]` in `stages.py`, the ten of #81): `vanilla all stage1 stage1-noexchange stage1-noheur stage2 stage3 stage4 stage4-aa stage4-nobounds`, each stage's main arm, Stage 1's ablations, Stage 4's bound-sharing ablation and the newest stage's A/A twin. The default questions (#63's and #67's arms and the rest) are settled by the tuning run (#86), not here. The race's no-exchange ablations (`stage4-nosolx`, `stage4-noexchange`, #68) are not in it: the design keeps both exchanges on and cites ReXi's ablation (Mexi & Rehfeldt, [arXiv:2609.05954](https://arxiv.org/abs/2609.05954), Table 2) rather than repeating it (#88).

Each earlier stage's arms run from that stage's own build, at its commit, not from today's: the tree is started from today's build, which stages the harness and `all` at the pin, then each earlier stage is staged from its build by name with a zero budget (stage and record, solve nothing), and the default run then finds every arm in the tree. A default run that would stage an earlier stage's arm from today's build is refused; a dry run, which stages nothing, warns and prints every run. An earlier stage's build pins its own mip-heuristics; its race arms record that commit and the checkout the build was configured from, while the harness, `all` and the newest stage's arms stay held to this checkout's pin. An earlier stage's arms are refused without an explicit `--build-dir`, and from a build at another pin in a tree not yet started; which build `--build-dir` names is trusted, and its commit recorded.

```bash
# Once: start the tree, then stage each earlier stage from its own build.
# --pin on every command: a tree keeps the pinning it was started with.
bench/stages.py run --suite final --pin --arms vanilla all --wall-time-budget 0
bench/stages.py run --suite final --pin --arms stage1 stage1-noexchange stage1-noheur \
    --build-dir <stage1 build> --wall-time-budget 0
bench/stages.py run --suite final --pin --arms stage2 --build-dir <stage2 build> --wall-time-budget 0
bench/stages.py run --suite final --pin --arms stage3 --build-dir <stage3 build> --wall-time-budget 0

# The campaign, in windows; rerun the same command to resume.
bench/stages.py run --suite final --pin --wall-time-budget 28590   # an 8-hour window
bench/stages.py report --suite final                               # plus bench/results/final/runs.csv
```

### Campaign time

Every solve runs alone at W + 2 = 10 threads (the load rule below) and at most to its 60 s limit, so the campaign is at most 10 arms × 50 instances × 3 seeds × 60 s = 25 h of wall time, about 250 core-hours at 10 threads, less where solves finish early (proofs, the feature list's quick ones). A window's budget is its length minus one run's worst case, 1.5 × 60 s + 120 s = 210 s (see below). The first window's `runner/*.out` and log timestamps give the actual rate.

## What `run` does

0. **Checks** every binary, the MIPLIB directory and the instance list, using the harness's own `check_binary`, `resolve_data_dir` and `find_instance_file`, before anything is staged. `--dry-run` stops here and prints one harness command per pending instance and one race command per pending race.
1. **Stages** into `<output>/_harness/`: the harness at the pinned commit (`git archive` of its `bench/` and `cmake/FetchHiGHS.cmake`) once per tree, the patched binary as `highs`, `mip-concurrent` as `mip-concurrent-<first 12 hex of its SHA-256>`, one copy shared by the race arms staged from one build, and `stages.py` itself, which the measuring wrapper runs from (a tree staged before the wrapper gets the copy on its next run). All runs use the staged copies. `pre-push` runs `rm -rf build`, and without them a push during a campaign would delete the binaries and scripts under the running jobs; a later stage's build stages a new race binary beside the earlier one.
2. **Keeps a manifest**, `<output>/_harness/manifest.json`: the mip-heuristics pin of the staged harness, the time limit, the machine (its physical cores, packages and threads per core among it), the CPUs every solve is pinned to (`pinning`, `null` without `--pin`), the mip-concurrent commit and whether its tracked files were dirty, and per arm what decides its numbers (`arms`): the binary it runs and its SHA-256, its threads and busy threads, and for a race arm its flags, `--workers`, and the mip-heuristics pin and mip-concurrent commit it was built at. An arm is recorded the first time it is run. Every `run` (not a dry run) appends to `invocations`: the start time, the arms, `--jobs`, seeds, the instance list's path and SHA-256, the MIPLIB directory, the mip-concurrent commit and dirty flag at that moment, and the frequency policy (see [the hardware protocol](#hardware-protocol)).
3. **Refuses to resume** into a tree measured differently. What decides a run's numbers must match: the time limit and the pinning, tree-wide, and per arm already in the tree its binary byte for byte (the staged copy, or the vanilla binary) and a race arm's flags and `--workers`. Start a new `--output` for any of those. A new arm joins the tree: that is how a stage adds its arms. `all` can join only at the pin of the tree's staged harness, and a race arm only with the binary its stage's arms already in the tree ran (`stage1-noheur` with `stage1`'s): a stage's arms are ablations of one build, so a new build of the stage needs a new `--output`. What only selects or schedules work may change and is recorded per invocation: arms, seeds (adding seeds is how a campaign grows), the instance list, the MIPLIB directory, `--jobs` and the checkout state. Keep `--jobs` constant within a campaign anyway, since it changes the load every run sees. A tree written by the earlier `stage0.py` has no per-arm records and is refused; `report` still reads it.
4. **Runs interleaved**: per instance, per seed, every arm in turn, the HiGHS arms first, each as a `run_benchmark.py` process of its own with `--configs <arm> --seeds <N> --threads <W + 2> --skip-existing --interleave` (`all`, then `vanilla`, as the harness orders them), then each race arm, so a seed's arms run minutes apart: A, B, A, B over the seeds rather than all of A, then all of B. Only the race arms rotate: their order is `RACE_ARMS`' rotated by seed mod their number (A, B, C at seed 0, B, C, A at seed 1), so no race arm always runs in the same place; the HiGHS arms always run first in each (instance, seed). Slow drift (thermal state, background load) then falls on every arm of an instance alike instead of on one arm's block. `--jobs` runs at a time take the next pending run in that order. A run is pending while its arm lacks a non-empty log at that seed, the harness's own resume rule. A harness process's output goes to `<output>/_harness/runner/<instance>.seed<N>.<arm>.out`, and its CPU and wall time, the process's and the HiGHS run's under it as `wait4` reports them, to `<output>/_harness/cpu/<arm>/seed<N>/<instance>.txt` (`cpu <cpu s> <wall s>`), beside the harness's log rather than in it. The record is written by a small wrapper the harness process runs under (the staged copy's `stages.py measure`), not by the driver, so a harness orphaned by a killed driver still records the run it finishes. One process per arm is what makes the CPU time the arm's own. A failed solve leaves the harness's `<instance>.log.err`, and the next run retries it. Each race goes into `<arm>/seed<N>/<instance>.log` (see [The race's log](#the-races-log)). `--dry-run` prints the runs in launch order.
5. **Holds an exclusive `flock`** on `$BENCH_LOCK` (default `/tmp/bench.lock`) for the whole run, so two timed runs never overlap. Every `run_benchmark.py` process and every race inherits the locked descriptor (the HiGHS processes the harness starts do not: its `subprocess.run` closes inherited descriptors), and a flock is released only when the last holder of the open file exits. A driver killed even with SIGKILL therefore leaves the lock held by its running harness processes and race, and a rerun waits for them instead of starting a second process on their instances. To coordinate with other benchmark suites on a machine, set `BENCH_LOCK` to the lock file they use, in every suite. `--lock ''` turns the lock off, and with it that protection.

`--wall-time-budget SECONDS` stops *launching* runs once the budget has passed. Runs already launched finish. Normally a run (one arm, one instance, one seed) takes at most the time limit, but the runners kill a solve only at 1.5 × the limit + 120 s, so the worst case is 1020 s (17 min) at 600 s. Size the budget as the window minus that. Ctrl-C loses only the runs in flight, and the next run repeats them.

### Parallelism and the load rule

The harness runs its solves one after another. `stages.py` gets parallelism by running one harness process per HiGHS arm, instance and seed, `--jobs` at a time, all writing into one results tree. This is safe because each run writes only `<config>/seed<N>/<instance>.{log,opts}` (and `.log.err`), so processes working on different instances never write the same file, and `makedirs(exist_ok=True)` is race-free. Scheduling is dynamic: a free slot takes the next pending instance. Static chunks of the list would leave slots idle behind a chunk full of 600 s instances. Within an instance and seed, the HiGHS arms run back to back, each in its own process; a budget stop between them leaves the second pending, and the next run takes it.

### Hardware protocol

Timed campaigns run on a host with at least W + 2 physical cores (10 at the default `--workers 8`), with `--pin` and turbo boost off, ideally at a fixed frequency (the `performance` governor with `scaling_max_freq` pinned below the boost range):

```bash
echo 0 | sudo tee /sys/devices/system/cpu/cpufreq/boost       # AMD, and acpi-cpufreq
echo 1 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo # Intel
bench/stages.py run --pin
```

`--pin` sets the driver's CPU affinity, which every harness process, HiGHS run and race inherits, to W + 2 CPUs, one per physical core (the lowest-numbered SMT sibling of each), taken from the last cores in (package, core) order, away from core 0, where housekeeping and interrupts tend to run, and among the CPUs the driver may use. With the busiest arm's W + 2 threads on as many cores, no two busy threads share a core and an SMT sibling's other half stays idle. A process-wide affinity mask rather than a CPU per thread: the threads stay free to move between those cores, which costs nothing measurable at one thread per core and needs no change in the race or the harness. `run` refuses `--pin` where fewer cores are available, and with `--jobs` above 1, which would put every concurrent solve on the same CPUs; a tree keeps the pinning it was started with: a resume with another pinning (or none, into a pinned tree) is refused. The core choice reads only the topology: on a hybrid part (performance and efficiency cores) the last cores are usually the efficiency cores, and a part with SMT on only some cores gives some busy threads a core with an idle sibling and others a core without one. Run timed campaigns on a host with one kind of core.

The manifest records the machine's physical cores, packages and threads per core (from sysfs `topology/`, a core being the CPUs in its `core_cpus_list`, or the older `thread_siblings_list`, since `core_id` repeats across the dies and clusters of one package; threads per core is a list of the distinct widths, `[1, 2]` on a part with SMT on only some cores), the pinned CPUs, and per invocation the frequency policy, since it can change between sessions: the scaling driver, governors, energy-performance preferences and maximum frequencies (each the distinct values over the online CPUs) and whether turbo is on (on where any CPU boosts: each CPU's own `cpufreq/boost` where it has one, as amd-pstate does, else the generic `cpufreq/boost`, else intel_pstate's `no_turbo`; `null` where none exists), over the pinned CPUs when pinned, else every online CPU. `run` warns when an arm's threads, `all`'s heuristic bursts included, exceed the physical cores an unpinned run may use (those with a CPU in the driver's affinity mask, so `taskset` and cgroup limits count), or turbo is on; it does not refuse, so a laptop can still run a smoke check. `report` prints all of it under Hardware.

**Arms that are compared run under the same load.** The primal integral is measured in wall-clock time, so load from other jobs slows every run: jobs share L3 cache and memory bandwidth, and SMT siblings share a core. Every solve takes W + 2 threads, a HiGHS arm's as a race's, so `--jobs` defaults to 1: each solve has the machine to itself, and the arms compare at equal threads under equal load. `--jobs N` runs N solves at a time, harness instances first, then races; it is recorded per invocation, and arms are compared only within one setting. Absolute scores from different machines or job counts are not comparable. The slowdown under load has not been measured.

A race still loads the machine itself: at the default 8 workers, `stage1`'s 10 threads exceed the physical cores of a 6-core SMT-2 machine; its workers then share cores, which is part of what the arm measures there, and another machine's race numbers are not comparable. The hardware protocol above removes that; the per-worker CPU times in the race's log show how much of it a tree has.

## The race's log

`mip-concurrent` prints, after its per-worker table, the race's status, objective, dual bound, gap, `time` (seconds from the race's start) and winner, then its incumbent trace: one `incumbent <seconds since the race started> <objective> <worker>` line per improvement of the race's best objective by more than a 1e-9 relative margin (the same solution's objective recomputed by another worker is no improvement), the last one the reported objective up to that margin. The trace is recorded when the race's best improves, under a lock taken only then: with exchange, by the publisher whose publish the pool counts a new best; without exchange, by the HiGHS worker whose improving-solution callback reports a new incumbent. It is printed after the race, so recording it costs the workers nothing measurable.

Before the trace, one `cpu <worker> <cpu seconds> <wall seconds>` line per worker, every kind: the CPU time its thread used (`CLOCK_THREAD_CPUTIME_ID`) and the wall-clock time it ran, both measured by the race around the worker's body, its setup included. The two come from different clocks, so they agree only to within their resolution: a thread with a CPU to itself shows them about equal, one that waited, or shared a CPU with another runnable thread, shows CPU well below wall. Two SMT siblings each show a full CPU, so pinning, not this line, is what keeps busy threads off shared cores.

The time bases differ by the setup. The race's clock starts once the model is read and before the race builds its checked model, pool and heuristic model and starts its workers; that setup is charged to the race, in its trace times and its time limit. HiGHS's MIP timer starts after HiGHS's own setup. The difference is small next to 60 s but counts against the race.

The driver writes the command line, the race's output and any stderr to `<arm>/seed<N>/<instance>.log` with the harness's own log writers: a race that exits non-zero, or prints no status, goes to `.log.err` and is retried on resume; one the driver kills at 1.5 × the limit + 120 s gets the harness's kill marker, is reported as FAILED (as the harness reports a killed HiGHS run), and is kept: its status is the harness's `Killed (timeout)`. A race prints its trace only at the end, so a killed race has no incumbents and **scores as finding nothing**, whatever it found before the kill. The race stops itself at the limit; the kill is for a hang.

`report` parses a race log into the harness's `SolveResult` and `Incumbent`: the trace as its incumbents, the race's status in HiGHS's words (`time limit` as `Time limit reached`, `optimal` as `Optimal`, and so on), objective and dual bound as the bounds, `time` as the solve time. From there every column is the harness's own function, exactly as for a HiGHS log.

## The report

`report` prints the harness's `analyze_results.py --configs all vanilla --summary` output for the HiGHS arms in the tree (paper metrics, category breakdown, mipfeas headline, killed runs), then the arms table, every arm in the tree (or `--arms`) side by side:

| column | definition |
|---|---|
| PI SGM | primal integral, shifted geometric mean, shift 0.001 (see the formula below). z* is the benchmark's `mipfeas_optimal_objective.csv` |
| feasible | an incumbent by the limit, with the harness's 1 s grace for the node running when the clock ran out |
| opt. found | the reference objective was reached: the benchmark penalty of the last incumbent by the limit is 0 after rounding to 6 decimals. The harness's `opt_found` |
| opt. proven | the solver closed its own gap: status `Optimal` within the limit. The harness's `opt_proven` |
| time SGM | solve time, shifted geometric mean, shift 1 s. Capped at the limit. Only a run reported `Optimal` keeps its own time; every other run (time limit, killed, no result, infeasible, interrupted) counts at the limit. The harness's `scored_time` |
| wins, losses vs the reference | instances where the arm's final objective is strictly better, or worse, than the reference arm's (`--reference`, default `all`): the harness's `count_wins` over the pair (see the caveat below) |

Then, for a tree `run` made, each arm's binary (short SHA-256), what it was built from (the mip-concurrent commit, or the mip-heuristics pin, or the vanilla binary's path) and its busy threads, and the hardware: the machine's cores, the pinning and each invocation's frequency policy. Then the busy threads of every arm whose logs report them, per seed: declared (the manifest's, or for a tree without one the rule at the default `--workers`) and measured, median and minimum over the instances. A race's measured busy threads are its workers' CPU seconds summed (its `cpu` lines) over its `time`; its lowest CPU share is the lowest share of a worker's own wall time that worker had the CPU for, with its median and minimum over the instances, which falls below 100% when workers queue for CPUs. A HiGHS run's are its process CPU seconds over its wall seconds, as `run` records them for each harness process (the harness's own Python and HiGHS's model read included, both small next to the solve); a tree whose HiGHS runs `run` did not measure shows none, and in a tree `run` made, HiGHS runs with a log but no CPU record are counted below the table rather than dropped silently. Then the exchange overhead and the LNS outcomes of every race arm whose logs report them, and the primal integral of every instance under every arm, a race's followed, when it shared bounds, by the bounds its HiGHS workers exported and imported (`0.0123 (40/7)`), summed over the workers' `bounds` lines and over every seed the arm ran on the instance with bound sharing: the integral is the seed-median run's, but the question the counts answer is whether sharing fired on the instance at all, which every run answers, so a bound-sharing verdict can be read against the instances where sharing fired at all. The overhead comes from the race's `overhead <worker> <cutoff s> <import s> <run s>` lines (a build from Stage 2 on): per race, the HiGHS workers' cutoff and import time summed (applying the pool's cutoffs and importing its solutions after a changed pool version; polls that find the version unchanged, one atomic load each, are not timed), as a share of their run time summed. Beside it, the whole exchange, from the race's `exchtime <worker> <publish s> <pool read s> <total s> <wall s>` lines: per race, every worker's total exchange time summed (its publishes, each the pool's O(nnz) check and insert; a LocalMIP or FJ worker's copies of pool entries for restarts and an LNS worker's reads of them, by pointer, for mutation and crossover; a HiGHS worker's cutoffs, imports and bound export and import; every wait for a pool's lock inside them; reads of a fast lane or version alone are not timed), as a share of the workers' thread wall time summed. Then the adoption, from the race's `adopt <worker> <s>` lines (a build from #87 on): per race, the seconds the HiGHS workers' engines spent adopting the upper limit an import or a cutoff improved (propagation, root reduced-cost fixing, the objective's cliques, pruning the node queue: what HiGHS does after its own incumbents too, and on some models far more than the exchange itself, 0.2 to 0.5 s per adoption on comp07-2idx against milliseconds for the import), summed, as a share of their run time summed; neither the cutoff and import share nor the whole exchange counts it. And the race's setup, from its `setup <s>` line: the seconds from the race's start, where its clock, time limit and incumbent trace begin, until its worker threads are launched, building the original model, the exchange and bound pools, the board and the heuristic workers' model; each worker's own setup on its thread (a HiGHS worker's model copy and presolve) runs concurrently and is not in it, and the model read before the race is in neither. And the race's time to search, from its HiGHS workers' `search <worker> <s | ->` lines: per race, the time until every HiGHS worker began its search or the race ended, the latest of the lines, each the seconds from the race's start until that worker began its search (HiGHS's first query for an external solution in the root node's evaluation: presolve, setup, trivial heuristics and the mip-heuristics pre-root chain done; root node starting), so the setup and the slowest presolve and pre-root chain, contending for the cores, together. A worker that never began its search writes `-` (a stop, the time limit, an error, or a proof first, its own in presolve or another worker's), which counts as the race's run time: the race ended before every seat searched, so the value is then a lower bound. The table has a row per arm, seed and cost, with the instances whose log has that cost (a build from before its lines writes none) and its median and maximum over them. The LNS table comes from the race's `lns <worker> <operator> <tried> <improved> <no-better> <limit>` lines (a build from Stage 3 on), over the instances whose log has them, per seed: per operator (mutation, crossover), the neighbourhoods tried and those that improved the pool, summed over the instances, and the success rate improved / (improved + no-better + limit), leaving out neighbourhoods the race's stop cut short or that failed; and the races whose final incumbent an LNS worker found, the last `incumbent` line's worker being one of the `lns` lines' workers. `--arms` naming an arm the tree has no runs of is refused. With several seeds, each instance is represented in the arms table, the per-instance table and wins and losses by the harness's seed-median run (one run, picked by its primal bound at the limit, the value wins compare); the paired comparisons below use every seed. The machine-readable table is one row per (arm, seed, instance) in `<output>/runs.csv`. `--instances FILE` restricts the tables. The columns are computed by functions imported from the staged harness (its parser, reference objectives, seed aggregation, opt. found, opt. proven, scored time, win count, seed pairing and paired statistics), so they follow the harness's parsing.

### Paired comparisons

After the arms table, `report` compares pairs of arms, numerator over denominator: by default those of `COMPARISONS` in `stages.py` whose arms are both in the report (what each stage's arms isolate, each stage against the one before, and each A/A control), or the `--pairs A/B ...` named. Per pair:

| column | definition |
|---|---|
| instances | instances both arms ran at a common seed, as the harness's `seed_paired_values` pairs them |
| seeds | seeds per instance both arms ran (a range where it varies); a pair is compared only on those |
| ratio | exp(mean d_i), d_i = log((a_i + 0.001) / (b_i + 0.001)), where a_i and b_i are the instance's primal integrals over those seeds as a shifted geometric mean (shift 0.001, the PI SGM's): the ratio of the two arms' PI SGMs over the paired runs. The harness's `paired` |
| 95% CI | exp(mean d_i ± t se), t the 97.5% point of Student's t with n - 1 degrees of freedom, se the sample sd of d_i over √n. The harness's `paired` |
| p | the two-sided t_{n-1} p-value of mean d_i = 0. The harness's `paired` |
| median ratio | exp(median d_i): what a typical instance sees, robust to the one instance that swings an aggregate. The harness's `paired` |
| better/tied/worse | instances where the numerator's integral is lower, equal or higher. The harness's `paired` |
| sign p | the two-sided sign test on better against worse. The harness's `paired` |
| verdict | `better` or `worse` when the interval excludes 1, else `undecided`; `, busy threads A/B` when the two arms keep different numbers of threads busy (`stage1/stage1-noheur` 10/8, `stage1/all` 10/1+10 at the default `--workers`: `1+10` is HiGHS's one search worker plus `all`'s heuristics on 10 threads in bursts), so the pair's difference includes the CPU each arm had; `, unequal seeds` when the two arms ran different seeds on some instance (a failed run leaves `.log.err`, no log, and is not scored): compared on the common seeds only, so an arm whose runs crash cannot look better by losing its bad seeds unnoticed |

Pairs marked `(A/A)` are a stage's main arm against its twin: the same binary under two labels, at different seeds, interleaved in one session. Their interval is the noise floor a stage's own interval is read against; an A/A pair that comes out `better` or `worse` says the protocol, not the arm, moved. The t interval is wider than a normal one at n = 10 (the harness's `normal_*` fields keep that one, which undercovers there); still read a verdict near the edge with the A/A row and the sign test. A second table prints every d_i, instance by instance, per pair.

Every column is the harness's: the per-instance values from `analyze_results.seed_paired_values`, the statistics from `analyze_results.paired` ([mip-heuristics #179](https://github.com/spoorendonk/mip-heuristics/issues/179)). Verdicts read before the pin that took #179 in used the normal interval.

### The primal-integral formula

Every arm is scored with the benchmark script's formula, as `parse_highs_log.py` implements it (`create_primalintegral.py` in the MIPFEAS results archive), because the published MIPFEAS numbers come from that script. Per incumbent z against the reference z* (every instance is a minimisation):

- p = 2 before the first incumbent;
- p = 1 when z and z* have opposite signs;
- otherwise p = max(0, round((z − z*) / max(\|z\|, \|z*\|, 1), 6)).

P(T) integrates p over [0, T] and divides by T, so it lies in [0, 2]. The paper (§4) and #3 write the ratio as \|z − z*\| / max(\|z\|, \|z*\|), with p = 0 when both are below 1e-6. The script differs in three ways: the extra 1 in the denominator, the rounding to 6 decimals, and the floor at 0 for an incumbent better than z*. The first matters only when \|z*\| < 1, which holds for 16 of the 233 MIPFEAS instances (8 with z* = 0). On mip-heuristics' 16-worker tree the two formulas give different integrals on 8 instances, all among those 16 (for example `mad`, `s100`, `neos-5195221-niemur`), and move the SGMs from 0.0484 / 0.0637 (script) to 0.0500 / 0.0654 (paper). The `Scoring` test has three cases that tell the formulas apart.

### "opt. found" and "opt. proven"

These follow the paper's §4 wording. "opt. found" counts runs whose reference objective was reached: zero rounded penalty against z*. "opt. proven" counts runs on which the solver closed its own primal–dual gap, which for HiGHS and the race means stopping within `mip_rel_gap` (default 1e-4). A run can therefore be proven but not found: HiGHS stops once its incumbent is within 1e-4 of its own bound, and that incumbent can still sit above z* by more than the 6-decimal rounding. On `tr12-30`, both HiGHS arms stop with 130599 against z* = 130596, a relative gap of 2.3e-5. In mip-heuristics' 16-worker tree that happens on 9 patched and 8 vanilla runs. The reverse, found but not proven, is the ordinary case of reaching z* before the limit without closing the gap.

### Caveat: killed runs and wins

The harness's `count_wins` compares the final primal bound from HiGHS's Solving report, or the race's objective line. A run that was killed has neither, so its bound is infinite, and the win or tie its last incumbent deserves goes to the other arm. In mip-heuristics' 16-worker tree this affects `neos-5114902-kasavu`: both arms were killed, the patched arm's last incumbent was 753 against vanilla's 2172, and no win is counted, so the patched arm's 49 wins would be 50. The table uses the harness's count, so it matches the harness's own tables. An issue for mip-heuristics is proposed.

## The exchange pool's microbenchmark

`bench/pool_bench.cpp` (target `mip_concurrent_pool_bench`, built only on request, never by ctest) times the exchange pool's publish, pull and crossover-pair draw on a synthetic model of 2·10⁵ columns (`--cols`): 4 publisher threads and 4 puller threads, each running a fixed number of operations. Publishes alternate an improving solution and a diverse one, at a fixed level inside the pool's diversity band and never below its worst entry, so the pool's Hamming scan runs on every second one, alone or contended. Each puller pulls every entry from version 0, reads each vector once, then draws a crossover pair and reads both vectors. Reading the vectors is timed too (`pull+read`, `crossover+read`), because a pool that hands out pointers moves that cost to the caller. The same source compiles against the pool before #47, so one file measures both sides of a change.

`bench/pool_bench.py` runs two builds of it, interleaved over rounds. Each round has a contended run and a lone publisher and lone puller. It prints each operation's mean cost (median over rounds, with the range), the head/base ratio paired by round, and the contention cost, contended mean less lone mean. The contention cost estimates the lock wait, since the pool's spin lock counts nothing itself; it also holds cache and memory-bandwidth contention, and with pointer entries a publish's eviction can leave the free to a puller still holding the entry.

```bash
cmake --build build -j4 --target mip_concurrent_pool_bench
# The base: a worktree at the other commit, with the same bench file and its
# two CMake lines, built the same way.
xk lock -- bench/pool_bench.py --base <base>/build/mip_concurrent_pool_bench \
    --head build/mip_concurrent_pool_bench --rounds 7
```

## The bound pool's microbenchmark

`bench/bound_bench.cpp` (target `mip_concurrent_bound_bench`, built only on request) times, on a synthetic model of 2·10⁵ columns, the bound pool's publish of 20 scattered columns and the pull after it, alone (`seq_publish`, `seq_pull`) and with 4 publishers racing 4 pullers (`publish`, `pull`, the latter counting only pulls that hand something out); the original model's feasibility check of one point over 2·10⁴ rows of 10 nonzeros (`check`); and the race board's `report_dual` plus `check_gap` on 8 threads (`board`, per call). Every thread runs a fixed number of operations. `bench/bound_bench.py` interleaves two builds over rounds and prints each operation's mean cost (median over rounds, with the range) and the head/base ratio paired by round. Build the base the same way at the other commit, with this file and its two CMake lines.

```bash
cmake --build build -j4 --target mip_concurrent_bound_bench
xk lock -- bench/bound_bench.py --base <base>/build/mip_concurrent_bound_bench \
    --head build/mip_concurrent_bound_bench --rounds 7
```

## Tests

`bench/test_stages.py` (standard-library `unittest`) runs in the normal ctest suite as `bench_stages_*` (label `bench`, a few seconds), so the push gate covers it. Where a test needs a solve it uses a fake vanilla binary (a shell script that prints the banner), the patched binary or the built `mip-concurrent`, on bundled models only. The lock tests are event-driven: the fake solve blocks until the test releases it, so no step depends on timing.

- `DryRun`: one harness process per HiGHS arm; `--pin` with `--jobs` above 1 is refused; `--pin` picks one CPU per physical core of this machine (skipped with fewer than four cores), no pinning prints `none`, and `--pin` beyond the cores is refused; the HiGHS arms get the right binaries, `threads` the default race's 10, and the configured time limit, one seed per harness process, instance list, output tree, MIPLIB directory and job count; the race arms get one staged race binary, the model, the limit, `--threads` at `--workers` + 2 (this build's), the seed and their flags; runs are launched interleaved, per instance and seed every arm in turn, the race arms rotated by the seed, with a finished run skipped in place; an A/A twin runs at seed + 1000; the smoke suite defaults to seeds 0 to 4 and the final suite to seeds 0 to 2; the final suite's default arms are #81's ten, and a default run that would stage an earlier stage's arm from today's build is refused (a dry run warns); the feature suite runs its own list; the feature list's ten and the tuning list's eleven are MIPFEAS instances on no list before them, and the final list's fifty hold the smoke and feature lists and none of the tuning list's; finished instances are not rerun; a dry run creates nothing.
- `Failures`: a missing build, a missing or wrongly pinned mip-heuristics source, a missing patched or race binary, a race binary without the trace, a missing vanilla binary, a patched or wrong-version vanilla binary, a missing MIPLIB directory, an instance not in it, and a tree of the old `stage0.py` each stop with a clear message.
- `Resume`: a zero budget launches nothing; a missing vanilla binary stops with a message, not a traceback; a resume with another time limit, another vanilla binary, a modified staged patched or race binary, a race arm at another `--workers`, a race whose `--workers` would give the tree's HiGHS arms another thread count, or a stage's arm from another build than its stage's arms is refused; a resume with another pinning is refused; `run` warns when `all`'s 10 heuristic threads exceed this machine's physical cores (skipped with 10 or more); the manifest records the machine's physical cores, no pinning and each invocation's frequency policy, and the tree holds a byte-identical staged `stages.py`; a stage's race arms join a tree with their own records, busy threads equal to their threads (a HiGHS arm's 1, `all`'s heuristic threads 10); an A/A twin joins without a build, runs and records its arm's staged binary with its seed offset, is held to its arm's `--workers`, and is refused at another recorded offset; every invocation is recorded in the manifest.
- `Hardware`: on a fake sysfs tree (four cores, SMT-2), the CPU list format, the topology (cores by their CPU lists, `core_id` repeating as across dies; the older siblings list as a fallback), the cores a set of allowed CPUs touches, the pinned CPUs (one per core from the last core, only among the allowed CPUs, refused beyond the cores) and the frequency policy (driver, governors, maximum frequency, turbo from each CPU's own `cpufreq/boost`, on where any of the CPUs asked about boosts, else the generic switch or intel_pstate's `no_turbo`, unknown without any).
- `RunFailure`: a run whose harness exits 0 but leaves no log (a `.log.err` instead) is reported as FAILED, and the driver exits 1.
- `Lock`: a run waits while another holds the lock; after the driver is killed with SIGKILL, its orphaned harness keeps the lock and a rerun waits for it rather than starting the same instance again, and the orphan's measuring wrapper records the CPU time of the run it finished.
- `Scoring`: a hand-made results tree of fake HiGHS logs scored by `report`. It includes a no-solution case, an opposite-sign case, a killed run, a log with neither a Solving report nor a kill marker, a time-limit stop reported just under the limit, a proof after the limit, and incumbents inside and outside the feasibility grace. Three cases score differently under the script's formula and the paper's: \|z\| and \|z*\| below 1, z* = 0 with z = 0.3, and an incumbent better than z*. A fourth, a near-zero incumbent against z* = 0, exercises the script's rounding; the paper's own rule for values below 1e-6 gives the same 0. Per-run integrals, feasibility, opt. found, opt. proven and scored times, the harness's headline SGMs, and the arms table match values worked out by hand.
- `RaceScoring`: hand-made race logs beside `all` logs: a proof, nothing found, a killed race, z* reached unproven, and a better final objective than `all`'s. Per-run scores, the race's status in HiGHS's words (`Killed (timeout)` for the killed one), the arms table, wins and losses against either reference, and the per-instance table match values worked out by hand; overhead, `exchtime` and `setup` lines, each on three races and not all on the same ones, and `search` lines on three, one of them a `-` read as its race's run time, give the overhead table's instance counts, medians and maxima of the cutoff and import share, the whole-exchange share, the setup time and the time to search, `adopt` lines on two races the adoption share, a tree with overhead lines alone gives the first row only, and a tree without any prints no overhead table; the per-instance table gives the bounds exported and imported beside each race's integral where its log has a `boundpool` line, and nothing beside one without; `lns` lines on three races give the LNS table's per-operator sums, success rates and final-incumbent count, and a tree without them prints no LNS table; `cpu` lines on two races and recorded CPU times of two `all` runs give the busy-threads table's declared, median and minimum busy threads and lowest CPU shares, and a tree without them prints none; in a tree with a manifest, `all` runs with a log but no CPU record are counted below the table.
- `PairedScoring`: hand-made race logs over three seeds for `stage4`, its A/A twin (the same logs) and `stage3` (worse on every instance, two seeds only). The pair's instance and seed counts, ratio, interval, median ratio and better/tied/worse match values worked out by hand from the seed SGMs, and the verdict is `better, unequal seeds`; the A/A row is exactly 1 with a [1, 1] interval and `undecided`; a mixed-sign pair is `undecided` with its interval, p and median pinned to hand-computed values; a pair with the HiGHS arm `all` is scored from harness logs and labelled `busy threads 10/1+10`; `--pairs` keeps the order named, and refuses an arm the report lacks or a malformed pair; a pair on one instance prints `too few instances`; the per-instance log-ratios match; the per-instance table's integral is the harness's seed-median run's, and its bound counts sum over the seeds that shared bounds.
- `Selection`: `select_instances.py`'s rule on hand-made rows: a late first incumbent ranked by its time, at most one instance per MIPLIB group (for the tuning list none of the groups held out), the properties taken in order and an instance only once, a big-M instance needing 10% continuous columns, symmetric instances by group and the gap spread at 60 s, and proofs taken in rank order from the screen, an unscreened candidate stopping the rank.
- `RaceEndToEnd`: the race arms at 2 workers on two of HiGHS's bundled models (`flugpl`, `egout`) at a 5 s limit into a temporary tree, each log with its `cpu` lines, a rerun that launches nothing, then `report`, with each arm's binary and commit, its declared busy threads measured on both instances, the hardware section, and a refused `--arms` the tree lacks.
- `EndToEnd`: every arm on the same two models, then `report`, with the HiGHS arms' declared busy threads (`1+4` and `1`) and their CPU measured on both instances. It is reported as skipped where no unpatched HiGHS 1.15.1 is at `$VANILLA_HIGHS` or `/usr/local/bin/highs`.

No test solves a MIPLIB instance.

## Functionality check

`stage0/instances_functional.txt` lists 8 MIPFEAS instances that both HiGHS arms solved to proven optimality within seconds in mip-heuristics' 600 s run; results must match the reference objectives. Not a benchmark: machine load does not matter, and its times and integrals are not a baseline.

```bash
bench/stages.py run --arms vanilla all --output bench/results/stage0-func \
    --instances bench/stage0/instances_functional.txt --time-limit 60 --jobs 8
bench/stages.py report --output bench/results/stage0-func
```

It passes when:

- every run completes, with no `.log.err`;
- every `.opts` and log has `threads = 1`, and the patch marker appears in every patched log and no vanilla log;
- every run is feasible, opt. found and opt. proven, with its primal bound at the reference objective (check `runs.csv`);
- `report` parses all 16 runs, prints both rows, and writes the CSV;
- the manifest has the fields listed under "What `run` does";
- a second `run` launches nothing and changes no file except `_harness/manifest.json`, which gains one invocation; `run --dry-run` reports `pending 0/8`.

One instance, `ex9`, is solved by presolve, so its log has no branch-and-bound "Thread count" line; `Set option threads to 1` is still there.

## How #3's acceptance is met

#3 asks that the harness reproduce a known vanilla-HiGHS primal integral. No benchmark is run for this. Two checks replace it:

- The `Scoring` test runs `report` on a hand-made results tree. The per-run integrals, the harness's headline SGMs and the arms table match values worked out by hand from the benchmark script's formula, including no-solution, opposite-sign and killed runs.
- `report` on mip-heuristics' own results tree (next section) reproduces that project's published headline exactly.

Together they show that `stages.py` runs the harness's scoring unchanged, and that the scoring gives the published numbers from real logs.

## The mip-heuristics headline as an extra reference

mip-heuristics' published result is a 600 s run of the same two HiGHS arms with HiGHS's default thread count (16 workers), not `threads=1`. It is useful context but not a baseline here. Its results tree is not published and must not be committed here. Where a checkout has it, score it with the same command:

```bash
bench/stages.py report --output <mip-heuristics checkout>/bench/results/mipfeas --time-limit 600 --csv /tmp/mh16.csv
```

A tree that `run` did not create has no manifest, so its time limit is the suite's unless given, and the per-run CSV is written only where `--csv` says. On the tree behind mip-heuristics' README (pin `abfd338`), this gives:

| arm | PI SGM | feasible | opt. found | opt. proven | time SGM [s] | wins |
|---|---|---|---|---|---|---|
| all | 0.0484 | 214 | 114 | 98 | 204.3 | 49 |
| vanilla | 0.0637 | 211 | 114 | 101 | 204.5 | 36 |

PI, feasible and wins match that README's full-set row (PI 0.0484 and 0.0637, feasible 214 and 211, wins 49 and 36). Its README reports no opt. found, opt. proven or time columns. Four runs in the tree were killed by the harness (three patched, one vanilla) and count at 600 s in the time SGM. With two arms the pairwise count is the harness's own: the arms table shows these as vanilla's 36 wins and 49 losses against `all`.
