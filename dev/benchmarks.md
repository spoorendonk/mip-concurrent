# Benchmark rules

What keeps the benchmark results valid, and what a change to the harness must keep in step. Read it before you run, judge or change anything under `bench/`, tune a constant of the race, or change the live table's rows or the result lines. `bench/stages.py` runs and scores every arm; `bench/README.md` has the commands, the suites and the hardware protocol, and is long, so read it by section.

## Commands

```bash
# The benchmark harness's own tests, in seconds; then a dry run, which prints every command and solves nothing.
ctest --test-dir build -L bench --output-on-failure
bench/stages.py run --dry-run
```

A run, dry or not, needs an unpatched HiGHS (`$VANILLA_HIGHS`) and MIPLIB 2017 (`bench/README.md`, Requirements).

## Running

- **Compare at equal threads and equal load**: every solve alone (`--jobs 1`), one kind of core, at least `--workers` + 2 physical cores, `--pin`, turbo off. A pair whose arms keep different numbers of threads busy is labelled so; read its difference as including that CPU. A new arm that changes its busy threads is labelled, not padded.
- Timed runs hold an exclusive `flock` on `$BENCH_LOCK` throughout. Check first that no other session's timed run is going, and **never `git push` during one**: the gate loads every core.

## Judging

- **A stage's verdict is its paired interval**: the 95% interval of the paired per-instance primal-integral ratio must exclude 1, read against the A/A control's. An aggregate difference alone decides nothing. A stage is judged only on its own pairs in `COMPARISONS`, written before its runs, on the smoke and the feature list separately.
- **Exchange overhead** must stay far below 1% of solve time: the report's whole-exchange share, with publishes, pool reads and lock waits. The engine's adoption of an improved limit is its own share, outside that budget; watch it.

## Suites and tuning

- **Don't change a suite's instance list, limit, seeds, worker count or arms** (smoke, feature, final, hard25) without the hub (the coordinating session; without one, the maintainer): the stages must line up row for row. The hard25 list leans towards the race by construction; say so with any result.
- **Tune constants only off both lists**, on `bench/tuning/instances.txt`; the smoke and feature lists then validate the change. A reference value (the paper's, or SCIP's where the paper is silent) is taken untuned.

## Changing the harness

- A new stage adds its arms to `STAGE_ARMS` and its pairs to `COMPARISONS`. A change to the live table's rows or the result lines changes `bench/stages.py`'s parser and `bench/solve_trace.py` together; the latter stays one standard-library file that imports nothing of this project.
- The mip-heuristics harness is used from the pinned dependency, never copied. A metric it could supply is an issue there.
- `bench/test_stages.py` stays at seconds: never solve a MIPLIB instance in a test. A new test class there joins the `foreach` in `CMakeLists.txt` that registers one ctest entry per class. Scripts need Python 3.10.12 and the standard library only.

## Results

Results trees go under the gitignored `bench/results/<suite>`; committed baselines are tables and per-run rows, `bench/smoke/results.md` and `bench/hard25/runs.csv`. No results number in the README or docs is hand-written: `bench/results_pages.py` writes them (`dev/docs-site.md`, Content).
