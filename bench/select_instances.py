#!/usr/bin/env python3
"""The selection rule of the feature, tuning, final and hard lists, executable.

    bench/select_instances.py feature    the 10 lines of bench/feature/instances.txt
    bench/select_instances.py tuning     the lines of bench/tuning/instances.txt
    bench/select_instances.py final      the 50 lines of bench/final/instances.txt
    bench/select_instances.py hard25 --headline-logs DIR
                                         the 25 lines of bench/hard25/instances.txt

The feature and tuning lists are drawn by one rule from the MIPFEAS
instances (the pinned harness's instances_mipfeas.txt, so the benchmark's
reference objective scores each), less the smoke list; the tuning list also less the feature
list, so tuning never sees an instance either list validates on (#41).
Per property, in the order of PROPERTIES, an instance is eligible when it
passes the property's filter, is not chosen already, and shares no MIPLIB
group with an instance already on the list, nor, for the tuning list, with
one on the smoke or feature list (group "–" is no group); the
eligible ones are ranked by the property's key, ties by name, and the first
`per list` are taken.

Common filter, every property: feasible by 60 s in both arms of
mip-heuristics' 600 s headline run (a Gap@60 in both columns of its
per-instance table), so the primal integral can tell arms apart at 60 s,
and killed in neither arm.  "Open" is a Gap@60 above 0 in some arm.

| property | filter | key, best first | feature | tuning |
|---|---|---|---|---|
| late first incumbent | open; T1st above 10 s in both arms, at most 45 s in both | larger T1st | 2 | 2 |
| general integers with nonzero lower bounds | open; gnz >= 1 | larger gnz | 2 | 2 |
| big-M | open; continuous >= 10% of columns; a big-M row | larger share of rows that are big-M | 1 | 2 |
| symmetric, timetabling | MIPLIB group in TIMETABLING | larger abs(Gap@60 all - van), then fewer columns | 1 | 1 |
| symmetric, colouring | MIPLIB group in COLOURING | the same | 1 | 0 |
| more than 1e5 columns | open; columns > 1e5 | more columns | 1 | 2 |
| proven within 60 s | Optimal in both arms at 600 s; Gap@60 = 0 in both; Gap@10 above 0 or missing in some arm; SCREEN time in [20, 45] s | larger Gap@10 (missing first) | 2 | 2 |

The tuning list has no colouring instance: COLOURING's one group,
chromaticindex, is the feature list's.  T1st is the larger of the two
arms'.  gnz counts the integer columns that are not binary and whose lower
bound is not 0, from the .mps.gz, read as HiGHS reads it: an integer column
between MARKERs is binary until a BOUNDS entry other than BV names it.  A big-M
row has a binary and a continuous column, the binary's largest coefficient
at least 1e3 times the continuous column's smallest, in magnitude.  The
headline run has no solve times, so the proof property reads SCREEN: one
recorded solve per candidate, patched HiGHS at 10 threads (the race's
count), seed 0, 60 s; the candidates are screened in rank order until the
lists are full, and the command names any that still needs a screen.

The final list, the final run's (#30), is the smoke and feature lists, so
their verdicts are rows of the final run too, and FINAL_DRAWN more, drawn
rather than chosen for a property, so the cut stays representative of
MIPFEAS: of the MIPFEAS instances on none of the three lists, sharing no
MIPLIB group with the tuning list (so tuning never sees an instance the
final run validates on) and passing the common filter, in the order of the
SHA-256 of FINAL_SALT and the name (a fixed uniform order no Python version
changes), the first FINAL_DRAWN, at most one per MIPLIB group among them.

The hard list (#124) is the HARD_COUNT MIPFEAS instances with the largest
vanilla primal integral in mip-heuristics' 600 s headline run, ties by name,
whatever list they are on: the race's hardest test against stock HiGHS.  The
integral is the benchmark's (`--formula mipfeas`: 2 for a run that never found
a solution), computed by the harness's own `mipfeas_integral` against the
benchmark's z*.  headline/tables.txt has no per-instance integral, so it is
read from that run's vanilla logs (--headline-logs: the run's
`bench/results/mipfeas/vanilla/seed0`, gitignored there), and refused unless
their shifted geometric mean is the one tables.txt reports for vanilla.  The
list is picked for vanilla's poor showing, so a paired ratio on it leans
towards the challenger.

Sources: the harness's mipfeas_optimal_objective.csv (MIPLIB 2017's
collection table: columns, group, the benchmark's z*), its
headline/tables.txt, and the .mps.gz files of the MIPLIB directory
(--data-dir, else $MIPLIB_DIR, else ~/data/miplib).  Reading every model
takes a few minutes.
"""

