#!/usr/bin/env python3
"""A mip-concurrent log as a GAMS solve trace, the file the mipfeas benchmark
scores a solver from.

    mip-concurrent <model> --time-limit <s> --mip-rel-gap <rel-gap> --mip-abs-gap <abs-gap> \\
        --threads <n> > <log>
    solve_trace.py <log> <trc>

One file on the standard library alone, importing nothing of this project, so
a benchmark can carry a copy.  The trace's fields are `lineNum, seriesID, node,
seconds, bestFound, bestBound`, a solution or bound not known `na` and a node
count not known the last one that was, 0 before any:

- `S`, the start, at 0 s;
- `I`, a new best solution, and `T`, the race as it stands, from the rows of
  the log's live table, in its order;
- `E`, the end, from the result lines after the race.  A run killed before it
  printed them leaves none, and the trace ends at its last row.

Times are seconds on the race's clock, which starts once the model is read.  A
log from a build before the live table carries its solutions as `incumbent <s>
<objective> <worker>` lines after the result; they are read too, with node 0
and no bound, which they do not give.
"""

from __future__ import annotations

import argparse
import math
import os
import re
import sys

# A live table row (bench/README.md, The race's log): the time, objective,
# dual bound, gap and nodes, `-` for a value not known yet.  An incumbent's
# opens with its finder's letter and closes with the finder, worker and seat, so
# one that a kill cut short does not match; a heartbeat's has neither.
VALUES = r" +(\d+\.\d+) +(\S+) +(\S+) +(?:-|\S+%) +(-|\d+)"
INCUMBENT_ROW_RE = re.compile(rf"[A-Za-z*]{VALUES} +\d+ +\S.*")
HEARTBEAT_ROW_RE = re.compile(rf" {VALUES}")
# An older build's solution, and the result lines an `E` record is made of.
INCUMBENT_RE = re.compile(r"incumbent +(\d+\.\d+) +(\S+) +\d+")
# The time is printed last of the three, to the millisecond: a shorter one was
# cut by a kill, with a runner's words after it.
RESULT_RE = re.compile(r"(objective|dual bound|time(?= +\d+\.\d{3}$)) +(\S+)")

# seriesID, node, seconds, bestFound, bestBound
Record = tuple[str, str, str, str, str]


def value(text: str) -> str:
    """`text` as the log has it, `na` for a value not known or infinite."""
    return text if text != "-" and math.isfinite(float(text)) else "na"


def records(log: str) -> list[Record]:
    """The trace of the run whose output is `log`."""
    out: list[Record] = [("S", "0", "0", "na", "na")]
    # The nodes by the last row that knew them: the result lines give none.
    node = "0"
    result: dict[str, str] = {}
    # A last line without its newline was cut short by a kill: not read.
    for line in log.split("\n")[:-1]:
        incumbent = INCUMBENT_ROW_RE.fullmatch(line)
        if row := incumbent or HEARTBEAT_ROW_RE.fullmatch(line):
            seconds, found, bound, nodes = row.groups()
            node = node if nodes == "-" else nodes
            series = "I" if incumbent else "T"
            out.append((series, node, seconds, value(found), value(bound)))
        elif old := INCUMBENT_RE.fullmatch(line):
            out.append(("I", node, old[1], value(old[2]), "na"))
        elif final := RESULT_RE.fullmatch(line):
            result[final[1]] = final[2]
    if len(result) == 3:
        bounds = value(result["objective"]), value(result["dual bound"])
        out.append(("E", node, result["time"], *bounds))
    return out


def trace(name: str, recs: list[Record]) -> str:
    """The trace file of `recs` for the instance `name`."""
    lines = [
        f"* solvetrace file {name}.trc: ID = mip-concurrent Instance = {name}",
        "* fields are lineNum, seriesID, node, seconds, bestFound, bestBound",
        *(", ".join((str(i), *rec)) for i, rec in enumerate(recs, 1)),
        "* solvetrace file closed",
    ]
    return "\n".join(lines) + "\n"


def main() -> None:
    p = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    p.add_argument("log", help="mip-concurrent's standard output, saved")
    p.add_argument("trc", help="the trace to write; its name names the instance")
    args = p.parse_args()
    with open(args.log, encoding="utf-8", errors="replace") as f:
        recs = records(f.read())
    if len(recs) == 1:
        print(
            f"solve_trace.py: {args.log} has no table row and no result: not a "
            "mip-concurrent log, or a run stopped before either",
            file=sys.stderr,
        )
    name = os.path.basename(args.trc).removesuffix(".trc")
    with open(args.trc, "w", encoding="utf-8") as f:
        f.write(trace(name, recs))


if __name__ == "__main__":
    main()
