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
# Each page and the marker blocks it must carry: a page that lost one fails,
# so a hand-typed table cannot pass the check.
PAGES = {
    ROOT / "README.md": ("results",),
    ROOT / "docs" / "results.md": ("results", "per-instance"),
}
DEFAULT_HARNESS = ROOT / "build" / "_deps" / "mip_heuristics-src" / "bench"
# The race's arm and the comparator, as stages.py names them.
RACE, HIGHS = "stage4", "vanilla"
# The run the pages show: HiGHS v1.16.1, the race's CUDA build.
RUN = "147"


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


def add_run(path: Path, tree_runs: Path, run: str) -> None:
    """Append a results tree's `runs.csv` to the extract as run `run`."""
    with path.open(newline="") as f:
        reader = csv.reader(f)
        header = next(reader)
        if any(row[0] == run for row in reader):
            sys.exit(f"results_pages: {path} already has run {run}")
    with tree_runs.open(newline="") as f:
        reader = csv.reader(f)
        if ["run", *next(reader)] != header:
            sys.exit(f"results_pages: {tree_runs}'s columns are not {path}'s")
        rows = [[run, *row] for row in reader]
    with path.open("a", newline="") as f:
        csv.writer(f, lineterminator="\n").writerows(rows)


def summary(ar: ModuleType, runs: dict[str, dict[str, dict[str, str]]]) -> str:
    """The aggregate table: the paired primal-integral ratio, feasible counts
    and each arm's median busy threads (CPU time over wall time)."""
    instances = sorted(runs[RACE])
    if sorted(runs[HIGHS]) != instances:
        sys.exit("results_pages: the two arms ran different instances")
    race = [float(runs[RACE][i]["primal_integral"]) for i in instances]
    highs = [float(runs[HIGHS][i]["primal_integral"]) for i in instances]
    st = ar.paired(race, highs, ar.MIPFEAS_SHIFT)
    feasible = [
        sum(runs[arm][i]["feasible"] == "True" for i in instances)
        for arm in (RACE, HIGHS)
    ]
    busy = []
    for arm in (RACE, HIGHS):
        measured = [runs[arm][i]["busy_threads"] for i in instances]
        if "" in measured:
            sys.exit(f"results_pages: a {arm} run has no busy_threads")
        busy.append(statistics.median(map(float, measured)))
    return (
        "| Instances | n | Primal-integral ratio | 95% CI | Better / tied / worse "
        "| Feasible: race / HiGHS | Busy threads: race / HiGHS |\n"
        "|---|---|---|---|---|---|---|\n"
        f"| Hardest `mipfeas` | {st.n} | {st.ratio:.3f} | [{st.ci_lo:.3f}, {st.ci_hi:.3f}] "
        f"| {st.better} / {st.tied} / {st.worse} | {feasible[0]} / {feasible[1]} "
        f"| {busy[0]:.1f} / {busy[1]:.1f} |\n"
    )


def per_instance(runs: dict[str, dict[str, dict[str, str]]]) -> str:
    """One row per instance: each arm's primal integral and first solution."""

    def first(row: dict[str, str]) -> str:
        return f"{float(row['t_first']):.1f}" if row["feasible"] == "True" else "-"

    lines = [
        "| Instance | Primal integral: race | HiGHS | First solution [s]: race | HiGHS |",
        "|---|---|---|---|---|",
    ]
    for i in sorted(runs[RACE]):
        r, h = runs[RACE][i], runs[HIGHS][i]
        lines.append(
            f"| `{i}` | {float(r['primal_integral']):.3f} | {float(h['primal_integral']):.3f} "
            f"| {first(r)} | {first(h)} |"
        )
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
        "--run", help="the appended run's name: the issue that reported it"
    )
    args = parser.parse_args()
    if (args.add is None) != (args.run is None):
        parser.error("--add and --run go together")
    if args.add is not None:
        add_run(RUNS, args.add, args.run)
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