from __future__ import annotations

import argparse
import csv
import gzip
import hashlib
import math
import os
import sys
from concurrent.futures import ProcessPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
HARNESS = os.path.join(REPO, "build", "_deps", "mip_heuristics-src", "bench")

TIMETABLING = ("coursetimetabling", "timetabling")
COLOURING = ("chromaticindex",)
# The proof screen: seconds to proven optimality, None for not proven within
# 60 s.  Patched HiGHS 1.15.1 from the pinned mip-heuristics, threads = 10,
# random_seed = 0, time_limit = 60, one run each, October 2026, on a
# 12-thread machine under other load.
SCREEN: dict[str, float | None] = {
    "app1-1": 20.9,
    "cbs-cta": 40.8,
    "cod105": None,
    "dano3_3": 56.9,
    "decomp2": 20.1,
    "eil33-2": None,
    "ex10": 24.5,
    "hypothyroid-k1": 12.5,
    "irp": 50.6,
    "markshare_4_0": None,
    "mas76": None,
    "mushroom-best": None,
    "mzzv42z": 34.0,
    "n2seq36q": None,
    "n5-3": 31.2,
    "neos-1445765": None,
    "neos-1582420": 38.8,
    "neos-911970": 5.8,
    "neos-950242": 16.5,
    "neos-960392": 3.1,
    "nursesched-sprint02": 24.4,
    "physiciansched6-2": 9.3,
    "piperout-08": 19.2,
    "piperout-27": 31.5,
    "rmatr100-p10": None,
    "roll3000": 26.7,
    "seymour1": None,
    "uccase12": 25.1,
}
SCREEN_RANGE = (20.0, 45.0)
BIG_M_RATIO = 1e3
# The final list's draw: 50 instances with the smoke and feature lists' 20.
FINAL_SALT = "mip-concurrent final"
FINAL_DRAWN = 30
# The hard list: its length, and the headline run's time limit.
HARD_COUNT = 25
HEADLINE_LIMIT = 600.0


def gap(row: dict, arm: str, t: int) -> float | None:
    return row[f"gap{t}_{arm}"]


def common(row: dict) -> bool:
    return (
        gap(row, "all", 60) is not None
        and gap(row, "van", 60) is not None
        and not row["killed"]
    )


def is_open(row: dict) -> bool:
    return max(gap(row, "all", 60), gap(row, "van", 60)) > 0


def t1st(row: dict) -> tuple[float, float]:
    return row["t1_all"], row["t1_van"]


def late(row: dict) -> bool:
    return is_open(row) and min(t1st(row)) > 10 and max(t1st(row)) <= 45


def gap_spread(row: dict) -> float:
    return abs(gap(row, "all", 60) - gap(row, "van", 60))


def gap10(row: dict) -> float:
    gaps = [gap(row, arm, 10) for arm in ("all", "van")]
    return math.inf if None in gaps else max(gaps)


def proof_candidate(row: dict) -> bool:
    return row["optimal"] and not is_open(row) and gap10(row) > 0


def proven(row: dict) -> bool:
    t = SCREEN.get(row["name"])
    return t is not None and SCREEN_RANGE[0] <= t <= SCREEN_RANGE[1]


# name, filter, key (larger first), how many on the feature and tuning lists,
# and the evidence printed beside a pick.
PROPERTIES = (
    (
        "first incumbent",
        late,
        lambda r: max(t1st(r)),
        (2, 2),
        lambda r: f"T1st {r['t1_all']:g} / {r['t1_van']:g} s",
    ),
    (
        "general integers",
        lambda r: is_open(r) and r["gnz"] >= 1,
        lambda r: r["gnz"],
        (2, 2),
        lambda r: f"gnz {r['gnz']} of {r['general']} general integers",
    ),
    (
        "big-M",
        lambda r: is_open(r) and r["continuous"] >= 0.1 * r["cols"] and r["bigm"] > 0,
        lambda r: r["bigm"] / r["rows"],
        (1, 2),
        lambda r: (
            f"{r['bigm']} of {r['rows']} rows big-M, "
            f"{r['continuous']} of {r['cols']} columns continuous"
        ),
    ),
    (
        "timetabling",
        lambda r: r["group"] in TIMETABLING,
        lambda r: (gap_spread(r), -r["cols"]),
        (1, 1),
        lambda r: f"group {r['group']}",
    ),
    (
        "colouring",
        lambda r: r["group"] in COLOURING,
        lambda r: (gap_spread(r), -r["cols"]),
        (1, 0),
        lambda r: f"group {r['group']}",
    ),
    (
        ">1e5 columns",
        lambda r: is_open(r) and r["cols"] > 1e5,
        lambda r: r["cols"],
        (1, 2),
        lambda r: f"{r['cols']} columns",
    ),
    (
        "proven <= 60 s",
        proof_candidate,
        gap10,
        (2, 2),
        lambda r: f"screened: proven in {SCREEN[r['name']]:g} s",
    ),
)


