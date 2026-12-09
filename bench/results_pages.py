#!/usr/bin/env python3
"""Write the results tables of README.md and docs/results.md from committed runs.

The extract is `bench/hard25/runs.csv`: one row per solve of every hard run
kept, each a results tree's rows as `bench/stages.py report` writes them
(`runs.csv`), unchanged but for a leading `run` column naming the run (the
issue that reported it; bench/README.md records each run's provenance).  This
script builds every results number on the two pages from run `RUN`'s rows,
between `<!-- <name>:start -->` and `<!-- <name>:end -->` markers, with the
pinned harness's own statistics (`analyze_results.paired`, `MIPFEAS_SHIFT`),
so the pages cannot drift from the report:

    bench/results_pages.py                          # rewrite the tables in place
    bench/results_pages.py --check                  # exit 1 when a page differs (ctest)
    bench/results_pages.py --add <tree>/runs.csv --run <id>   # append a run's rows

Standard library only, as the rest of bench/.
"""

from __future__ import annotations

import argparse
import csv
import importlib
import re
import statistics
import sys
from pathlib import Path
from types import ModuleType

ROOT = Path(__file__).resolve().parent.parent
RUNS = ROOT / "bench" / "hard25" / "runs.csv"
# Every incumbent of the same solves and each one's return, uncut, as
# `stages.py report` writes a tree's `traces.csv`: no page reads it.
TRACES = ROOT / "bench" / "hard25" / "traces.csv"
# Each page and the marker blocks it must carry: a page that lost one fails,
# so a hand-typed table cannot pass the check.
PAGES = {
    ROOT / "README.md": ("results",),
    ROOT / "docs" / "results.md": ("results", "per-instance"),
}
DEFAULT_HARNESS = ROOT / "build" / "_deps" / "mip_heuristics-src" / "bench"
# The race's arm and each comparator's, as stages.py names them, with the
# comparator's name on the pages.
RACE = "stage4"
OTHERS = {"vanilla": "Stock HiGHS", "scip": "SCIP concurrent"}
# The summary's rows, in order.
ARMS = {RACE: "The race", **OTHERS}
# The run the pages show: HiGHS v1.16.1 and the race's CUDA build (#147's
# runs), and SCIP 10.1.0 scored as returned.
RUN = "155"


def load_harness(bench: Path) -> ModuleType:
    if not (bench / "analyze_results.py").is_file():
        sys.exit(f"results_pages: no analyze_results.py in {bench} (pass --harness)")
    sys.path.insert(0, str(bench))
    # No __pycache__ in the fetched tree, as stages.py keeps it clean.
    sys.dont_write_bytecode = True
    return importlib.import_module("analyze_results")


def read_runs(path: Path, run: str) -> dict[str, dict[str, dict[str, str]]]:
    """Run `run`'s rows of each arm by instance; one seed per instance."""
    runs: dict[str, dict[str, dict[str, str]]] = {}
    with path.open(newline="") as f:
        for row in csv.DictReader(f):
            if row["run"] != run:
                continue
            arm = runs.setdefault(row["config"], {})
            if row["instance"] in arm:
                sys.exit(
                    f"results_pages: {path}: two {row['config']} rows for {row['instance']}"
                    f" in run {run}"
                )
            arm[row["instance"]] = row
    if not runs:
        sys.exit(f"results_pages: {path} has no run {run}")
    return runs


def add_run(path: Path, tree_csv: Path, run: str) -> None:
    """Append a results tree's `runs.csv` or `traces.csv` to its extract as
    run `run`; traces only of solves the run's `runs.csv` rows hold."""
    with tree_csv.open(newline="") as f:
        reader = csv.reader(f)
        header = ["run", *next(reader)]
        rows = [[run, *row] for row in reader]
    if path != RUNS:
        solves = {
            (arm, row["seed"], i)
            for arm, by_instance in read_runs(RUNS, run).items()
            for i, row in by_instance.items()
        }
        stray = sorted({tuple(r[1:4]) for r in rows} - solves)
        if stray:
            sys.exit(
                f"results_pages: {tree_csv} has solves run {run}'s rows lack: {stray[:3]}"
            )
    if not path.exists():
        with path.open("w", newline="") as f:
            csv.writer(f, lineterminator="\n").writerow(header)
    with path.open(newline="") as f:
        reader = csv.reader(f)
        if next(reader) != header:
            sys.exit(f"results_pages: {tree_csv}'s columns are not {path}'s")
        if any(row[0] == run for row in reader):
            sys.exit(f"results_pages: {path} already has run {run}")
    with path.open("a", newline="") as f:
        csv.writer(f, lineterminator="\n").writerows(rows)


