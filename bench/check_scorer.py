#!/usr/bin/env python3
"""The hard list's committed primal integrals against the mipfeas benchmark's
own scorer, by hand (bench/README.md, The benchmark's solve trace):

    uv run --no-project --with pandas bench/check_scorer.py <create_primalintegral.py> \\
        --run <run> --config <arm> [--logs <tree>/<arm>/seed0]

Each solve of `--run` and `--config` in bench/hard25/runs.csv becomes a solve
trace, from its log in `--logs` through bench/solve_trace.py or, without it,
from bench/hard25/traces.csv; the scorer's function scores it at the hard
run's 600 s, and the result is compared with the committed row.  A `scip` run
is scored on the solutions SCIP returned, as the committed rows are.  The
scorer is downloaded, never copied here, and needs pandas.  Exits 1 when an
instance differs by more than the rows' 6-decimal rounding.
"""

from __future__ import annotations

import argparse
import csv
import math
import os
import sys
import tempfile
from types import SimpleNamespace

sys.dont_write_bytecode = True
import solve_trace  # noqa: E402
import stages  # noqa: E402

HARD25 = os.path.join(stages.REPO, "bench", "hard25")


def rows(name: str, run: str, config: str) -> list[dict[str, str]]:
    with open(os.path.join(HARD25, name), newline="") as f:
        return [
            r for r in csv.DictReader(f) if (r["run"], r["config"]) == (run, config)
        ]


def committed_records(
    events: list[dict[str, str]], scip: bool
) -> list[solve_trace.Record]:
    """A solve's rows of traces.csv as a solve trace's records."""
    end = next((e for e in events if e["event"] == "end"), None)
    run = SimpleNamespace(
        primal_bound=float(end["primal"]) if end and end["primal"] else math.inf,
        incumbents=[
            SimpleNamespace(time=float(e["time"]), objective=float(e["primal"]))
            for e in events
            if e["event"] == "incumbent"
        ],
        killed=end is None,
    )
    if scip:
        # The report's rule, which reads the sense off SCIP's log: every model
        # of the hard list minimizes.
        made = SimpleNamespace(
            Incumbent=lambda time, objective, *_: SimpleNamespace(
                time=time, objective=objective
            )
        )
        with tempfile.NamedTemporaryFile("w", suffix=".log") as log:
            log.write("  Objective : minimize\n")
            log.flush()
            stages.scip_as_returned(made, run, log.name)
    recs = [("S", "0", "0", "na", "na")]
    recs += [("I", "0", repr(i.time), repr(i.objective), "na") for i in run.incumbents]
    if end:
        recs.append(("E", "0", end["time"], end["primal"] or "na", end["dual"] or "na"))
    return recs


def main() -> None:
    p = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    p.add_argument("scorer", help="a downloaded create_primalintegral.py")
    p.add_argument("--run", required=True, help="the run in bench/hard25/runs.csv")
    p.add_argument("--config", required=True, help="its arm")
    p.add_argument("--logs", help="directory of the arm's <instance>.log files")
    args = p.parse_args()
    directory, module = os.path.split(os.path.abspath(args.scorer))
    scorer = stages.import_harness(directory, module.removesuffix(".py"))
    runs = rows("runs.csv", args.run, args.config)
    if not runs:
        sys.exit(f"no run {args.run} of {args.config} in {HARD25}/runs.csv")
    events = rows("traces.csv", args.run, args.config)
    differ = []
    largest = 0.0
    for row in runs:
        name = row["instance"]
        if args.logs:
            with open(os.path.join(args.logs, f"{name}.log"), errors="replace") as f:
                recs = solve_trace.records(f.read())
        else:
            own = [e for e in events if e["instance"] == name]
            recs = committed_records(own, args.config == stages.SCIP_ARM)
        with tempfile.TemporaryDirectory() as tmp:
            trc = os.path.join(tmp, f"{name}.trc")
            with open(trc, "w") as f:
                f.write(solve_trace.trace(name, recs))
            got, _ = scorer.calculate_primal_integral(trc, float(row["reference"]), 600)
        difference = abs(got - float(row["primal_integral"]))
        if difference > 1e-6:
            differ.append(f"{name}: {got:.6f}, committed {row['primal_integral']}")
        else:
            largest = max(largest, difference)
    print(
        f"run {args.run}, {args.config}: {len(runs) - len(differ)} of {len(runs)} "
        f"instances match, the largest difference among them {largest:.1e}"
    )
    print(*differ, sep="\n", end="\n" if differ else "")
    sys.exit(1 if differ else 0)


if __name__ == "__main__":
    main()