def choose(
    rows: list[dict], which: int, held: frozenset[str] = frozenset()
) -> tuple[list[tuple[dict, str]], list[str]]:
    """The picks of list `which` (0 feature, 1 tuning) from `rows`, the
    candidates left for it, in order, with their property; and the proof
    candidates that still need a screen to fill it.  `held` are MIPLIB groups
    no pick may share: for the tuning list, the smoke and feature lists'."""
    picks: list[tuple[dict, str]] = []
    unscreened: list[str] = []
    for name, keep, key, counts, _ in PROPERTIES:
        ranked = sorted(
            (r for r in rows if common(r) and keep(r)),
            key=lambda r: (_neg(key(r)), r["name"]),
        )
        taken = 0
        for r in ranked:
            if taken == counts[which]:
                break
            chosen = {p["name"] for p, _ in picks}
            groups = ({p["group"] for p, _ in picks} | held) - {"–"}
            if r["name"] in chosen or r["group"] in groups:
                continue
            if name.startswith("proven"):
                if r["name"] not in SCREEN:
                    # The rank order decides, so nothing below an unscreened
                    # candidate can be taken before it is screened.
                    unscreened.append(r["name"])
                    break
                if not proven(r):
                    continue
            picks.append((r, name))
            taken += 1
    return picks, unscreened


def draw(rows: list[dict], held: frozenset[str]) -> list[dict]:
    """The final list's draws from `rows`: those passing the common filter
    and of no `held` group, in the salted SHA-256 order of their names, the
    first FINAL_DRAWN, at most one per MIPLIB group (group "–" is no group)."""
    picks: list[dict] = []
    groups = set(held)
    for r in sorted(
        (r for r in rows if common(r)),
        key=lambda r: hashlib.sha256(f"{FINAL_SALT} {r['name']}".encode()).hexdigest(),
    ):
        if len(picks) == FINAL_DRAWN:
            break
        if r["group"] in groups:
            continue
        picks.append(r)
        if r["group"] != "–":
            groups.add(r["group"])
    return picks


def _neg(key):
    """A key ranked larger first, for tuples too."""
    return tuple(-k for k in key) if isinstance(key, tuple) else -key


def names(path: str) -> list[str]:
    with open(path) as f:
        return [ln.split()[0] for ln in f if ln.strip() and not ln.startswith("#")]


def headline(path: str) -> dict[str, dict]:
    """The per-instance table of the headline run, by instance."""
    with open(path) as f:
        text = f.read()
    table = text.split("## Per-instance comparison: all vs vanilla", 1)[1]
    out = {}
    for line in table.splitlines()[4:]:
        if not line.strip() or line.startswith(("#", "-")):
            break
        tok = line.split()
        num = [None if v == "-" else float(v) for v in tok[1:11]]
        status = " ".join(tok[11:])
        out[tok[0]] = {
            "t1_all": num[0] if num[0] is not None else math.inf,
            "t1_van": num[1] if num[1] is not None else math.inf,
            "gap10_all": num[2],
            "gap10_van": num[3],
            "gap60_all": num[4],
            "gap60_van": num[5],
            "killed": "Killed" in status,
            "optimal": status == "Optimal Optimal",
        }
    return out


def miplib(path: str) -> dict[str, dict]:
    """Columns, binaries, integers, continuous, rows, group and the benchmark's
    z* (None for an infeasible instance), by instance."""
    with open(path, newline="") as f:
        rows = list(csv.reader(f))[1:]
    return {
        r[0]: {
            "cols": int(r[2]),
            "binaries": int(r[3]),
            "general": int(r[4]),
            "continuous": int(r[5]),
            "rows": int(r[6]),
            "group": r[9],
            "objective": number(r[10]),
        }
        for r in rows
    }


def number(text: str) -> float | None:
    try:
        return float(text)
    except ValueError:
        return None