def summary(ar: ModuleType, runs: dict[str, dict[str, dict[str, str]]]) -> str:
    """The aggregate table, a row per arm, the race's first: columns of
    `stages.py report`'s arms table (its SGMs with the same shifts, from the
    same rows), each arm's median busy threads (CPU time over wall time), and
    on a comparator's row the race's paired primal-integral ratio over it;
    then a line on reading the ratio and the killed runs."""
    instances = sorted(runs[RACE])
    for arm in ARMS:
        if sorted(runs.get(arm, ())) != instances:
            sys.exit(f"results_pages: {arm} did not run the race's instances")

    def column(arm: str, key: str) -> list[str]:
        return [runs[arm][i][key] for i in instances]

    def floats(arm: str, key: str) -> list[float]:
        return [float(v) for v in column(arm, key)]

    def count(arm: str, key: str) -> int:
        return column(arm, key).count("True")

    def busy(arm: str) -> float:
        measured = column(arm, "busy_threads")
        if "" in measured:
            sys.exit(f"results_pages: a {arm} run has no busy_threads")
        return statistics.median(map(float, measured))

    race = floats(RACE, "primal_integral")
    lines = [
        (
            "| Arm | PI SGM | Feasible | Optimal: found / proven | First solution [s] "
            "| Gap SGM | Busy threads | Race PI / arm PI [95% CI] | Race better / tied / worse |"
        ),
        "|---" * 9 + "|",
    ]
    killed = []
    for arm in ARMS:
        if n := count(arm, "killed"):
            killed.append(f"{ARMS[arm]} {n}")
        ms = floats(arm, "primal_integral")
        # The time to the first solution over the runs feasible by the limit,
        # as the report's arms table reads it.
        t1s = [
            float(r["t_first"])
            for r in (runs[arm][i] for i in instances)
            if r["feasible"] == "True"
        ]
        first = f"{ar.shifted_geomean(t1s, 1.0):.1f}" if t1s else "-"
        if arm == RACE:
            paired = "- | -"
        else:
            st = ar.paired(race, ms, ar.MIPFEAS_SHIFT)
            if st.n != len(instances):
                sys.exit(f"results_pages: the race and {arm} pair on {st.n} instances")
            paired = (
                f"{st.ratio:.3f} [{st.ci_lo:.3f}, {st.ci_hi:.3f}] "
                f"| {st.better} / {st.tied} / {st.worse}"
            )
        lines.append(
            f"| {ARMS[arm]} | {ar.shifted_geomean(ms, ar.MIPFEAS_SHIFT):.4f} "
            f"| {count(arm, 'feasible')} "
            f"| {count(arm, 'opt_found')} / {count(arm, 'opt_proven')} "
            f"| {first} | {ar.shifted_geomean(floats(arm, 'primal_gap'), 0.001):.4f} "
            f"| {busy(arm):.1f} | {paired} |"
        )
    lines += [
        "",
        (
            "Race PI / arm PI: the geometric mean over the instances of the race's"
            " primal integral divided by the arm's, with its 95% confidence interval;"
            " below 1 the race is better, and an interval that excludes 1 means the"
            " difference holds."
        ),
    ]
    if killed:
        lines[-1] += (
            f" Runs killed for not returning, scored on what they had found:"
            f" {', '.join(killed)}."
        )
    return "\n".join(lines) + "\n"


def per_instance(runs: dict[str, dict[str, dict[str, str]]]) -> str:
    """One row per instance: each arm's primal integral and first solution."""
    arms = (RACE, *OTHERS)

    def first(row: dict[str, str]) -> str:
        return f"{float(row['t_first']):.1f}" if row["feasible"] == "True" else "-"

    names = " | ".join(OTHERS.values())
    lines = [
        f"| Instance | Primal integral: race | {names} | First solution [s]: race | {names} |",
        "|---" * (1 + 2 * len(arms)) + "|",
    ]
    for i in sorted(runs[RACE]):
        rows = [runs[a][i] for a in arms]
        pis = " | ".join(f"{float(r['primal_integral']):.3f}" for r in rows)
        firsts = " | ".join(first(r) for r in rows)
        lines.append(f"| `{i}` | {pis} | {firsts} |")
    return "\n".join(lines) + "\n"


def fill(text: str, name: str, body: str) -> str:
    pattern = re.compile(
        rf"(<!-- {name}:start -->\n).*?(<!-- {name}:end -->)", re.DOTALL
    )
    if len(pattern.findall(text)) != 1:
        sys.exit(f"results_pages: expected one {name} marker pair")
    return pattern.sub(lambda m: m[1] + body + m[2], text)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--check", action="store_true", help="fail when a page differs")
    parser.add_argument(
        "--harness",
        type=Path,
        default=DEFAULT_HARNESS,
        help="the pinned mip-heuristics bench/ directory (default: the build's)",
    )
    parser.add_argument(
        "--add",
        type=Path,
        metavar="RUNS_CSV",
        help="append a results tree's runs.csv to the extract (with --run), then stop",
    )
    parser.add_argument(
        "--add-traces",
        type=Path,
        metavar="TRACES_CSV",
        help="append a results tree's traces.csv to bench/hard25/traces.csv (with "
        "--run, after its runs.csv), then stop",
    )
    parser.add_argument(
        "--run", help="the appended run's name: the issue that reported it"
    )
    args = parser.parse_args()
    if (args.add is None and args.add_traces is None) != (args.run is None):
        parser.error("--add or --add-traces goes with --run")
    if args.run is not None:
        if args.add is not None:
            add_run(RUNS, args.add, args.run)
        if args.add_traces is not None:
            add_run(TRACES, args.add_traces, args.run)
        return 0
    ar = load_harness(args.harness)
    runs = read_runs(RUNS, RUN)
    blocks = {"results": summary(ar, runs), "per-instance": per_instance(runs)}
    stale = []
    for page, names in PAGES.items():
        old = page.read_text()
        new = old
        for name in names:
            new = fill(new, name, blocks[name])
        if new == old:
            continue
        if args.check:
            stale.append(page.relative_to(ROOT))
        else:
            page.write_text(new)
    if stale:
        print(
            f"results_pages: {', '.join(map(str, stale))} differ from {RUNS.relative_to(ROOT)};"
            " run bench/results_pages.py and commit the pages",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