def headline_sgm(path: str, arm: str) -> str:
    """The SGM of `arm`'s primal integral that headline/tables.txt reports
    for the full set, as printed."""
    with open(path) as f:
        section = f.read().split("## mipfeas Headline Metrics", 1)[1]
    for line in section.splitlines():
        tok = line.split()
        if tok and tok[0] == arm:
            return tok[1]
    raise ValueError(f"{path}: no {arm} row in the headline metrics")


def hard(harness: str, logs: str, names_: list[str], table: dict) -> list[tuple]:
    """(name, vanilla primal integral) of every instance in `names_`, largest
    first, ties by name, from the headline run's vanilla logs in `logs`,
    scored by the harness's own functions; dies unless their SGM is the one
    headline/tables.txt reports."""
    sys.dont_write_bytecode = True
    sys.path.insert(0, harness)
    import parse_highs_log as ph

    pis = {
        n: ph.parse_log_file(os.path.join(logs, f"{n}.log")).mipfeas_integral(
            HEADLINE_LIMIT, table[n]["objective"]
        )
        for n in names_
    }
    s = ph.MIPFEAS_SHIFT
    sgm = math.exp(sum(math.log(p + s) for p in pis.values()) / len(pis)) - s
    want = headline_sgm(os.path.join(harness, "headline", "tables.txt"), "vanilla")
    if f"{sgm:.6f}" != want:
        sys.exit(
            f"{logs}: vanilla's SGM is {sgm:.6f}, the headline run's {want}: "
            "not that run's logs"
        )
    return sorted(pis.items(), key=lambda kv: (-kv[1], kv[0]))


def scan(path: str) -> dict[str, int]:
    """gnz and big-M rows of one .mps.gz (see the module docstring)."""
    kinds: dict[str, str] = {}
    # name -> [integer, lower, upper, binary by default, has lower, has
    # upper]: as HiGHS reads an MPS file (kintegerVarsInColumnsAreBinary), an
    # integer column between MARKERs is binary until a BOUNDS entry other
    # than BV names it (see `bound`).
    cols: dict[str, list] = {}
    entries: dict[str, list[tuple[str, float]]] = {}
    section, integer = "", False
    with gzip.open(path, "rt", errors="replace") as f:
        for line in f:
            if not line.strip() or line.startswith("*"):
                continue
            tok = line.split()
            if not line[0].isspace():
                section = tok[0]
                continue
            if section == "ROWS":
                kinds[tok[1]] = tok[0]
            elif section == "COLUMNS":
                if len(tok) >= 3 and tok[1] == "'MARKER'":
                    integer = "'INTORG'" in tok[2]
                    continue
                cols.setdefault(tok[0], [integer, 0.0, math.inf, integer, False, False])
                for row, value in zip(tok[1::2], tok[2::2]):
                    if kinds.get(row, "N") != "N":
                        entries.setdefault(row, []).append((tok[0], float(value)))
            elif section == "BOUNDS" and len(tok) >= 2:
                # As HiGHS: the bound set's name may be left out, so the
                # second word is the column when it names one, else the
                # third.  A column that has no coefficient takes no part.
                at = 1 if tok[1] in cols else 2
                if len(tok) > at and tok[at] in cols:
                    value = float(tok[at + 1]) if len(tok) > at + 1 else 0.0
                    bound(cols[tok[at]], tok[0], value)
    for col in cols.values():
        if col[3]:
            col[1:3] = [0.0, 1.0]
    binary = {c for c, (i, lo, up, *_) in cols.items() if i and lo >= 0 and up <= 1}
    gnz = sum(1 for c, (i, lo, *_) in cols.items() if i and c not in binary and lo != 0)
    bigm = 0
    for row in entries.values():
        b = [abs(v) for c, v in row if c in binary and v]
        x = [abs(v) for c, v in row if not cols[c][0] and v]
        if b and x and max(b) >= BIG_M_RATIO * min(x):
            bigm += 1
    return {"gnz": gnz, "bigm": bigm}


# The BOUNDS entries that set a column's lower and its upper bound, as
# HiGHS 1.15.1's reader (HMpsFF::parseBounds) counts them.
LOWER_KINDS = frozenset(("LO", "FX", "MI", "BV", "LI", "FR"))
UPPER_KINDS = frozenset(("UP", "FX", "PL", "BV", "UI", "FR", "SI", "SC"))


def bound(col: list, kind: str, value: float) -> None:
    """Applies one BOUNDS entry to [integer, lower, upper, binary by
    default, has lower, has upper] as HiGHS 1.15.1's reader does: an entry
    that sets a bound the column already has is ignored whole (the first
    wins), every other entry but BV ends the binary default, and a negative
    UP leaves the lower bound at 0."""
    lower, upper = kind in LOWER_KINDS, kind in UPPER_KINDS
    if (lower and col[4]) or (upper and col[5]) or not (lower or upper):
        return
    col[4] |= lower
    col[5] |= upper
    col[3] = kind == "BV"
    if kind == "BV":
        col[0:3] = [True, 0.0, 1.0]
        return
    if kind in ("LI", "UI", "SI"):
        col[0] = True
    if kind in ("MI", "PL", "FR"):
        if lower:
            col[1] = -math.inf
        if upper:
            col[2] = math.inf
        return
    if lower:
        col[1] = value
    if upper:
        col[2] = value


def main() -> None:
    p = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    p.add_argument("list", choices=("feature", "tuning", "final", "hard25"))
    p.add_argument("--harness", default=HARNESS, help="the pinned harness's bench/")
    p.add_argument(
        "--data-dir",
        default=os.environ.get("MIPLIB_DIR", os.path.expanduser("~/data/miplib")),
    )
    p.add_argument(
        "--headline-logs",
        help="hard25: the headline run's vanilla logs "
        "(its bench/results/mipfeas/vanilla/seed0)",
    )
    args = p.parse_args()
    if args.list == "hard25":
        if not args.headline_logs:
            p.error("hard25 needs --headline-logs")
        table = miplib(os.path.join(args.harness, "mipfeas_optimal_objective.csv"))
        mipfeas = names(os.path.join(args.harness, "instances_mipfeas.txt"))
        ranked = hard(args.harness, args.headline_logs, mipfeas, table)
        picks = ranked[:HARD_COUNT]
        width = max(len(n) for n, _ in picks) + 2
        for rank, (n, pi) in enumerate(picks, 1):
            print(f"{n:<{width}}# {rank:2}  vanilla PI {pi:.6f}")
        # A MIPFEAS instance always has a z*, so 2 is no solution within the
        # limit (a run may still find one just past it).
        none = sum(pi == 2.0 for _, pi in picks)
        print(
            f"{none} of {HARD_COUNT} at integral 2: no vanilla solution within "
            f"{HEADLINE_LIMIT:g} s",
            file=sys.stderr,
        )
        return
    lists = {
        k: names(os.path.join(HERE, k, "instances.txt"))
        for k in ("smoke", "feature", "tuning")
    }
    exclude = set(lists["smoke"])
    if args.list != "feature":
        exclude |= set(lists["feature"])
    if args.list == "final":
        exclude |= set(lists["tuning"])
    candidates = [
        n
        for n in names(os.path.join(args.harness, "instances_mipfeas.txt"))
        if n not in exclude
    ]
    table = miplib(os.path.join(args.harness, "mipfeas_optimal_objective.csv"))
    runs = headline(os.path.join(args.harness, "headline", "tables.txt"))
    if args.list == "final":
        # The draw reads no model.
        held = frozenset(table[n]["group"] for n in lists["tuning"]) - {"–"}
        picks = draw([{"name": n, **table[n], **runs[n]} for n in candidates], held)
        lines = [
            *((n, "smoke") for n in lists["smoke"]),
            *((n, "feature") for n in lists["feature"]),
            *((r["name"], f"drawn    group {r['group']}") for r in picks),
        ]
        width = max(len(n) for n, _ in lines) + 2
        for n, source in lines:
            print(f"{n:<{width}}# {source}")
        if len(picks) < FINAL_DRAWN:
            print(f"only {len(picks)} of {FINAL_DRAWN} draws", file=sys.stderr)
            sys.exit(1)
        return
    paths = [os.path.join(args.data_dir, f"{n}.mps.gz") for n in candidates]
    with ProcessPoolExecutor() as pool:
        scanned = list(pool.map(scan, paths))
    rows = [
        {"name": n, **table[n], **runs[n], **s}
        for n, s in zip(candidates, scanned, strict=True)
    ]
    # The tuning list shares no group with the lists it is held out from.
    held = (
        frozenset(table[n]["group"] for n in exclude)
        if args.list == "tuning"
        else frozenset()
    )
    picks, unscreened = choose(rows, 0 if args.list == "feature" else 1, held)
    evidence = {name: show for name, _, _, _, show in PROPERTIES}
    width = max(len(r["name"]) for r, _ in picks) + 2
    for r, prop in picks:
        print(f"{r['name']:<{width}}# {prop:<18}{evidence[prop](r)}")
    if unscreened:
        print(f"needs a screen, in this order: {' '.join(unscreened)}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
