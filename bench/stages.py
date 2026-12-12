#!/usr/bin/env python3
"""Per-stage benchmark: Stage 0's HiGHS arms and the race's arms, one tree.

A thin driver over mip-heuristics' benchmark harness, taken from the pinned
dependency (never copied into this repository):

    bench/stages.py run      run the arms into a results tree (resumable)
    bench/stages.py run --dry-run   print the commands, run nothing
    bench/stages.py report   score every arm in a tree side by side
    bench/stages.py import-cuopt <run> --output <tree>   add a cuOpt run

Arms: `vanilla` and `all` are Stage 0's unpatched and patched HiGHS, at the
default race's thread count (`--workers` + 2), run by the harness's own
`run_benchmark.py`.  The race arms (`stage1` ... `stage4-noexchange`, see
RACE_ARMS) run `mip-concurrent`, whose incumbent trace this driver turns into
the harness's own `SolveResult`, so every arm is scored by the same harness
functions.  `<stage>-aa` repeats a stage's main arm from the same binary
under a second label: the A/A control.  `scip` (named only, never a
suite's default) is SCIP's concurrent solve at the HiGHS arms' threads,
through bench/scip/scip_trace.cpp (`--scip`), which prints the race's
result lines, incumbent trace included.  `cuopt` is NVIDIA cuOpt's MIP
solver, run outside this driver and only reported: `import-cuopt` lays its
logs and CPU records out as a tree's arm, and `report` reads its own log.

Four suites: `smoke` (default), the 10 instances of bench/smoke/instances.txt
at 60 s and seeds 0-4, run at every stage; `feature`, the 10 instances of
bench/feature/instances.txt, chosen for the property each feature needs, at
the same limit and seeds; `final`, the 50 instances of
bench/final/instances.txt (both lists and 30 drawn from MIPFEAS) at the same
limit, seeds 0-2, each stage's main arm, Stage 1's ablations, Stage 4's
bound-sharing ablation and A/A twin, run once at the last stage; and
`hard25`, the 25 instances of bench/hard25/instances.txt (the MIPFEAS
instances stock HiGHS did worst on) at 600 s, seed 0, `vanilla` against
`stage4` at 16 threads (`--workers 14`).

Before the first solve `run` checks every binary, the MIPLIB directory and
the instance list, then stages the binaries and the harness at the pinned
commit into `<output>/_harness/`.  `pre-push` runs `rm -rf build`, and a
campaign that ran binaries and scripts out of `build/` would lose them
mid-run; the staged copies also pin which binary each arm was measured with,
and a resume refuses an arm whose binary changed.

Every arm gets the same threads per solve: a race is `--workers` + 2
threads (before mip-concurrent #67, `--workers` HiGHS seats plus LocalMIP
and FJ; since, `--threads`, the first entries of its portfolio's priority
list), and the HiGHS arms run with `threads` set to that sum, so a single HiGHS and the race are compared at
equal threads.  Equal threads are not always equal busy threads: a race
and a HiGHS arm (HiGHS's defaults, so its parallel tree search, mip-concurrent
#116) keep every thread busy, and an ablation without the heuristic
workers two fewer, and a CUDA build's `all` on a host with a visible GPU
two more (mip-heuristics' long-lived threads, #145); the manifest
records each arm's busy threads, `run` measures every solve's CPU time, and `report` labels the pairs that differ.  `--pin` pins every
solve to one CPU per physical core.

Runs are interleaved: per instance and seed, the harness's arms (a
harness process each) and then each race arm, rotated by the seed, so
slow drift falls on every arm alike; `--jobs` solves at a time, 1 by default, so each solve has
the machine to itself.  `report` adds each compared pair's paired
log-ratio of the primal integral with the harness's interval.  See
bench/README.md.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import contextlib
import csv
import fcntl
import functools
import hashlib
import importlib
import io
import json
import math
import os
import platform
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tarfile
import threading
import time
from collections import Counter
from collections.abc import Callable
from datetime import datetime, timezone
from statistics import median
from types import ModuleType
from typing import Any

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_VANILLA = "/usr/local/bin/highs"
DEFAULT_LOCK = "/tmp/bench.lock"
# Harness config names: `vanilla` is the unpatched binary, `all` sets no
# option on the patched one and so runs its shipped defaults.  In this order,
# as the harness runs them.
HARNESS_ARMS = ("all", "vanilla")
# Race arms: mip-concurrent's flags beyond the model, the limit, the thread
# count and --seed.  Every race runs --workers + 2 threads: before #67 the
# --workers seats (from Stage 3 on the last of them an LNS worker) plus one
# LocalMIP and one FJ thread; since, the portfolio's first --workers + 2
# entries (`race_command`).
STAGE_ARMS = {
    "stage1": (),
    "stage1-noexchange": ("--no-exchange", "--no-heuristics"),
    "stage1-noheur": ("--no-heuristics",),
    "stage2": (),
    "stage3": (),
    "stage4": (),
    "stage4-nobounds": ("--no-bound-sharing",),
    "stage4-alldual": ("--confine-dual-reductions",),
    "stage4-lnsold": ("--lns-min-improve", "0", "--no-lns-pool-bounds"),
    "stage4-lnslive": ("--lns-live-cutoff",),
    "stage4-import3": ("--import-tries", "3"),
    "stage4-noperm": ("--no-permute-rows",),
    "stage4-dualimport": ("--dual-worker-import-only",),
    "stage4-intbounds": ("--integer-bounds-only",),
    "stage4-importany": ("--bound-import-any",),
    "stage4-nosolx": ("--no-solution-exchange",),
    "stage4-noexchange": ("--no-exchange",),
    "stage4-noseatls": ("--no-seat-local-search",),
    "stage4-nohpresolve": ("--no-heuristic-presolve",),
    "stage4-xrestart": ("--crossover-restarts",),
    "stage4-lnswait": ("--no-lns-least-violated-start",),
    # mip-concurrent #67: the split before the seat plan, 7 HiGHS seats, LNS,
    # LocalMIP and FJ, as a portfolio of the plan's binary.
    "stage4-split7": ("--config", os.path.join(REPO, "bench", "configs", "split7.txt")),
    # mip-concurrent #61: HiGHS's repair LP for imports that do not map.
    "stage4-repair": ("--repair-imports",),
    # mip-concurrent #76: RINS and local branching in the LNS bandit.
    "stage4-lnsext": ("--lns-extended-operators",),
    # mip-concurrent #53: depth-first-like seats with their own child rules.
    "stage4-dfs": ("--dfs-seats",),
    # mip-concurrent #89: the seats' LocalMIP patience before SCIP's 10% cut
    # in violated rows counted as progress.
    "stage4-lmbest": ("--no-local-mip-violation-patience",),
    # mip-concurrent #92: FJ while the seats presolve (cuOpt's early FJ), on
    # the first LocalMIP entry's thread, which then runs LocalMIP from a
    # perturbed start.
    "stage4-earlyfj": ("--early-fj",),
    # mip-concurrent #93: IPX and PDLP race the root LP on two more threads,
    # and the first optimal basis goes to every seat's first root LP.
    "stage4-rootlp": ("--root-lp-race", "on"),
    # mip-concurrent #117: each HiGHS seat searches on 2 or 4 threads (HiGHS's
    # parallel tree search), in the same W + 2 threads, so fewer seats.
    "stage4-seat2": ("--seat-threads", "2"),
    "stage4-seat4": ("--seat-threads", "4"),
}
# The A/A control: a stage's main arm under a second label, `<arm>-aa`, with
# the same flags and the same binary (a stage's arms share one), at an offset
# seed (AA_SEED_OFFSET), so the pair's difference is the noise two arms see.
AA_SUFFIX = "-aa"
RACE_ARMS = {
    name: flags
    for arm, flags in STAGE_ARMS.items()
    for name in ((arm,) if "-" in arm else (arm, arm + AA_SUFFIX))
}
# SCIP's concurrent solve (mip-concurrent #155): bench/scip/scip_trace.cpp, a
# driver over a SCIP release that solves as `scip -t <threads>` with
# `concurrentopt` does and prints the race's result lines and incumbent
# trace, so the race's parser reads it.  Like `vanilla`, its binary is never
# staged (`--scip`, held to its sha256 on resume); it runs at the HiGHS arms'
# threads, and only when named.
SCIP_ARM = "scip"
# NVIDIA cuOpt's MIP solver (mip-concurrent #157), GPU heuristics beside a CPU
# branch-and-bound: report only.  `run` has no runner for it; a run made
# outside (`cuopt_cli`, its log file and `/usr/bin/time -v`'s record per
# solve) enters a tree through `import-cuopt`, and `report` reads its logs
# with `parse_cuopt_log`.
CUOPT_ARM = "cuopt"
# The same solves with the solver clock's times moved by each run's clock
# offset, so that they count from the end of the model read as every other
# arm's do (#164): a second reading of the `cuopt` arm's logs, not runs of its
# own, there when every log has an offset record (`import-cuopt`).
CUOPT_ALIGNED_ARM = "cuopt-aligned"
CUOPT_ARMS = (CUOPT_ARM, CUOPT_ALIGNED_ARM)
ARMS = ("vanilla", "all", *RACE_ARMS, SCIP_ARM, *CUOPT_ARMS)
# The arms `run` runs.
RUN_ARMS = tuple(a for a in ARMS if a not in CUOPT_ARMS)
# The arms that run a binary in place, from a flag, never staged into the tree.
UNSTAGED_ARMS = ("vanilla", SCIP_ARM)
# The arms whose logs carry their own incumbent trace, read here rather than
# by the harness: the race's result lines (a race, scip) or cuOpt's log.
TRACED_ARMS = (*RACE_ARMS, SCIP_ARM, *CUOPT_ARMS)
# The pairs `report` compares by default, numerator first, where the tree
# has both: what each stage's arms were added to isolate (bench/README.md),
# each stage against the one before, and the A/A controls.  A later stage
# adds its own.
COMPARISONS = (
    ("all", "vanilla"),
    ("stage1", "all"),
    ("stage1-noheur", "stage1-noexchange"),
    ("stage1", "stage1-noheur"),
    ("stage2", "stage1"),
    ("stage3", "stage2"),
    ("stage4", "stage3"),
    ("stage4", "stage4-nobounds"),
    ("stage4", "stage4-alldual"),
    ("stage4", "stage4-lnsold"),
    ("stage4-lnslive", "stage4"),
    ("stage4", "stage4-import3"),
    ("stage4", "stage4-noperm"),
    ("stage4", "stage4-dualimport"),
    ("stage4", "stage4-intbounds"),
    ("stage4", "stage4-importany"),
    ("stage4", "stage4-nosolx"),
    ("stage4", "stage4-noexchange"),
    ("stage4", "stage4-noseatls"),
    ("stage4", "stage4-nohpresolve"),
    ("stage4", "stage4-xrestart"),
    ("stage4", "stage4-lnswait"),
    ("stage4", "stage4-split7"),
    ("stage4-repair", "stage4"),
    ("stage4-lnsext", "stage4"),
    ("stage4-dfs", "stage4"),
    ("stage4", "stage4-lmbest"),
    ("stage4-earlyfj", "stage4"),
    ("stage4-rootlp", "stage4"),
    ("stage4-seat2", "stage4"),
    ("stage4-seat4", "stage4"),
    # The hard run (#124): the race against stock HiGHS.
    ("stage4", "vanilla"),
    # And against SCIP's concurrent solve (#155).
    ("stage4", SCIP_ARM),
    (SCIP_ARM, "vanilla"),
    # And against cuOpt (#157).
    ("stage4", CUOPT_ARM),
    (CUOPT_ARM, "vanilla"),
    # The same on the common clock (#164).
    ("stage4", CUOPT_ALIGNED_ARM),
    (CUOPT_ALIGNED_ARM, "vanilla"),
    *((arm, arm + AA_SUFFIX) for arm in STAGE_ARMS if "-" not in arm),
)
# An A/A twin runs at seed + this, so its difference from its arm includes
# what a different seed changes, as the difference between two arms does.
AA_SEED_OFFSET = 1000
# What `run` runs by default: Stage 0's arms and the newest stage's, the one
# today's build is.  An earlier stage's arms run only when named, from that
# stage's build (--build-dir), so a build never lands under an older stage's
# label.
NEWEST_STAGE = list(RACE_ARMS)[-1].split("-", 1)[0]
DEFAULT_RUN_ARMS = (
    "vanilla",
    "all",
    *(a for a in RACE_ARMS if a.split("-", 1)[0] == NEWEST_STAGE),
)
HEURISTIC_THREADS = 2
# The side root LP race's threads (`kRootLpRaceThreads` in src/portfolio.h):
# a race arm that turns it on keeps them busy beyond its own while its seats
# are at their roots (`root_lp_threads`).
ROOT_LP_RACE_THREADS = 2
# The long-lived CPU heuristic threads mip-heuristics' HiGHS patch starts
# beside branch and bound for the whole solve in a CUDA build where CUDA
# finds a device when the options are made (`mip_heuristic_long_lived_threads`
# defaults to 0/2 there, `heuristics::long_lived_gpu_default()`): `all` runs
# HiGHS's defaults, so it keeps them busy beyond its `threads` (#145).  A
# race arm's seats start from the CPU defaults and run none.
CUDA_LONG_LIVED_THREADS = 2
# The share of the time limit past which an instance's root LP bounds it
# (`print_root_lp`, #98): 10%, 6 s of the smoke run's 60.
ROOT_LP_BOUND_SHARE = 0.1
# Where Linux describes its CPUs: topology, and the frequency policy.
CPU_SYSFS = "/sys/devices/system/cpu"
DEFAULT_WORKERS = 8
DEFAULT_JOBS = 1
SUITES = {
    # Five seeds: one seed of ten instances cannot tell a stage's effect from
    # run-to-run noise (#39).  Seed 0 is the first, so a tree run at seed 0
    # alone is the first fifth of it.
    "smoke": {
        "instances": os.path.join(REPO, "bench", "smoke", "instances.txt"),
        "time_limit": 60.0,
        "output": os.path.join(REPO, "bench", "results", "smoke"),
        "seeds": [0, 1, 2, 3, 4],
        "arms": list(DEFAULT_RUN_ARMS),
    },
    # Chosen per feature (bound sharing, the heuristic workers' start-up,
    # large models, proofs), which the smoke list barely exercises (#41);
    # measured as the smoke list is, into a tree of its own.
    "feature": {
        "instances": os.path.join(REPO, "bench", "feature", "instances.txt"),
        "time_limit": 60.0,
        "output": os.path.join(REPO, "bench", "results", "feature"),
        "seeds": [0, 1, 2, 3, 4],
        "arms": list(DEFAULT_RUN_ARMS),
    },
    # The final run (#30, run as #81), in place of the 233 MIPFEAS instances
    # at 600 s: both lists and 30 drawn instances at the smoke limit, seeds
    # 0-2 (Simon, 2026-10-30), each stage's main arm, Stage 1's ablations,
    # Stage 4's bound-sharing ablation and the newest stage's A/A twin.  The
    # default questions (#63's and #67's arms) are settled by the tuning run
    # (#86), and Stage 4's no-exchange ablations (`stage4-nosolx`,
    # `stage4-noexchange`) are not repeated: the design cites ReXi's (Mexi & Rehfeldt, arXiv:2609.05954, Table 2) (#88).
    # The earlier stages' arms are staged from their own builds first
    # (`check_unnamed_stages`).
    "final": {
        "instances": os.path.join(REPO, "bench", "final", "instances.txt"),
        "time_limit": 60.0,
        "output": os.path.join(REPO, "bench", "results", "final"),
        "seeds": [0, 1, 2],
        "arms": [
            "vanilla",
            "all",
            "stage1",
            "stage1-noexchange",
            "stage1-noheur",
            "stage2",
            "stage3",
            "stage4",
            "stage4-aa",
            "stage4-nobounds",
        ],
    },
    # The hard run (#124, in place of the final run): the race against stock
    # HiGHS at equal threads on the 25 MIPFEAS instances vanilla did worst on
    # in mip-heuristics' 600 s headline run, at that run's limit and its 16
    # threads (`--workers 14`: HiGHS's `threads`, and the race's first 16
    # portfolio entries, its seats single-threaded).
    "hard25": {
        "instances": os.path.join(REPO, "bench", "hard25", "instances.txt"),
        "time_limit": 600.0,
        "output": os.path.join(REPO, "bench", "results", "hard25"),
        "seeds": [0],
        "arms": ["vanilla", "stage4"],
        "workers": 14,
        # `all` is not in the tree: wins count against stock HiGHS.
        "reference": "vanilla",
    },
}
# What `run` stages from the pinned mip-heuristics tree: the harness, and the
# HiGHS tag file `run_benchmark.py` checks the vanilla binary's version against.
HARNESS_PATHS = ("bench", "cmake/FetchHiGHS.cmake")
PIN_RE = re.compile(r"^set\(MIP_HEURISTICS_SHA\s+([0-9a-f]{40})\)", re.MULTILINE)
# The race's output lines this driver reads (src/cli.h documents them).
RACE_LINE_RE = re.compile(r"^(status|objective|dual bound|gap|time)\s+(.*)$")
# A new best objective of the race, its time, objective and worker read by
# `race_incumbents`.  A row of the live table opens with its source's letter,
# `<a letter or *> <s> <objective> <dual bound> <gap> <nodes> <worker> <seat>`
# (a heartbeat row has no letter and no finder), a value not known yet `-`;
# the seat closes it, so a row a kill cut short of its seat does not match.  A
# build from before the table, and the SCIP driver, print `incumbent <s>
# <objective> <worker>` at the end.
RACE_ROW_RE = re.compile(
    r"^[A-Za-z*] +([\d.]+) +(\S+) +\S+ +\S+ +\S+ +(\d+) +\S.*$", re.MULTILINE
)
INCUMBENT_RE = re.compile(r"^incumbent +(\S+) +(\S+) +(\d+)$", re.MULTILINE)
# The SCIP driver's lines after the race's (bench/scip/scip_trace.cpp).
SCIP_PRESOLVE_RE = re.compile(r"^presolve\s+(\S+)$", re.MULTILINE)
SCIP_CHECK_RE = re.compile(r"^trace check (\S+)$", re.MULTILINE)
# SCIP's own problem statistics: the objective sense, which the race's lines
# do not carry.
SCIP_SENSE_RE = re.compile(r"^\s*Objective\s*:\s*(minimize|maximize)", re.MULTILINE)
# A HiGHS worker's exchange cost: `overhead <worker> <cutoff s> <import s> <run s>`.
# Polls that find the pool unchanged (one atomic load each) are not timed.
OVERHEAD_RE = re.compile(r"^overhead\s+\d+\s+(\S+)\s+(\S+)\s+(\S+)$", re.MULTILINE)
# Every worker's whole exchange time (a build that times the whole exchange):
# `exchtime <worker> <publish s> <pool read s> <total s> <wall s>`; the
# race's setup, from its start until its workers start: `setup <s>`; and
# when each HiGHS worker began its search (presolve, setup, trivial
# heuristics and the mip-heuristics pre-root chain done; root node
# starting), in seconds since the race started, `-` for one that never did:
# `search <worker> <s | ->`.
EXCHTIME_RE = re.compile(r"^exchtime\s+\d+\s+\S+\s+\S+\s+(\S+)\s+(\S+)$", re.MULTILINE)
SETUP_RE = re.compile(r"^setup\s+(\S+)$", re.MULTILINE)
SEARCH_RE = re.compile(r"^search\s+\d+\s+(\S+)$", re.MULTILINE)
# The seconds a HiGHS worker's engine spent adopting the upper limit its
# imports and cutoffs improved, in neither the overhead nor the exchtime
# lines (a build from #87 on): `adopt <worker> <s>`.
ADOPT_RE = re.compile(r"^adopt\s+\d+\s+(\S+)$", re.MULTILINE)
# The race costs the overhead table reports, in its row order, each with
# the format of its median and maximum.
RACE_COSTS = (
    ("cutoff and import share", ".4%"),
    ("whole exchange share", ".4%"),
    ("adoption share", ".4%"),
    ("setup (s)", ".3f"),
    ("time to search (s)", ".3f"),
)
# An LNS worker's neighbourhoods by operator (a build from Stage 3 on):
# `lns <worker> <operator> <tried> <improved> <no-better> <limit>`.
LNS_RE = re.compile(
    r"^lns\s+(\d+)\s+(\S+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)$", re.MULTILINE
)
LNS_OPERATORS = ("mutation", "crossover", "rins", "local-branching")
# Bound sharing (a build from Stage 4 on): a HiGHS worker's
# `bounds <worker> <exported> <imported> <infeasible> <export s> <import s>`,
# and the pool's `boundpool <publishes> <tightenings> <pulls> <locks> <waits>
# <blocked s>`.
BOUNDS_RE = re.compile(
    r"^bounds\s+\d+\s+(\d+)\s+(\d+)\s+\d+\s+\S+\s+\S+$", re.MULTILINE
)
BOUNDPOOL_RE = re.compile(
    r"^boundpool\s+\d+\s+\d+\s+\d+\s+\d+\s+\d+\s+(\S+)$", re.MULTILINE
)
# Every worker's thread time (a build with per-worker CPU times):
# `cpu <worker> <cpu s> <wall s>`.
CPU_RE = re.compile(r"^cpu\s+\d+\s+(\S+)\s+(\S+)$", re.MULTILINE)
# The process's CPU over the race (a build with multi-threaded seats, #118),
# which counts the engine threads the `cpu` lines miss: `racecpu <cpu s>`.
RACE_CPU_RE = re.compile(r"^racecpu\s+(\S+)$", re.MULTILINE)
RACE_TIME_RE = re.compile(r"^time\s+(\S+)$", re.MULTILINE)
# The race's status, as HiGHS's Solving report words it, so the harness's
# status rules (time limit, optimal) read a race as they read HiGHS.
RACE_STATUS = {
    "optimal": "Optimal",
    "infeasible": "Infeasible",
    "unbounded": "Unbounded",
    "unbounded or infeasible": "Primal infeasible or unbounded",
    "time limit": "Time limit reached",
    "interrupted": "Interrupted",
    "error": "Error",
}


def die(msg: str) -> None:
    sys.exit(f"stages: {msg}")


def warn(msg: str) -> None:
    print(f"stages: warning: {msg}", file=sys.stderr)


def sha256(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def pinned_sha() -> str:
    with open(os.path.join(REPO, "CMakeLists.txt")) as f:
        m = PIN_RE.search(f.read())
    if not m:
        die("no 40-character MIP_HEURISTICS_SHA in CMakeLists.txt")
    return m.group(1)


def git(*args: str) -> str:
    return subprocess.run(
        ["git", *args], check=True, capture_output=True, text=True
    ).stdout.strip()


def build_source(build_dir: str, pin: str) -> str:
    """The fetched mip-heuristics tree of a configured build, at the pin."""
    src, head = fetched_source(build_dir)
    if head != pin:
        die(
            f"mip-heuristics source at {src} is at {head}, "
            f"CMakeLists.txt pins {pin}; reconfigure and rebuild"
        )
    return src


def fetched_source(build_dir: str) -> tuple[str, str]:
    """A configured build's fetched mip-heuristics tree and its commit."""
    src = os.path.join(build_dir, "_deps", "mip_heuristics-src")
    if not os.path.isdir(build_dir):
        die(f"no configured build at {build_dir}; run: cmake -B build ...")
    if not os.path.isdir(src):
        die(
            f"no fetched mip-heuristics source at {src}; "
            "configure the build first: cmake -B build ..."
        )
    head = subprocess.run(
        ["git", "-C", src, "rev-parse", "HEAD"],
        capture_output=True,
        text=True,
        check=False,
    ).stdout.strip()
    if not head:
        die(f"mip-heuristics source at {src} is no git checkout; reconfigure")
    return src, head


def build_checkout(build_dir: str) -> dict[str, object]:
    """The state, now, of the checkout a configured build was configured
    from: a stage's build keeps its own worktree, left at its commit."""
    with (
        contextlib.suppress(OSError),
        open(os.path.join(build_dir, "CMakeCache.txt")) as f,
    ):
        for ln in f:
            if ln.startswith("CMAKE_HOME_DIRECTORY:INTERNAL="):
                home = ln.split("=", 1)[1].strip()
                try:
                    return checkout_state(home)
                except subprocess.CalledProcessError:
                    die(f"{build_dir} was configured from {home}, no git checkout now")
    die(f"no CMakeCache.txt naming its source in {build_dir}")


def build_cuda(build_dir: str) -> bool:
    """Whether a configured build built mip-heuristics with CUDA (the root
    CMakeLists.txt's MIP_CONCURRENT_CUDA_BUILD); a build from before the
    switch never did."""
    with (
        contextlib.suppress(OSError),
        open(os.path.join(build_dir, "CMakeCache.txt")) as f,
    ):
        for ln in f:
            if ln.startswith("MIP_CONCURRENT_CUDA_BUILD:INTERNAL="):
                return ln.split("=", 1)[1].strip() == "ON"
    return False


def gpu_device() -> str | None:
    """The GPU CUDA would give a process started here, by nvidia-smi's name
    for it, honouring CUDA_VISIBLE_DEVICES (its first entry; a UUID is kept
    as is); None when there is none or the variable hides every device.
    nvidia-smi numbers devices in PCI order and CUDA fastest first, so on a
    host of mixed GPUs the name may be another device's; the protocol's
    hosts have one GPU.  It records what is visible, not that the race used
    it: a seat's own options can turn the arm off."""
    visible = os.environ.get("CUDA_VISIBLE_DEVICES")
    first = None if visible is None else visible.split(",")[0].strip()
    if first is not None and (not first or first.startswith("-")):
        return None
    try:
        out = subprocess.run(
            ["nvidia-smi", "--query-gpu=index,name", "--format=csv,noheader"],
            capture_output=True,
            text=True,
            check=False,
            timeout=30,
        ).stdout
    except (OSError, subprocess.TimeoutExpired):
        return None
    names = dict(
        (i.strip(), n.strip())
        for i, n in (ln.split(",", 1) for ln in out.splitlines() if "," in ln)
    )
    if not names:
        return None
    if first is None:
        return next(iter(names.values()))
    if first in names:
        return names[first]
    # A device UUID (`GPU-…`, `MIG-…`) is kept as given; CUDA reads anything
    # else it cannot match as no device.
    return first if first.startswith(("GPU-", "MIG-")) else None


def built_binary(build_dir: str, arm: str) -> str:
    """The binary a configured build provides for a new `arm`."""
    if arm == "all":
        path, what = os.path.join(build_dir, "bin", "highs"), "patched binary"
    else:
        path, what = os.path.join(build_dir, "mip-concurrent"), "race binary"
    if not os.access(path, os.X_OK):
        die(f"no {what} at {path}; build first: cmake --build build")
    return path


def import_harness(bench: str, module: str) -> ModuleType:
    """A module of the pinned harness, imported from where it lies."""
    sys.path.insert(0, bench)
    return importlib.import_module(module)


def read_sysfs(path: str) -> str | None:
    with contextlib.suppress(OSError), open(path) as f:
        return f.read().strip()
    return None


def parse_cpu_list(text: str) -> list[int]:
    """Linux's CPU list format, `0-3,8,10-11`."""
    cpus = []
    for part in filter(None, text.split(",")):
        lo, _, hi = part.partition("-")
        cpus += range(int(lo), int(hi or lo) + 1)
    return cpus


def cpu_topology(root: str = CPU_SYSFS) -> dict[int, tuple[int, int]]:
    """{cpu: (package, core)} of the online CPUs, a core named by its lowest
    CPU; empty where sysfs lacks them.  A core is the CPUs that share it
    (`core_cpus_list`, else the older `thread_siblings_list`), not
    `core_id`, which repeats across the dies and clusters of one package."""
    online = read_sysfs(os.path.join(root, "online"))
    topology = {}
    for cpu in parse_cpu_list(online or ""):
        where = os.path.join(root, f"cpu{cpu}", "topology")
        package = read_sysfs(os.path.join(where, "physical_package_id"))
        siblings = read_sysfs(os.path.join(where, "core_cpus_list")) or read_sysfs(
            os.path.join(where, "thread_siblings_list")
        )
        if package is None or not siblings:
            return {}
        topology[cpu] = (int(package), min(parse_cpu_list(siblings)))
    return topology


def allowed_cpus() -> set[int]:
    """The CPUs this process may run on (taskset, cgroups); every CPU where
    the platform has no affinity mask (macOS)."""
    if hasattr(os, "sched_getaffinity"):
        return os.sched_getaffinity(0)
    return set(range(os.cpu_count() or 1))


def allowed_cores(topology: dict[int, tuple[int, int]], allowed: set[int]) -> int:
    """The physical cores with a CPU in `allowed`."""
    return len({core for cpu, core in topology.items() if cpu in allowed})


def pin_cpus(
    topology: dict[int, tuple[int, int]], allowed: set[int], n: int
) -> list[int] | None:
    """`n` CPUs, one per physical core, so no two busy threads share a core
    (an SMT sibling's other half stays idle): the lowest allowed CPU of each
    of the last `n` cores in (package, core) order, away from core 0, where
    housekeeping and interrupts tend to run.  None with fewer such cores."""
    cores: dict[tuple[int, int], int] = {}
    for cpu, core in sorted(topology.items()):
        if cpu in allowed:
            cores.setdefault(core, cpu)
    picked = [cores[c] for c in sorted(cores)][len(cores) - n :]
    return sorted(picked) if n > 0 and len(picked) == n else None


def frequency_policy(
    root: str = CPU_SYSFS, cpus: list[int] | None = None
) -> dict[str, object]:
    """The frequency scaling of `cpus` (default: every online CPU): the
    distinct values of each per-CPU setting (a list, empty where sysfs lacks
    it), and whether turbo (boost) is on: on where any of them boosts, from
    each CPU's own `cpufreq/boost` (amd-pstate) where it has one, else the
    generic switch, else intel_pstate's; None where none exists."""
    if cpus is None:
        cpus = parse_cpu_list(read_sysfs(os.path.join(root, "online")) or "")

    def values(name: str) -> list[str]:
        found = (
            read_sysfs(os.path.join(root, f"cpu{c}", "cpufreq", name)) for c in cpus
        )
        return sorted({v for v in found if v is not None})

    boost = values("boost") or [
        b for b in [read_sysfs(os.path.join(root, "cpufreq", "boost"))] if b is not None
    ]
    no_turbo = read_sysfs(os.path.join(root, "intel_pstate", "no_turbo"))
    return {
        "driver": values("scaling_driver"),
        "governor": values("scaling_governor"),
        "energy_performance_preference": values("energy_performance_preference"),
        "max_khz": sorted(map(int, values("scaling_max_freq"))),
        "turbo": "1" in boost
        if boost
        else no_turbo == "0"
        if no_turbo is not None
        else None,
    }


def machine() -> dict[str, object]:
    model = ""
    with contextlib.suppress(OSError), open("/proc/cpuinfo") as f:
        model = next(
            (ln.split(":", 1)[1].strip() for ln in f if ln.startswith("model name")), ""
        )
    topology = cpu_topology()
    cores = set(topology.values())
    return {
        "host": platform.node(),
        "cpu": model,
        "hw_threads": os.cpu_count(),
        # None where sysfs has no topology.
        "physical_cores": len(cores) or None,
        "packages": len({p for p, _ in cores}) or None,
        # Distinct SMT widths: [1, 2] on a part with SMT on only some cores.
        "threads_per_core": sorted(set(Counter(topology.values()).values())) or None,
    }


def manifest_path(output: str) -> str:
    return os.path.join(output, "_harness", "manifest.json")


def read_manifest(output: str) -> dict | None:
    if not os.path.exists(manifest_path(output)):
        return None
    with open(manifest_path(output)) as f:
        return json.load(f)


def write_manifest(output: str, manifest: dict) -> None:
    tmp = manifest_path(output) + ".tmp"
    with open(tmp, "w") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")
    os.replace(tmp, manifest_path(output))


def checkout_state(repo: str = REPO) -> dict[str, object]:
    dirty = git("-C", repo, "status", "--porcelain", "--untracked-files=no")
    return {"commit": git("-C", repo, "rev-parse", "HEAD"), "dirty": bool(dirty)}


def race_threads(arm: str, workers: int) -> int:
    return workers + (0 if "--no-heuristics" in RACE_ARMS[arm] else HEURISTIC_THREADS)


def highs_threads(workers: int) -> int:
    """A HiGHS arm's `threads`: the default race's, so they compare at equal threads."""
    return workers + HEURISTIC_THREADS


def busy_threads(arm: str, workers: int, gpu: str | None = None) -> int:
    """The threads an arm keeps busy throughout: every race thread, or every
    HiGHS thread.  A HiGHS arm runs HiGHS's defaults (mip-concurrent #116):
    since v1.16.0 `parallel` "choose" searches the tree on all `threads`
    (`HighsMipSolver::getMaxNumWorkers`), and `all`'s presolve heuristics run
    on the same task pool, so they add no thread.  `all` in a CUDA build that
    sees a device (`gpu`, its record's) adds the long-lived CPU threads,
    `CUDA_LONG_LIVED_THREADS`; the GPU race's host thread mostly sleeps and
    is left to the measured CPU time."""
    if arm in RACE_ARMS:
        return race_threads(arm, workers)
    long_lived = CUDA_LONG_LIVED_THREADS if arm == "all" and gpu else 0
    return highs_threads(workers) + long_lived


def root_lp_threads(arm: str) -> int:
    """The threads a race arm's side root LP race (`--root-lp-race on` or
    `auto`, mip-concurrent #97) adds while its seats are at their roots: IPX
    and PDLP, `ROOT_LP_RACE_THREADS`; 0 for an arm without it.  `auto` counts
    them too: whether it starts depends on the instance."""
    flags = list(RACE_ARMS.get(arm, ()))
    if "--root-lp-race" not in flags:
        return 0
    mode = flags[flags.index("--root-lp-race") + 1]
    return 0 if mode == "off" else ROOT_LP_RACE_THREADS


def check_resume(
    manifest: dict,
    arms: dict[str, str],
    workers: int,
    tl: float,
    pinning: list[int] | None,
) -> None:
    """Refuse a resume that would mix measurements in one tree.

    What decides a run's numbers must match, per arm already in the tree: its
    binary byte for byte (the staged copy, or the vanilla binary), for a
    race arm its flags and worker count, and for a CUDA build's arm the GPU
    it sees (a race's first seat, `all`'s defaults); and tree-wide the time limit and the
    HiGHS arms' threads, which --workers sets, so no race joins a tree whose
    HiGHS arms ran at another thread count, and the CPUs every solve is
    pinned to (none for a tree from before --pin).  What
    only selects or schedules work is recorded per invocation and may change:
    the arms (adding a stage's arms is how the tree grows), seeds, the
    instance list, the MIPLIB directory, --jobs and the checkout state.
    """
    mismatches = []

    def compare(key: str, tree, this) -> None:
        if tree != this:
            mismatches.append(f"{key}: tree has {tree!r}, this run has {this!r}")

    compare("time_limit", manifest["time_limit"], tl)
    compare("pinning", manifest.get("pinning"), pinning)
    for arm, binary in arms.items():
        # An A/A twin joining the tree is held to its arm's record.
        own = manifest["arms"].get(arm)
        known = own or manifest["arms"].get(twin_of(arm))
        if known is None:
            continue
        compare(f"{arm} sha256", known["sha256"], sha256(binary))
        if arm == SCIP_ARM:
            # The driver links libscip by rpath: a SCIP rebuilt under the
            # same prefix keeps the driver's bytes, not its version line.
            compare(f"{arm} version", known.get("version"), scip_version(binary))
        # A CUDA build's arm uses the device it sees (#142): a race's first
        # seat races FJ on it, and `all` runs mip-heuristics' GPU defaults
        # and their long-lived threads (#145).  A resume that sees another,
        # or none, runs another arm.  An `all` record from before #145 names
        # no device and is not held to one.
        if known.get("cuda") and (arm in RACE_ARMS or "gpu" in known):
            compare(f"{arm} gpu", known.get("gpu"), gpu_device())
        if arm in RACE_ARMS:
            compare(f"{arm} args", known["args"], list(RACE_ARMS[arm]))
            compare(f"{arm} workers", known["workers"], workers)
            if own is not None:
                # A record from before the A/A control has no offset: 0.
                compare(
                    f"{arm} seed_offset", own.get("seed_offset", 0), seed_offset(arm)
                )
    for arm, known in manifest["arms"].items():
        if arm in HARNESS_ARMS or arm == SCIP_ARM:
            compare(f"{arm} threads", known["threads"], highs_threads(workers))
    if mismatches:
        die(
            "refusing to resume into a tree measured differently:\n  "
            + "\n  ".join(mismatches)
        )


def stage_prefix(arm: str) -> str:
    """The stage a race arm belongs to: `stage1` for `stage1-noheur`."""
    return arm.split("-", 1)[0]


def twin_of(arm: str) -> str | None:
    """The arm an A/A twin repeats: `stage4` for `stage4-aa`; None for another arm."""
    return arm.removesuffix(AA_SUFFIX) if arm.endswith(AA_SUFFIX) else None


def seed_offset(arm: str) -> int:
    """What a race arm adds to the seed it is logged under: AA_SEED_OFFSET for a twin."""
    return AA_SEED_OFFSET if twin_of(arm) else 0


def check_unnamed_stages(
    new: list[str], from_tree: dict, named: bool, dry_run: bool
) -> None:
    """Refuse to stage an earlier stage's arm that only the suite's default named.

    Today's build is the newest stage; the final suite's earlier-stage arms
    are staged from their own builds first, named on the command line, into
    a tree started from today's build (which stages the harness at the pin),
    and a default run then finds them there.  A dry run stages nothing, so
    it only warns, and still prints every run.
    """
    early = [
        a
        for a in new
        if a in RACE_ARMS and a not in from_tree and stage_prefix(a) != NEWEST_STAGE
    ]
    if early and not named:
        stages = list(dict.fromkeys(map(stage_prefix, early)))
        (warn if dry_run else die)(
            f"{' '.join(early)} would be staged from --build-dir, which builds "
            f"{NEWEST_STAGE}; start the tree from it (`run --suite final --arms vanilla "
            f"all --wall-time-budget 0`, plus --pin if the campaign pins), then stage "
            f"each earlier stage from its own "
            f"build, e.g. `run --suite final --arms "
            f"{' '.join(a for a in early if stage_prefix(a) == stages[0])} "
            f"--build-dir <{stages[0]} build> --wall-time-budget 0`"
        )


def check_stage_binary(known: dict, new: dict[str, str]) -> None:
    """Refuse a new race arm built from another binary than its stage's arms.

    A stage's arms are ablations of one build and are compared with each
    other; staged from two builds, their difference would be the build's as
    much as the flags'.
    """
    for arm, binary in new.items():
        digest = sha256(binary)
        for other, record in known.items():
            if (
                other in RACE_ARMS
                and stage_prefix(other) == stage_prefix(arm)
                and record["sha256"] != digest
            ):
                die(
                    f"{arm} would run {binary} ({digest[:12]}), but {other} in this "
                    f"tree ran {record['sha256'][:12]}; a stage's arms share one "
                    "binary: start a new --output to measure this build"
                )


def stage_harness(harness: str, src: str, pin: str) -> None:
    """Extract the harness at `pin` into `harness`."""
    # `filter=` below arrived in 3.12 and was backported to 3.10.12 / 3.11.4.
    if not hasattr(tarfile, "data_filter"):
        die(f"Python {platform.python_version()} lacks tarfile filters; need 3.10.12+")
    os.makedirs(harness, exist_ok=True)
    archive = subprocess.run(
        ["git", "-C", src, "archive", "--format=tar", pin, *HARNESS_PATHS],
        check=True,
        capture_output=True,
    ).stdout
    with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
        tar.extractall(os.path.join(harness, "mip-heuristics"), filter="data")


def staged_path(harness: str, arm: str, source: str) -> str:
    """Where a new arm's binary is staged: one patched HiGHS per tree, and
    one race binary per build, shared by the race arms staged from it."""
    if arm == "all":
        return os.path.join(harness, "highs")
    return os.path.join(harness, f"mip-concurrent-{sha256(source)[:12]}")


def arm_record(arm: str, binary: str, build: dict, workers: int) -> dict[str, object]:
    """The manifest's record of an arm: what decides its numbers.

    A built arm records the mip-heuristics commit of the build it is staged
    from, and a race arm the checkout that build was configured from (`build`,
    read by `cmd_run`): for an earlier stage's build, that stage's own, not
    this checkout's.
    """
    record: dict[str, object] = {"binary": binary, "sha256": sha256(binary)}
    if arm in RACE_ARMS:
        record |= {
            "args": list(RACE_ARMS[arm]),
            "workers": workers,
            "seed_offset": seed_offset(arm),
            "threads": race_threads(arm, workers),
            "busy_threads": busy_threads(arm, workers),
            "root_lp_threads": root_lp_threads(arm),
            "mip_heuristics": build["mip_heuristics"],
            "mip_concurrent": build["mip_concurrent"],
            # A CUDA build's first seat runs the long-lived GPU arm where a
            # device is visible (mip-concurrent #139).
            "cuda": build["cuda"],
            "gpu": gpu_device() if build["cuda"] else None,
        }
    else:
        # A CUDA build's `all` runs mip-heuristics' GPU defaults where a
        # device is visible, two long-lived CPU threads among them (#145).
        gpu = gpu_device() if arm == "all" and build["cuda"] else None
        record["threads"] = highs_threads(workers)
        record["busy_threads"] = busy_threads(arm, workers, gpu)
        # No heuristic bursts beyond the search's: `all`'s presolve
        # heuristics run on the same pool, and its long-lived threads run
        # throughout, so `busy_threads` counts them.  Kept so
        # `declared_busy` tells a 1.15.1 record (without it) from today's.
        record["heuristic_threads"] = 0
        if arm == SCIP_ARM:
            # The driver's SCIP and threading library (`scip_version`).
            record["version"] = scip_version(binary)
        if arm == "all":
            record["mip_heuristics"] = build["mip_heuristics"]
            record["cuda"] = build["cuda"]
            # What was visible, as for a race arm: whether HiGHS's own
            # probe agreed is its harness's to report (mip-heuristics #463).
            record["gpu"] = gpu
    return record


def load_instances(path: str) -> list[str]:
    """The harness's list format: one name per line, `#` starts a comment."""
    with open(path) as f:
        return [n for n in (ln.split("#", 1)[0].strip() for ln in f) if n]


def arm_dir(output: str, arm: str) -> str:
    """Where an arm's runs lie: its own directory, or the one it re-reads."""
    return os.path.join(output, CUOPT_ARM if arm == CUOPT_ALIGNED_ARM else arm)


def log_path(output: str, arm: str, seed: int, name: str) -> str:
    return os.path.join(arm_dir(output, arm), f"seed{seed}", f"{name}.log")


def pending(output: str, name: str, seeds: list[int], arms) -> bool:
    """Whether any (arm, seed) of `name` lacks a non-empty log: the harness's resume rule."""
    logs = (log_path(output, a, s, name) for a in arms for s in seeds)
    return not all(os.path.exists(p) and os.path.getsize(p) > 0 for p in logs)


def probe_race_binary(path: str) -> None:
    """Refuse a race binary that does not print the incumbent trace."""
    usage = subprocess.run(
        [path, "--help"], capture_output=True, text=True, check=False, timeout=60
    )
    if usage.returncode != 0 or "incumbent" not in usage.stdout:
        die(
            f"{path} is not a mip-concurrent that prints its incumbent trace; "
            "rebuild: cmake --build build"
        )


@functools.cache
def scip_version(path: str) -> str:
    """The SCIP driver's `--version`: SCIP's version line and its threading
    library, `<version line>; tpi <library>`.  Refuses a binary that is not
    the driver, or a SCIP without a threading library, whose concurrent
    solve would run one solver."""
    try:
        probe = subprocess.run(
            [path, "--version"], capture_output=True, text=True, check=False, timeout=60
        )
    except OSError as exc:
        die(f"cannot run the SCIP driver {path}: {exc}")
    version = re.search(r"(?m)^SCIP version .*$", probe.stdout)
    tpi = re.search(r"(?m)^tpi (.+)$", probe.stdout)
    if probe.returncode != 0 or version is None or tpi is None:
        die(
            f"{path} is not bench/scip/scip_trace.cpp's driver (no SCIP version "
            "and tpi lines from --version); build it as bench/README.md says"
        )
    if tpi.group(1) == "none":
        die(f"{path}'s SCIP has no threading library (TPI): rebuild SCIP with TPI=tny")
    return f"{version.group(0)}; tpi {tpi.group(1)}"


def preflight(
    rb: ModuleType, arms: dict[str, str], data_dir: str | None, instances: list[str]
) -> str:
    """Refuse bad inputs before anything is staged, with the harness's own probes.

    The harness would refuse its binaries too, but only inside each
    instance's process, and it skips instances it cannot find with a
    warning.  Returns the MIPLIB directory, resolved the way the harness
    resolves it.
    """
    for arm, binary in arms.items():
        try:
            if arm == "vanilla":
                rb.check_binary(binary, flag="--vanilla-binary", expect_patched=False)
            elif arm == "all":
                rb.check_binary(binary, flag="--binary", expect_patched=True)
        except ValueError as exc:
            die(str(exc))
        if arm in RACE_ARMS:
            probe_race_binary(binary)
        elif arm == SCIP_ARM:
            scip_version(binary)
    data_dir = os.path.abspath(rb.resolve_data_dir(data_dir))
    if not os.path.isdir(data_dir):
        die(
            f"no MIPLIB directory at {data_dir}; set MIPLIB_DIR or --data-dir "
            "(mip-heuristics' bench/download_miplib.sh fetches the collection)"
        )
    missing = [n for n in instances if rb.find_instance_file(n, data_dir) is None]
    if missing:
        die(
            f"{len(missing)} of {len(instances)} instances not found in {data_dir}: "
            + " ".join(missing[:5])
            + (" ..." if len(missing) > 5 else "")
        )
    return data_dir


@contextlib.contextmanager
def bench_lock(path: str | None):
    """Hold an exclusive flock for the whole run, so timed runs do not overlap.

    Yields the locked descriptor, which every `run_benchmark.py` process and
    every race inherits (the harness's own HiGHS processes do not: it starts
    them with `subprocess.run`, which closes inherited descriptors).  A flock
    belongs to the open file, so it stays held until the driver *and* every
    process holding it have exited.  A driver killed with SIGKILL therefore
    cannot free the lock under a running harness process or race, and a
    rerun waits for the orphans instead of starting a second process on
    their instances.
    """
    if not path:
        yield None
        return
    with open(path, "a") as f:
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            print(
                f"stages: waiting for {path} (another timed run holds it)", flush=True
            )
            fcntl.flock(f, fcntl.LOCK_EX)
        yield f.fileno()


def resolve_defaults(args: argparse.Namespace, output: str) -> None:
    """An explicit --time-limit, else the tree's own, else the suite's."""
    if args.time_limit is None:
        manifest = read_manifest(output)
        args.time_limit = (
            manifest["time_limit"] if manifest else SUITES[args.suite]["time_limit"]
        )


def run_race(
    binary: str,
    model: str,
    log: str,
    args: argparse.Namespace,
    arm: str,
    seed: int,
    rb: ModuleType,
    lock_fd: int | None,
) -> bool:
    """One race into `log`, recorded with the harness's own log writers.

    A completed race is a `.log`; a failed one a `.log.err`, retried on
    resume; one the runner had to kill, at the harness's own limit of
    1.5 x the time limit + 120 s, a `.log` with the harness's kill marker,
    scored as killed and reported as a failure, as the harness's
    `run_single` reports a killed HiGHS run.  It scores on the incumbents it
    printed before the kill: none from a build that prints its trace only at
    the end.  The race stops itself at the limit; the kill is for a hang.
    """
    os.makedirs(os.path.dirname(log), exist_ok=True)
    cmd = race_command(binary, model, args, arm, seed)
    header = "$ " + shlex.join(cmd) + "\n"
    kill_after = args.time_limit * 1.5 + 120
    try:
        proc = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            check=False,
            timeout=kill_after,
            pass_fds=() if lock_fd is None else (lock_fd,),
        )
    except subprocess.TimeoutExpired as exc:
        partial = exc.stdout or ""
        if isinstance(partial, bytes):
            partial = partial.decode(errors="replace")
        rb.record_partial(log, header + partial, kill_after)
        return False
    output = header + proc.stdout
    if proc.stderr:
        output += "\n--- stderr ---\n" + proc.stderr
    if proc.returncode != 0 or not re.search(r"(?m)^status\s", proc.stdout):
        rb.record_failure(
            log, output + f"\n--- runner ---\n{binary} exited {proc.returncode}\n"
        )
        return False
    rb.write_log(log, output)
    return True


def scip_command(
    binary: str, model: str, args: argparse.Namespace, seed: int
) -> list[str]:
    """The SCIP driver's command: SCIP's concurrent solve at the HiGHS arms'
    threads, the time limit and `randomization/randomseedshift` = seed."""
    return [
        binary,
        model,
        str(highs_threads(args.workers)),
        f"{args.time_limit:g}",
        str(seed),
    ]


def run_scip(
    binary: str,
    model: str,
    log: str,
    cpu_file: str,
    args: argparse.Namespace,
    seed: int,
    rb: ModuleType,
    lock_fd: int | None,
) -> bool:
    """One SCIP solve into `log`, recorded as `run_race` records a race, and
    its process's CPU and wall seconds in `cpu_file`, as `measure` records a
    HiGHS run's (SCIP prints no CPU time of its own).  Its output goes to
    files, not pipes, so `wait4` can reap it and read its CPU time; a timer
    kills it at the harness's limit, a `.log` with the kill marker and the
    output so far, the same rule as a race's."""
    os.makedirs(os.path.dirname(log), exist_ok=True)
    cmd = scip_command(binary, model, args, seed)
    header = "$ " + shlex.join(cmd) + "\n"
    kill_after = args.time_limit * 1.5 + 120
    try:
        with (
            open(log + ".stdout", "w+") as out,
            open(log + ".stderr", "w+") as err,
        ):
            started = time.monotonic()
            proc = subprocess.Popen(
                cmd,
                stdout=out,
                stderr=err,
                pass_fds=() if lock_fd is None else (lock_fd,),
            )
            fired = threading.Event()

            def kill() -> None:
                fired.set()
                proc.kill()

            # A daemon, cancelled on the way out: an interrupted wait must
            # not leave the driver waiting on the timer to exit.
            timer = threading.Timer(kill_after, kill)
            timer.daemon = True
            timer.start()
            try:
                _, status, usage = os.wait4(proc.pid, 0)
            except BaseException:
                proc.kill()
                proc.wait()
                raise
            finally:
                timer.cancel()
            wall = time.monotonic() - started
            # Reaped here; tell Popen, so it never waits on the pid again.
            # The code is read from `status`: a timer firing just after the
            # reap polls the pid, and Popen then sets its own returncode.
            returncode = os.waitstatus_to_exitcode(status)
            proc.returncode = returncode
            # Killed by the timer, not by anything else (an out-of-memory
            # kill is a failure, as for a race).
            killed = fired.is_set() and returncode == -signal.SIGKILL
            out.seek(0)
            err.seek(0)
            stdout, stderr = out.read(), err.read()
    finally:
        for path in (log + ".stdout", log + ".stderr"):
            with contextlib.suppress(FileNotFoundError):
                os.remove(path)
    os.makedirs(os.path.dirname(cpu_file), exist_ok=True)
    with open(cpu_file, "w") as f:
        f.write(f"cpu {usage.ru_utime + usage.ru_stime:.17g} {wall:.17g}\n")
    if killed:
        rb.record_partial(log, header + stdout, kill_after)
        return False
    output = header + stdout + ("\n--- stderr ---\n" + stderr if stderr else "")
    if returncode != 0 or not re.search(r"(?m)^status\s", stdout):
        rb.record_failure(
            log, output + f"\n--- runner ---\n{binary} exited {returncode}\n"
        )
        return False
    rb.write_log(log, output)
    return True


_TAKES_THREADS: dict[str, bool] = {}


def takes_threads(binary: str) -> bool:
    """Whether `binary` takes `--threads`, the portfolio's first entries
    (mip-concurrent #67); an older one takes `--workers` HiGHS seats beside
    its LocalMIP and FJ threads.  Read from its usage, once per binary."""
    if binary not in _TAKES_THREADS:
        usage = subprocess.run(
            [binary, "--help"], capture_output=True, text=True, check=False
        ).stdout
        _TAKES_THREADS[binary] = "--threads t" in usage
    return _TAKES_THREADS[binary]


def race_command(
    binary: str, model: str, args: argparse.Namespace, arm: str, seed: int
) -> list[str]:
    # The same threads either way: --workers seats and two heuristic threads,
    # or the first --workers + 2 entries of the list, whose last two are the
    # heuristic workers.  Without heuristics the counts match but not the
    # seats: an older binary ran --workers - 1 seats and LNS, this one the
    # list's first --workers entries, all HiGHS seats.
    threads = (
        ["--threads", str(race_threads(arm, args.workers))]
        if takes_threads(binary)
        else ["--workers", str(args.workers)]
    )
    return [
        binary,
        model,
        "--time-limit",
        f"{args.time_limit:g}",
        *threads,
        "--seed",
        # Logged under `seed`, so it pairs with its arm's run there.
        str(seed + seed_offset(arm)),
        *RACE_ARMS[arm],
    ]


def pinned_cpus(args: argparse.Namespace) -> list[int] | None:
    """With --pin, one CPU per physical core for each of the threads a solve
    may run (the HiGHS arms' `threads`, the most any arm has); else None."""
    if not args.pin:
        return None
    if args.jobs != 1:
        # Every solve would share the same CPUs.
        die("--pin runs one solve at a time: drop --jobs")
    n = highs_threads(args.workers)
    topology = cpu_topology()
    if not topology:
        die(f"--pin needs the CPU topology in {CPU_SYSFS}")
    cpus = pin_cpus(topology, allowed_cpus(), n)
    if cpus is None:
        cores = allowed_cores(topology, allowed_cpus())
        die(
            f"--pin needs {n} physical cores (--workers {args.workers} + "
            f"{HEURISTIC_THREADS}), this process may use {cores}"
        )
    return cpus


def warn_hardware(manifest: dict, arms: list[str], workers: int) -> None:
    """Warn where the hardware protocol (bench/README.md) is not met: the
    busiest arm's threads, a side root LP race's included, on fewer physical
    cores, unpinned; pinned, an arm keeping more threads busy throughout
    than the pinned cores (a CUDA build's `all`, #145), the side root LP
    race left out: `--pin` gives the protocol's W + 2 cores, and the side
    race's two threads, at the root alone, are declared on every such arm's
    pairs (`10+2`); or turbo on."""
    records = manifest["arms"]
    throughout = {a: busy_threads(a, workers, records[a].get("gpu")) for a in arms}
    pinning = manifest.get("pinning")
    if pinning is None:
        busy = max(throughout[a] + root_lp_threads(a) for a in arms)
        # The cores this process may use (taskset, cgroups), not the machine's.
        cores = allowed_cores(cpu_topology(), allowed_cpus())
        if 0 < cores < busy:
            print(
                f"stages: warning: {busy} busy threads on {cores} physical cores: "
                "threads share cores",
                file=sys.stderr,
            )
    elif (busy := max(throughout.values())) > len(pinning):
        print(
            f"stages: warning: {busy} busy threads on {len(pinning)} pinned "
            "cores: threads share cores",
            file=sys.stderr,
        )
    if manifest["invocations"][-1]["frequency"]["turbo"]:
        print(
            "stages: warning: turbo boost is on: the clock rate depends on load",
            file=sys.stderr,
        )


def cmd_run(args: argparse.Namespace, lock_fd: int | None = None) -> None:
    output = os.path.abspath(args.output)
    resolve_defaults(args, output)
    harness = os.path.join(output, "_harness")
    staged_bench = os.path.join(harness, "mip-heuristics", "bench")
    pin = pinned_sha()
    manifest = read_manifest(output)
    if manifest is not None and "arms" not in manifest:
        die(f"{output} was written by bench/stage0.py; start a new --output")
    known = manifest["arms"] if manifest else {}
    arms = list(dict.fromkeys(args.arms))
    # vanilla and scip run their own binaries in place: nothing is staged.
    new = [a for a in arms if a not in known and a not in UNSTAGED_ARMS]
    # An A/A twin of an arm in the tree runs that arm's staged binary, so
    # the control needs no build and is the same binary by construction.
    from_tree = {a: known[t] for a in new if (t := twin_of(a)) in known}
    check_unnamed_stages(new, from_tree, args.arms_named, args.dry_run)
    if manifest is not None and "all" in new and manifest["mip_heuristics"] != pin:
        die(
            f"the tree's harness is at mip-heuristics {manifest['mip_heuristics']}, "
            f"CMakeLists.txt pins {pin}; `all` is measured at the harness's pin"
        )
    # A build is needed only for what must be staged, and held to the pin
    # for the harness, `all` and the newest stage: an earlier stage's race
    # binary is staged from its own build, at that stage's pin.
    built = [a for a in new if a not in from_tree]
    early = [a for a in built if a in RACE_ARMS and stage_prefix(a) != NEWEST_STAGE]
    # A new tree stages the harness from the build, at the pin.
    if early and manifest is None and fetched_source(args.build_dir)[1] != pin:
        die(
            f"{' '.join(early)}: start the tree from today's build first, which "
            "stages the harness at the pin; then stage an earlier stage from its build"
        )
    # A dry run stages nothing: it warns, and prints every run.
    if early and not args.build_dir_named:
        # The default build is today's; an explicit one is trusted to be the
        # stage's (its commit is recorded, not checked).
        (warn if args.dry_run else die)(
            f"{' '.join(early)}: name the stage's own build with --build-dir"
        )
    src = (
        build_source(args.build_dir, pin)
        if manifest is None
        or any(a not in RACE_ARMS or stage_prefix(a) == NEWEST_STAGE for a in built)
        else None
    )
    bench = staged_bench if manifest is not None else os.path.join(src, "bench")
    # The binary each arm runs, and for a new arm the build's it is staged from.
    binaries = {
        a: (
            os.path.abspath(args.vanilla)
            if a == "vanilla"
            else os.path.abspath(args.scip or "")
            if a == SCIP_ARM
            else known[a]["binary"]
            if a in known
            else from_tree[a]["binary"]
            if a in from_tree
            else built_binary(args.build_dir, a)
        )
        for a in arms
    }
    if "vanilla" in binaries and not os.access(binaries["vanilla"], os.X_OK):
        die(
            f"no vanilla binary at {binaries['vanilla']}; set VANILLA_HIGHS or --vanilla"
        )
    if SCIP_ARM in binaries and not (args.scip and os.access(args.scip, os.X_OK)):
        die(
            f"no SCIP driver at {args.scip or '(unset)'}; build bench/scip/scip_trace.cpp "
            "(bench/README.md) and set SCIP_TRACE or --scip"
        )
    pinning = pinned_cpus(args)
    if manifest is not None:
        check_resume(manifest, binaries, args.workers, args.time_limit, pinning)
        check_stage_binary(known, {a: binaries[a] for a in new if a in RACE_ARMS})
    instances = load_instances(args.instances)
    rb = import_harness(bench, "run_benchmark")
    data_dir = preflight(rb, binaries, args.data_dir, instances)
    # What the build records, read before anything is staged (and on a dry
    # run), so a build that cannot say fails here.
    build = {
        "mip_heuristics": fetched_source(args.build_dir)[1] if built else None,
        "mip_concurrent": build_checkout(args.build_dir)
        if any(a in RACE_ARMS for a in built)
        else None,
        "cuda": build_cuda(args.build_dir) if built else False,
    }
    staged = {
        a: staged_path(harness, a, b) if a in new else b for a, b in binaries.items()
    }
    # A staged copy may not exist yet (a dry run): read its usage from the
    # build it is staged from, a byte-identical binary.
    for a in built:
        if a in RACE_ARMS:
            _TAKES_THREADS.setdefault(staged[a], takes_threads(binaries[a]))

    harness_arms = [a for a in HARNESS_ARMS if a in arms]
    race_arms = [a for a in RACE_ARMS if a in arms]
    traced_arms = [a for a in TRACED_ARMS if a in arms]

    # Interleaved: per instance, per seed, every arm in turn (each HiGHS arm
    # as a harness process of its own, then each race arm and scip), so the
    # arms an instance compares run minutes apart and slow drift (thermal
    # state, background load) falls on all of them alike, not on one arm's
    # block.  Only the traced arms' order rotates with the seed, so none
    # always runs in the same place, right after the HiGHS arms or right
    # before the next instance; the HiGHS arms always run first, in the
    # harness's order.
    def units(seed: int) -> list[str]:
        k = seed % len(traced_arms) if traced_arms else 0
        return [*harness_arms, *traced_arms[k:], *traced_arms[:k]]

    todo_runs = [
        (n, s, a)
        for n in instances
        for s in args.seeds
        for a in units(s)
        if pending(output, n, [s], [a])
    ]
    todo = [n for n in instances if pending(output, n, args.seeds, arms)]
    runner_dir = os.path.join(harness, "runner")
    common = [
        sys.executable,
        os.path.join(staged_bench, "run_benchmark.py"),
        # The harness refuses a missing --binary even when it runs only
        # vanilla, and then neither probes nor runs it: vanilla's own path
        # stands in for it (the hard run, #124).
        *(
            ["--binary", staged["all"]]
            if "all" in staged
            else ["--binary", staged["vanilla"]]
            if "vanilla" in staged
            else []
        ),
        *(["--vanilla-binary", staged["vanilla"]] if "vanilla" in staged else []),
        "--data-dir",
        data_dir,
        "--time-limit",
        f"{args.time_limit:g}",
        "--output",
        output,
        "--threads",
        str(highs_threads(args.workers)),
        "--skip-existing",
        "--interleave",
    ]

    def harness_command(name: str, seed: int, arm: str) -> list[str]:
        return [
            *common,
            "--configs",
            arm,
            "--seeds",
            str(seed),
            "--instances",
            os.path.join(runner_dir, f"{name}.seed{seed}.{arm}.txt"),
        ]

    def model(name: str) -> str:
        return rb.find_instance_file(name, data_dir)

    if args.dry_run:
        print("stages dry run: nothing is staged or solved")
        if manifest is None:
            print(
                f"stage  mip-heuristics {pin} {' '.join(HARNESS_PATHS)} -> {harness}/mip-heuristics"
            )
        else:
            print(f"staged {harness} (mip-heuristics {manifest['mip_heuristics']})")
        for path in dict.fromkeys(staged[a] for a in built):
            users = [a for a in built if staged[a] == path]
            print(f"stage  {binaries[users[0]]} -> {path} ({' '.join(users)})")
        for a, record in from_tree.items():
            print(f"twin   {a} runs {twin_of(a)}'s {record['binary']}")
        print(f"arms   {' '.join(arms)}")
        print(f"seeds  {' '.join(map(str, args.seeds))} (interleaved per instance)")
        print(
            f"jobs   {args.jobs} (one harness process per pending HiGHS arm, "
            "one race per pending race arm)"
        )
        if harness_arms:
            print(
                f"cpu    each harness process under {harness}/stages.py measure, "
                f"into {harness}/cpu"
            )
        if race_arms:
            print(f"races  {args.workers} workers")
        if SCIP_ARM in arms:
            print(
                f"scip   {binaries[SCIP_ARM]} ({scip_version(binaries[SCIP_ARM])}), "
                f"{highs_threads(args.workers)} threads, CPU into {harness}/cpu"
            )
        print(f"pin    {'cpus ' + ','.join(map(str, pinning)) if pinning else 'none'}")
        print(f"pending {len(todo)}/{len(instances)}")
        # In launch order.
        for name, seed, arm in todo_runs:
            cmd = (
                harness_command(name, seed, arm)
                if arm in HARNESS_ARMS
                else scip_command(staged[arm], model(name), args, seed)
                if arm == SCIP_ARM
                else race_command(staged[arm], model(name), args, arm, seed)
            )
            print("$ " + shlex.join(cmd))
        return

    # The measuring wrapper runs from a staged copy of this driver, like the
    # harness and the binaries, so an edit or a pull mid-campaign cannot
    # change it under a running harness.  Staged once per tree.
    staged_driver = os.path.join(harness, "stages.py")
    if manifest is None:
        stage_harness(harness, src, pin)
        manifest = {
            "created": datetime.now(timezone.utc).isoformat(timespec="seconds"),
            "mip_concurrent": checkout_state(),
            "mip_heuristics": pin,
            "time_limit": args.time_limit,
            "machine": machine(),
            # The CPUs every solve ran on, one per physical core; None unpinned.
            "pinning": pinning,
            "arms": {},
            "invocations": [],
        }
    # A tree staged before the wrapper existed gets its copy on resume.
    if not os.path.exists(staged_driver):
        shutil.copy2(os.path.abspath(__file__), staged_driver)
    for a in arms:
        # Race arms staged from one build share one copy, named by its hash.
        if a in built and (a == "all" or not os.path.exists(staged[a])):
            shutil.copy2(binaries[a], staged[a])
        if a in from_tree:
            manifest["arms"][a] = from_tree[a] | {"seed_offset": seed_offset(a)}
        elif a not in manifest["arms"]:
            manifest["arms"][a] = arm_record(a, staged[a], build, args.workers)
    instance_list = os.path.abspath(args.instances)
    manifest["invocations"].append(
        {
            "started": datetime.now(timezone.utc).isoformat(timespec="seconds"),
            "arms": arms,
            "jobs": args.jobs,
            "seeds": args.seeds,
            "instances": {"path": instance_list, "sha256": sha256(instance_list)},
            "data_dir": data_dir,
            "mip_concurrent": checkout_state(),
            # Recorded per invocation: it can change between sessions.
            # Over the pinned CPUs when pinned: the ones that ran the solves.
            "frequency": frequency_policy(cpus=pinning),
        }
    )
    write_manifest(output, manifest)
    warn_hardware(manifest, arms, args.workers)
    print(
        f"stages: {len(todo)}/{len(instances)} instances pending, arms {' '.join(arms)}, "
        f"seeds {args.seeds}, {args.time_limit:g} s, {args.jobs} jobs -> {output}",
        flush=True,
    )
    os.makedirs(runner_dir, exist_ok=True)
    if pinning:
        # Inherited by the pool's threads, created below, and by every
        # process they start: the harness, its HiGHS, the races.
        os.sched_setaffinity(0, pinning)
    deadline = (
        None if args.wall_time_budget is None else time.time() + args.wall_time_budget
    )
    progress = {"done": 0, "failed": 0}
    total = len(todo_runs)
    lock = threading.Lock()
    stop = threading.Event()

    def launchable() -> bool:
        # The budget stops launching, as the harness's own does; a run
        # already launched goes to the end.
        return not stop.is_set() and (deadline is None or time.time() < deadline)

    def report(what: str, ok: bool, where: str) -> None:
        with lock:
            progress["done"] += 1
            progress["failed"] += not ok
            print(
                f"[{progress['done']}/{total}] {what}: {'ok' if ok else 'FAILED'}"
                + ("" if ok else f" (see {where})"),
                flush=True,
            )

    def harness(name: str, seed: int, arm: str) -> None:
        cmd = harness_command(name, seed, arm)
        with open(cmd[-1], "w") as lst:
            lst.write(name + "\n")
        out_path = os.path.join(runner_dir, f"{name}.seed{seed}.{arm}.out")
        wrapper = [
            sys.executable,
            staged_driver,
            "measure",
            "--cpu-file",
            cpu_path(output, arm, seed, name),
            *([] if lock_fd is None else ["--lock-fd", str(lock_fd)]),
            "--",
            *cmd,
        ]
        with open(out_path, "w") as out:
            rc = subprocess.run(
                wrapper,
                stdout=out,
                stderr=subprocess.STDOUT,
                check=False,
                pass_fds=() if lock_fd is None else (lock_fd,),
            ).returncode
        ok = rc == 0 and not pending(output, name, [seed], [arm])
        report(f"{name} {arm} seed{seed}", ok, f"{out_path} and any .log.err")

    def race(name: str, seed: int, arm: str) -> None:
        log = log_path(output, arm, seed, name)
        ok = run_race(staged[arm], model(name), log, args, arm, seed, rb, lock_fd)
        report(f"{name} {arm} seed{seed}", ok, f"{log} or {log}.err")

    def scip(name: str, seed: int) -> None:
        log = log_path(output, SCIP_ARM, seed, name)
        cpu = cpu_path(output, SCIP_ARM, seed, name)
        ok = run_scip(staged[SCIP_ARM], model(name), log, cpu, args, seed, rb, lock_fd)
        report(f"{name} {SCIP_ARM} seed{seed}", ok, f"{log} or {log}.err")

    def one(run: tuple[str, int, str]) -> None:
        if not launchable():
            return
        name, seed, arm = run
        if arm in HARNESS_ARMS:
            harness(name, seed, arm)
        elif arm == SCIP_ARM:
            scip(name, seed)
        else:
            race(name, seed, arm)

    try:
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            list(pool.map(one, todo_runs))
    except KeyboardInterrupt:
        # The running solves got the SIGINT too; launch nothing more.
        stop.set()
        raise
    left = sum(pending(output, n, args.seeds, arms) for n in instances)
    print(
        f"stages: {left}/{len(instances)} instances pending"
        + ("; rerun the same command to resume" if left else "")
    )
    if progress["failed"]:
        sys.exit(1)


def harness_bench(output: str, build_dir: str) -> str:
    staged = os.path.join(output, "_harness", "mip-heuristics", "bench")
    if os.path.isdir(staged):
        return staged
    return os.path.join(build_source(build_dir, pinned_sha()), "bench")


def race_incumbents(text: str) -> list[tuple[float, float, int]]:
    """Each new best objective in a race's log `text`, in order: its time, the
    objective and the worker that published it."""
    rows = RACE_ROW_RE.findall(text) or INCUMBENT_RE.findall(text)
    return [(float(t), float(z), int(worker)) for t, z, worker in rows]


def parse_race_log(ph: ModuleType, path: str):
    """A race's log as the harness's `SolveResult`, so its functions score it.

    The incumbents are the race's trace; status, bounds, gap and time come
    from the race's result lines.  A killed race carries the harness's kill
    marker and no result, as a killed HiGHS run carries no Solving report; it
    has the incumbents it printed by then.
    """
    with open(path) as f:
        text = f.read()
    r = ph.SolveResult()
    r.killed = "\n--- runner ---\nTIMEOUT: process killed" in text
    for line in text.splitlines():
        m = RACE_LINE_RE.match(line)
        if not m:
            continue
        key, value = m.groups()
        if key == "status":
            r.status = RACE_STATUS.get(value.split(" (", 1)[0], value)
        elif key == "objective":
            r.primal_bound = float(value)
        elif key == "dual bound":
            r.dual_bound = float(value)
        elif key == "gap":
            r.gap = float(value.rstrip("%")) / 100.0
        else:
            r.solve_time = float(value)
    r.incumbents = [ph.Incumbent(t, z, "", 0) for t, z, _ in race_incumbents(text)]
    # The harness's word for a killed run without a report, as its parser
    # sets it, so the per-run table agrees across arm types.
    if r.killed and not r.status:
        r.status = "Killed (timeout)"
    return r


# cuOpt's log (26.10.1, `cuopt_cli --log-file`).  Its times are on its solver
# clock, which starts right after the version banner is printed, seconds after
# the model read that starts every other arm's; a solution printed before the
# banner is on a clock of its own, started between the two.
CUOPT_BANNER_RE = re.compile(r"^cuOpt version: ", re.MULTILINE)
CUOPT_READ_RE = re.compile(r"^Read file .* in (\S+) seconds$", re.MULTILINE)
# A new solution before branch-and-bound or at its root, with its source
# (CPUFJ, GPUFJ, ArcFlowDP, ...) or none:
CUOPT_SOLUTION_RE = re.compile(
    r"^New solution from (?:early )?primal heuristics.*?\. Objective (\S+)\."
    r".*\bTime (\S+)$"
)
# A branch-and-bound line opening with one letter marks a new incumbent (`H`
# heuristic, `S` sub-MIP, `U` unknown, `B` best-first, `D` dive, and the dive
# types when shown); a node line's explored and unexplored counts come before
# its objective and bound, a heuristic's line has none.  Time is last.
CUOPT_BNB_RE = re.compile(r"^([HSUBDCLPGFV])\s+(.*\S)\s*$")
CUOPT_NODE_LETTERS = frozenset("BDCLPGFV")
CUOPT_SCALING_RE = re.compile(r"scaling_factor (\S+)$", re.MULTILINE)
# The solve's end: its time, then its final bounds.  A run that returned
# without `Optimal solution found` (within the gap tolerance or not) stopped
# at the limit, whether it says `Time limit reached`, that it found nothing,
# or neither (a stop during the root's cuts).
CUOPT_EXPLORED_RE = re.compile(r"^Explored \d+ nodes .* in (\S+)s\.$", re.MULTILINE)
CUOPT_BEST_RE = re.compile(
    r"^Best objective (\S+), best bound (\S+), gap (\S+)%\.$", re.MULTILINE
)
CUOPT_OPTIMAL_RE = re.compile(r"^Optimal solution found\b", re.MULTILINE)
# A line of `import-cuopt --log-times`: a log file's birth and last write, as
# GNU find prints them with -printf '%p birth=%B@ mtime=%T@\n'.
CUOPT_LOG_TIMES_RE = re.compile(
    r"^(?:.*/)?([^/\n]+/seed\d+)/cuopt\.log birth=([\d.]+) mtime=([\d.]+)$",
    re.MULTILINE,
)


def parse_cuopt_log(ph: ModuleType, path: str, offset: float = 0.0):
    """A cuOpt log as the harness's `SolveResult`, its solver clock's times
    (every time after the version banner, the solve time included) `offset`
    seconds later, to the millisecond both are given in.  A solution printed
    before the banner stays at its printed time.

    cuOpt prints a line per solution any of its parts found, not in time
    order (its sub-MIP lines arrive late) and not always improving, so the
    incumbents are its solutions sorted by time, each kept only when it
    improves on the last kept: the harness reads a run's primal bound at a
    time off the last incumbent by then.  Objectives are as the user's model
    states them, which here is minimization: a log of a maximization (its
    `scaling_factor` negative) is refused.  Status, final bounds and the
    solve time come from its closing lines; `Optimal solution found within
    relative MIP gap tolerance` is optimal, as HiGHS's own default gap is.
    """
    with open(path) as f:
        text = f.read()
    if any(float(s) < 0 for s in CUOPT_SCALING_RE.findall(text)):
        die(f"{path}: a maximization, which parse_cuopt_log does not read")
    r = ph.SolveResult()
    found: list[tuple[float, float, float]] = []
    shift = 0.0
    for line in text.splitlines():
        if CUOPT_BANNER_RE.match(line):
            shift = offset
        elif m := CUOPT_SOLUTION_RE.match(line):
            found.append((round(float(m[2]) + shift, 3), float(m[1]), -math.inf))
        elif m := CUOPT_BNB_RE.match(line):
            cols = m[2].split()
            z, bound = cols[2:4] if m[1] in CUOPT_NODE_LETTERS else cols[0:2]
            found.append((round(float(cols[-1]) + shift, 3), float(z), float(bound)))
    for t, z, bound in sorted(found, key=lambda f: f[0]):
        if not r.incumbents or z < r.incumbents[-1].objective:
            r.incumbents.append(ph.Incumbent(t, z, "", 0, bound))
    if m := CUOPT_EXPLORED_RE.search(text):
        r.solve_time = round(float(m[1]) + offset, 3)
        optimal = CUOPT_OPTIMAL_RE.search(text)
        r.status = RACE_STATUS["optimal" if optimal else "time limit"]
    if r.incumbents:
        r.primal_bound = r.incumbents[-1].objective
    if m := CUOPT_BEST_RE.search(text):
        r.dual_bound = float(m[2])
        if math.isfinite(float(m[3])):
            r.gap = float(m[3]) / 100.0
    return r


def offset_path(log: str) -> str:
    """Where `import-cuopt` records a run's clock offset: beside its log."""
    return log.removesuffix(".log") + ".offset"


def cuopt_offsets(
    log_times: str | None, runs: list[tuple[str, float]]
) -> list[float] | str:
    """Each run's clock offset, or why there is none: the solver clock's zero
    in seconds after the end of the model read, for each (run directory
    `<instance>/seed<k>`, process wall seconds).

    Nothing logs it, so it comes from two times of the log file as cuOpt
    wrote it, recorded in the file `log_times` (CUOPT_LOG_TIMES_RE).
    `cuopt_cli` creates the log right before it starts the read's timer, with
    its libraries loaded and CUDA set up (`run_single_file` in its source, at
    v26.10.01), so the read ended the logged read time after the log's birth;
    the solver's clock started the logged solve time before the log's last
    write.  An upper bound, by what passes between the solver last reading
    its clock and that write.

    A copied file is born when it is copied, so the times are recorded where
    the run was made.  Those of a copy give a negative offset: it was born
    after the log's last write, or as it was written.
    """
    if log_times is None:
        return "no --log-times"
    with open(log_times) as f:
        times = {
            m[1]: (float(m[2]), float(m[3]))
            for m in CUOPT_LOG_TIMES_RE.finditer(f.read())
        }
    offsets = []
    for src, wall in runs:
        with open(os.path.join(src, "cuopt.log")) as f:
            text = f.read()
        read, end = CUOPT_READ_RE.search(text), CUOPT_EXPLORED_RE.search(text)
        if not (read and end and CUOPT_BANNER_RE.search(text)):
            return f"{src}'s log lacks its read time, version banner or solve time"
        run = "/".join(os.path.normpath(src).split(os.sep)[-2:])
        if run not in times:
            return f"{log_times} has no birth and last write of {run}'s log"
        born, written = times[run]
        offset = (written - float(end[1])) - (born + float(read[1]))
        # The wall time is logged to 0.01 s.
        if offset < 0 or written - born > wall + 0.01:
            return f"{log_times}'s times of {run}'s log are not the run's"
        offsets.append(offset)
    return offsets


def cmd_import_cuopt(args: argparse.Namespace) -> None:
    """`stages.py import-cuopt`: lay a cuOpt run made outside `run` out as a
    tree's `cuopt` arm.  The source holds `<instance>/seed<k>/cuopt.log`, the
    solver's log file, and `<instance>/seed<k>/time`, `/usr/bin/time -v`'s
    record of the process; each log lands where `report` reads it, and the
    record as a CPU record `measure` would write (user + system seconds,
    wall seconds), so its busy threads read as a HiGHS run's do.  Each run's
    clock offset (`cuopt_offsets`, from `--log-times`) is recorded beside its
    log, for the `cuopt-aligned` arm; where there is none for a run, it says
    why and records none for any.  Refuses to overwrite a run already in the tree."""
    output = os.path.abspath(args.output)
    moves = []
    for inst in sorted(os.listdir(args.source)):
        inst_dir = os.path.join(args.source, inst)
        if not os.path.isdir(inst_dir):
            continue
        for seed_dir in sorted(os.listdir(inst_dir)):
            if not re.fullmatch(r"seed\d+", seed_dir):
                continue
            src = os.path.join(inst_dir, seed_dir)
            log = log_path(output, CUOPT_ARM, int(seed_dir[4:]), inst)
            if os.path.exists(log):
                die(f"{log} exists; import into a tree without that run")
            moves.append((src, log, cpu_path(output, CUOPT_ARM, seed_dir, inst)))
    if not moves:
        die(f"no <instance>/seed<k>/ runs in {args.source}")
    records, walls = [], []
    for src, log, cpu in moves:
        if not os.path.isfile(os.path.join(src, "cuopt.log")):
            die(f"{src} has no cuopt.log")
        with open(os.path.join(src, "time")) as f:
            fields = dict(
                line.strip().rsplit(": ", 1) for line in f if ": " in line.strip()
            )
        wall = 0.0
        for part in fields["Elapsed (wall clock) time (h:mm:ss or m:ss)"].split(":"):
            wall = wall * 60 + float(part)
        user = float(fields["User time (seconds)"])
        system = float(fields["System time (seconds)"])
        records.append(f"cpu {user + system:.17g} {wall:.17g}\n")
        walls.append(wall)
    offsets = cuopt_offsets(
        args.log_times, [(src, w) for (src, _, _), w in zip(moves, walls)]
    )
    for (src, log, cpu), record in zip(moves, records):
        os.makedirs(os.path.dirname(log), exist_ok=True)
        shutil.copyfile(os.path.join(src, "cuopt.log"), log)
        os.makedirs(os.path.dirname(cpu), exist_ok=True)
        with open(cpu, "w") as f:
            f.write(record)
    print(f"imported {len(moves)} cuOpt runs into {output}/{CUOPT_ARM}")
    if isinstance(offsets, str):
        print(f"no clock offsets recorded, so no {CUOPT_ALIGNED_ARM} arm: {offsets}")
        return
    for (_, log, _), offset in zip(moves, offsets):
        with open(offset_path(log), "w") as f:
            f.write(f"offset {offset:.3f}\n")
    print(
        f"clock offsets: {min(offsets):.2f} to {max(offsets):.2f} s,"
        f" median {median(offsets):.2f} s"
    )


def clip_late_runs(
    ph: ModuleType, results, tl: float, ran_at: float | None, shown: set[str]
) -> list[tuple[str, int, str, float]]:
    """Read every run that returned past `tl` and its grace as cut there.

    The harness clips a run's integral, proof and scored time at the limit,
    but its win count reads a finished run's final primal bound, which a run
    that returned late may have improved after the limit (#129: a race's HiGHS
    seats returned up to 233 s past a 600 s stop), as may any run scored at a
    `tl` shorter than it ran at.  Such a run is cut in place to its state at
    `tl`, so every table here and the per-run CSV read that state; the
    harness's own summary, printed first from its own reading of the logs,
    does not.  Its incumbents are those by `tl` and its grace, its primal
    bound the last of them; its status, a status it reached after `tl`, is
    the time limit; its dual bound, gap and P-D integral, which its log gives
    only as of its return, are unknown (the parser's unset values).  Its solve
    time stays as logged, for the late list and the SCIP table's lateness: the
    harness scores a run that is not `Optimal` at `tl` anyway.  A killed run
    without a report has no solve time and is not cut: the arms table's killed
    column counts it, and the harness already reads it off its incumbents.

    Returns (arm, seed, instance, returned at) for each run of the `shown`
    instances that returned past `ran_at`, the limit the tree ran at, and its
    grace: a run that was late, whatever `tl` cuts.  Without a manifest
    `ran_at` is None, the limit unknown, and nothing is listed.  Nor is a
    `cuopt-aligned` run: its offset, not a late return, is past the limit.
    """
    grace = ph.MIPFEAS_LIMIT_GRACE_S
    late = []
    for arm, seeds in sorted(results.items()):
        for seed, runs in sorted(seeds.items()):
            for inst, r in sorted(runs.items()):
                late_run = (
                    ran_at is not None
                    and arm != CUOPT_ALIGNED_ARM
                    and r.solve_time > ran_at + grace
                )
                if late_run and inst in shown:
                    late.append((arm, seed, inst, r.solve_time))
                if r.solve_time <= tl + grace:
                    continue
                unset = ph.SolveResult()
                # The cutoff `last_incumbent_at` reads the primal bound at.
                r.incumbents = [i for i in r.incumbents if i.time < tl + grace]
                r.primal_bound = (
                    r.incumbents[-1].objective if r.incumbents else unset.primal_bound
                )
                r.status = RACE_STATUS["time limit"]
                r.dual_bound, r.gap = unset.dual_bound, unset.gap
                r.pd_integral = unset.pd_integral
    return late


def print_late(
    late: list[tuple[str, int, str, float]], ran_at: float, grace: float
) -> None:
    """The runs that returned late, per arm, with by how much."""
    if not late:
        return
    print(f"\n### Late returns ({len(late)})\n")
    print(
        f"Runs that returned more than the {grace:g} s grace past the {ran_at:g} s"
        " limit they ran at.  Every table of this report but the harness's"
        " summary, and the per-run CSV, reads them cut at the report's limit:"
        " incumbents, primal bound, status (the time limit), proof and time;"
        " their dual bound and gap are unknown there.\n"
    )
    print(
        "| arm | seed | instance | returned at [s] | late by [s] |\n|---|---|---|---|---|"
    )
    for arm, seed, inst, at in late:
        print(f"| {arm} | {seed} | {inst} | {at:.1f} | {at - ran_at:.1f} |")


def race_costs(path: str) -> dict[str, float]:
    """A race's costs, keyed as `RACE_COSTS`: its HiGHS workers' cutoff and
    import time as a share of their run time; every worker's whole exchange
    time as a share of their thread time summed; their engines' adoption of
    the limits imports and cutoffs improved as a share of their run time; its
    setup seconds; and its
    time to search, until every HiGHS worker began its search or the race
    ended: the latest of their `search` times, the setup and the slowest
    presolve and pre-root chain together, a `-` (a worker that never began
    it: a stop, a limit, an error, its own or another worker's proof first)
    counting as the race's run time, which then makes the value a lower
    bound.  A cost whose lines the log lacks is left out (overhead lines: a
    build from before Stage 2; the others: a build that did not time them;
    all of them: a killed race)."""
    with open(path) as f:
        text = f.read()
    costs = {}
    rows = [tuple(map(float, m)) for m in OVERHEAD_RE.findall(text)]
    if (highs_run := sum(r[2] for r in rows)) > 0:
        costs[RACE_COSTS[0][0]] = sum(r[0] + r[1] for r in rows) / highs_run
    whole = [tuple(map(float, m)) for m in EXCHTIME_RE.findall(text)]
    if (wall := sum(w for _, w in whole)) > 0:
        costs[RACE_COSTS[1][0]] = sum(t for t, _ in whole) / wall
    if (adopt := ADOPT_RE.findall(text)) and highs_run > 0:
        costs[RACE_COSTS[2][0]] = sum(map(float, adopt)) / highs_run
    if setup := SETUP_RE.search(text):
        costs[RACE_COSTS[3][0]] = float(setup.group(1))
    run = RACE_TIME_RE.search(text)
    if (search := SEARCH_RE.findall(text)) and (run or "-" not in search):
        costs[RACE_COSTS[4][0]] = max(
            float(run.group(1)) if t == "-" else float(t) for t in search
        )
    return costs


def bound_counts(text: str) -> tuple[int, int] | None:
    """The bounds a race's HiGHS workers exported to the bound pool and
    imported from it, summed over the workers, from the race's log `text`;
    None for a log without a `boundpool` line (a build from before Stage 4, a
    race without bound sharing, a killed race)."""
    if not BOUNDPOOL_RE.search(text):
        return None
    rows = BOUNDS_RE.findall(text)
    return sum(int(r[0]) for r in rows), sum(int(r[1]) for r in rows)


def bound_sharing(path: str) -> tuple[float, int, int] | None:
    """A race's bound sharing: the bound pool's blocking time as a share of
    the HiGHS workers' run time, and the bounds they exported and imported
    (`bound_counts`); None where `bound_counts` is, or without run time."""
    with open(path) as f:
        text = f.read()
    counts = bound_counts(text)
    run = sum(float(m[2]) for m in OVERHEAD_RE.findall(text))
    if counts is None or run <= 0:
        return None
    return float(BOUNDPOOL_RE.findall(text)[-1]) / run, *counts


def lns_counts(path: str) -> tuple[dict[str, tuple[int, int, int]], bool] | None:
    """A race's LNS neighbourhoods, {operator: (tried, improved, decided)} over
    its LNS workers, decided being those that improved, proved nothing better
    or hit a limit (not those the race's stop cut short, or that failed), and whether an LNS worker found its final incumbent; None for a
    log without `lns` lines (a build from before Stage 3, a race without an
    LNS worker, a killed race)."""
    with open(path) as f:
        text = f.read()
    rows = LNS_RE.findall(text)
    if not rows:
        return None
    counts = dict.fromkeys(LNS_OPERATORS, (0, 0, 0))
    for _worker, op, tried, improved, no_better, limit in rows:
        t, i, d = counts.get(op, (0, 0, 0))
        decided = int(improved) + int(no_better) + int(limit)
        counts[op] = (t + int(tried), i + int(improved), d + decided)
    workers = {int(r[0]) for r in rows}
    found = race_incumbents(text)
    return counts, bool(found) and found[-1][2] in workers


def race_cpu(path: str) -> tuple[float, float] | None:
    """A race's busy threads, its process's CPU seconds over its run time
    (its workers' summed, from a build without the `racecpu` line), and the
    lowest CPU share of a worker's own wall time; None for a log without
    `cpu` lines (a build without per-worker CPU times, a killed race)."""
    with open(path) as f:
        text = f.read()
    rows = [tuple(map(float, m)) for m in CPU_RE.findall(text)]
    run = RACE_TIME_RE.search(text)
    if not rows or run is None or float(run.group(1)) <= 0:
        return None
    shares = [cpu / wall for cpu, wall in rows if wall > 0]
    whole = RACE_CPU_RE.search(text)
    cpu = float(whole.group(1)) if whole else sum(c for c, _ in rows)
    return cpu / float(run.group(1)), min(shares, default=0.0)


def cpu_path(output: str, arm: str, seed: int | str, name: str) -> str:
    """Where `run` records a HiGHS run's CPU and wall time: beside the
    harness, not in its log, which the harness owns."""
    seed_dir = seed if isinstance(seed, str) else f"seed{seed}"
    return os.path.join(
        arm_dir(os.path.join(output, "_harness", "cpu"), arm), seed_dir, f"{name}.txt"
    )


def highs_cpu(path: str) -> tuple[float, None] | None:
    """A HiGHS run's busy threads, its process tree's CPU seconds over its
    wall time; None where `run` recorded none (a tree from before it did, or
    none `run` made)."""
    if not os.path.isfile(path):
        return None
    with open(path) as f:
        cpu, wall = map(float, f.read().split()[1:3])
    return (cpu / wall, None) if wall > 0 else None


def declared_busy(records: dict, arm: str) -> str:
    """An arm's declared busy threads: a race's thread count, `+N` for a side
    root LP race on N threads while the seats are at their roots, or a HiGHS
    arm's thread count.  From its manifest record, else by the rule at the
    default --workers (none `run` made).  A HiGHS record from HiGHS 1.15.1
    (before mip-concurrent #116) searched with one worker, and `all` ran its
    heuristics on its N threads in bursts, shown `1+N`: its `busy_threads`
    is 1 or absent, its `heuristic_threads` N or absent.  Today's record
    always carries `heuristic_threads` 0, so one without it is from 1.15.1."""
    rec = records.get(arm)
    if arm in CUOPT_ARMS:
        # Run outside `run`, so no record declares it (`?`): its threads are
        # on its command line, its busy threads measured.
        return "?"
    if arm in RACE_ARMS:
        rec = rec or {}
        busy = rec.get("busy_threads") or race_threads(
            arm, rec.get("workers", DEFAULT_WORKERS)
        )
        side = rec.get("root_lp_threads", root_lp_threads(arm))
        return f"{busy}+{side}" if side else str(busy)
    if rec is None:
        return str(highs_threads(DEFAULT_WORKERS))
    if "heuristic_threads" not in rec:
        threads = rec.get("threads", highs_threads(DEFAULT_WORKERS))
        rec = {"busy_threads": 1, "heuristic_threads": threads if arm == "all" else 0}
    busy, burst = rec.get("busy_threads", 1), rec["heuristic_threads"]
    return f"{busy}+{burst}" if burst else str(busy)


def declared_gpu(records: dict, arm: str) -> str | None:
    """Whether an arm ran on a GPU: a race arm whose manifest record names a
    device (a CUDA build's first seat runs the long-lived GPU arm, #139), or
    `all` (mip-heuristics' GPU defaults, #145), `cuopt` always, `vanilla`
    and `scip` never; None for an `all` record from before #145, which names
    no device."""
    if arm in CUOPT_ARMS:
        return "GPU"
    rec = records.get(arm) or {}
    if arm in RACE_ARMS or (arm == "all" and "gpu" in rec):
        return "GPU" if rec.get("gpu") else "CPU"
    return "CPU" if arm in UNSTAGED_ARMS else None


def cmd_measure(args: argparse.Namespace) -> None:
    """`stages.py measure`, the wrapper `run` puts round each harness process:
    run the command to its end, record the CPU seconds (user + system) it and
    every descendant it waited for used, from wait4, and its wall seconds in
    `--cpu-file`, and exit with its status.  The wrapper, not the driver,
    writes the record, so a harness orphaned by a killed driver still
    records the run it finishes.  Per process, so it holds under --jobs."""
    started = time.monotonic()
    # stdout and stderr are the driver's runner file, inherited; so is the
    # lock, which the harness must hold too.
    proc = subprocess.Popen(
        args.command,
        pass_fds=() if args.lock_fd is None else (args.lock_fd,),
    )
    _, status, usage = os.wait4(proc.pid, 0)
    wall = time.monotonic() - started
    # Reaped here; tell Popen, so it never waits on the pid again.
    proc.returncode = os.waitstatus_to_exitcode(status)
    os.makedirs(os.path.dirname(args.cpu_file), exist_ok=True)
    tmp = args.cpu_file + ".tmp"
    with open(tmp, "w") as f:
        f.write(f"cpu {usage.ru_utime + usage.ru_stime:.17g} {wall:.17g}\n")
    os.replace(tmp, args.cpu_file)
    sys.exit(proc.returncode)


def load_race_results(
    ph: ModuleType, output: str, arm: str, as_returned: bool = True
) -> dict:
    """{seed: {instance: SolveResult}} for one traced arm, as `load_results`
    lays them out; a `scip` run scored as returned unless `as_returned` is
    off."""
    out: dict[int, dict] = {}
    runs_dir = arm_dir(output, arm)

    def parse(ph: ModuleType, log: str):
        if arm == CUOPT_ALIGNED_ARM:
            with open(offset_path(log)) as f:
                return parse_cuopt_log(ph, log, float(f.read().split()[1]))
        return (parse_cuopt_log if arm == CUOPT_ARM else parse_race_log)(ph, log)

    for seed_dir in sorted(os.listdir(runs_dir)):
        if not seed_dir.startswith("seed"):
            continue
        seed = int(seed_dir.removeprefix("seed"))
        logs = os.path.join(runs_dir, seed_dir)
        out[seed] = {
            f.removesuffix(".log"): parse(ph, os.path.join(logs, f))
            for f in sorted(os.listdir(logs))
            if f.endswith(".log")
        }
        if arm == SCIP_ARM and as_returned:
            for f, r in out[seed].items():
                scip_as_returned(ph, r, os.path.join(logs, f"{f}.log"))
    return out


def has_arm(output: str, arm: str) -> bool:
    """Whether the tree has an arm's runs; `cuopt-aligned`'s are `cuopt`'s,
    once every one of them has a clock offset."""
    runs_dir = arm_dir(output, arm)
    return os.path.isdir(runs_dir) and (
        arm != CUOPT_ALIGNED_ARM
        or all(
            os.path.isfile(offset_path(os.path.join(d, f)))
            for d, _, files in os.walk(runs_dir)
            for f in files
            if f.endswith(".log")
        )
    )


def scip_as_returned(ph: ModuleType, r, path: str) -> None:
    """Score a `scip` run on the solutions SCIP returned, in place (#155).

    SCIP's concurrent solve returns only the winning solver's solutions, but
    the driver's trace times every solver's new best, so on a run where a
    losing solver found better, the trace holds solutions SCIP never gave
    back.  Every trace incumbent better than SCIP's final primal bound (by
    more than 1e-6 relative) is dropped; all of them when it returned none,
    though a killed run that returned nothing is left as it is.
    When the returned objective is then not among the kept incumbents, the
    trace's improving filter hid it, which happens only if it was found after
    the first dropped incumbent, so it is put in at that incumbent's time: the
    earliest it can have been found.  The kept incumbents keep their trace
    times, from whichever solver found them, which deterministic mode does not
    show while it runs: generous to SCIP, as the inserted time is.
    """
    z = r.primal_bound

    def same(v: float) -> bool:
        return abs(v - z) <= 1e-6 * max(1.0, abs(z))

    if not r.incumbents or (math.isfinite(z) and same(r.incumbents[-1].objective)):
        return
    # Killed before it returned: nothing to score against (and a killed
    # driver prints no trace anyway).
    if r.killed and not math.isfinite(z):
        return
    if math.isfinite(z):
        with open(path) as f:
            sense = SCIP_SENSE_RE.search(f.read())
        if sense is None:
            die(f"{path}: no objective sense in SCIP's log")
        sign = 1.0 if sense[1] == "minimize" else -1.0
        dropped = [
            k
            for k, i in enumerate(r.incumbents)
            if sign * i.objective < sign * z and not same(i.objective)
        ]
    else:
        dropped = list(range(len(r.incumbents)))
    if not dropped:
        return
    kept = [i for k, i in enumerate(r.incumbents) if k not in dropped]
    if math.isfinite(z) and not any(same(i.objective) for i in kept):
        first = dropped[0]
        kept.insert(first, ph.Incumbent(r.incumbents[first].time, z, "", 0))
    r.incumbents = kept


def print_overhead(output: str, arms: list[str], instances: list[str]) -> None:
    """Race costs per race arm that reports them, seed by seed: per cost of
    `RACE_COSTS`, the instances whose log has it, and its median and maximum
    over them."""
    rows = []
    for a in (a for a in arms if a in RACE_ARMS):
        for seed_dir in sorted(os.listdir(os.path.join(output, a))):
            if not seed_dir.startswith("seed"):
                continue
            logs = os.path.join(output, a, seed_dir)
            found = [
                race_costs(log)
                for i in instances
                if os.path.isfile(log := os.path.join(logs, f"{i}.log"))
            ]
            for cost, fmt in RACE_COSTS:
                if col := [c[cost] for c in found if cost in c]:
                    rows.append(
                        (a, seed_dir, cost, len(col), median(col), max(col), fmt)
                    )
    if not rows:
        return
    print("\n### Exchange overhead\n")
    print(
        "Per race: the cutoff and import time of the HiGHS workers as a share "
        "of their run time; the whole exchange (every worker's publishes with "
        "their checks, pool reads, cutoffs, imports and bound exchange, waits "
        "for a pool's lock included) as a share of the workers' thread time; "
        "the HiGHS workers' adoption of the upper limits their imports and "
        "cutoffs improved (HiGHS's propagation, reduced-cost fixing, objective "
        "cliques and node pruning, as after its own incumbents; in neither "
        "share before it) as a share of their run time; "
        "the race's setup, from its start until its workers start; and its "
        "time to search, from its start until every HiGHS worker began its "
        "search (presolve, setup, trivial heuristics and the mip-heuristics "
        "pre-root chain done; root node starting) or the race ended, a lower "
        "bound where a worker never began it.  The race's clock and primal "
        "integral include both times.  Polls of an unchanged pool are not "
        "timed.  Each cost over the instances whose log has it.\n"
    )
    print("| arm | seed | cost | instances | median | max |\n|---|---|---|---|---|---|")
    for a, seed, cost, n, mid, worst, fmt in rows:
        print(
            f"| {a} | {seed.removeprefix('seed')} | {cost} | {n} "
            f"| {mid:{fmt}} | {worst:{fmt}} |"
        )


def root_lp(path: str) -> tuple[float | None, bool, str | None]:
    """A race log's `root LP` time, from the race's start to the first root
    LP solution any seat published (#75), and whether it is one: for `root LP
    none` the race's run time (its `time` line), a lower bound, so a race cut
    at the limit before its root LP counts as root-LP-bound and one solved in
    presolve does not (None for a log without the line, from before #75,
    or without its run time); and its side root LP
    race's winner (`ipx`, `pdlp`, `none`; None when the side race was off or
    the log predates it)."""
    seconds, reached, none, run, winner = None, False, False, None, None
    with open(path) as f:
        for ln in f:
            parts = ln.split()
            if parts[:1] == ["time"] and len(parts) == 2:
                run = float(parts[1])
            elif parts[:3] == ["root", "LP", "race"]:
                if len(parts) >= 4 and parts[3] != "off":
                    winner = parts[3]
            elif parts[:2] == ["root", "LP"] and len(parts) == 3:
                if parts[2] == "none":
                    none = True
                else:
                    seconds, reached = float(parts[2]), True
    return (seconds if reached else run if none else None), reached, winner


def print_root_lp(
    output: str, arms: list[str], instances: list[str], tl: float
) -> None:
    """Per instance, each race arm's median `root LP` time over its seeds and,
    for an arm with the side root LP race, who won it how often.  An instance
    is root-LP-bound when the base arm of a `COMPARISONS` pair against a side
    race arm (stage4 for stage4-rootlp) takes more than ROOT_LP_BOUND_SHARE
    of the time limit to its root LP (median over seeds, a race without one
    counting its run time); `--instances` with that list reports them on
    their own (#98)."""
    race = [a for a in arms if a in RACE_ARMS]
    if not any(root_lp_threads(a) for a in race):
        return
    deciders = sorted(
        {
            b
            for x, b in COMPARISONS
            if x in race and b in race and root_lp_threads(x) and not root_lp_threads(b)
        }
    )
    times: dict[str, dict[str, list[float]]] = {a: {} for a in race}
    censored: dict[str, set[str]] = {a: set() for a in race}
    wins: dict[str, dict[str, int]] = {a: {} for a in race}
    for a in race:
        for seed_dir in sorted(os.listdir(os.path.join(output, a))):
            if not seed_dir.startswith("seed"):
                continue
            for i in instances:
                log = os.path.join(output, a, seed_dir, f"{i}.log")
                if not os.path.isfile(log):
                    continue
                seconds, reached, winner = root_lp(log)
                if seconds is not None:
                    times[a].setdefault(i, []).append(seconds)
                    if not reached:
                        censored[a].add(i)
                if winner is not None:
                    wins[a][winner] = wins[a].get(winner, 0) + 1
    bound = [
        i
        for i in instances
        if any(
            median(times[a][i]) > ROOT_LP_BOUND_SHARE * tl
            for a in deciders
            if i in times[a]
        )
    ]
    print("\n### Root LP\n")
    print(
        "Median seconds from the race's start (setup and presolve included) to"
        " the first root LP solution a seat published, over the seeds (`>=`: a"
        " seed reached none, counted at its run time, so the median is a lower"
        " bound; `-`: no log).  Root-LP-bound (`*`): "
        + (" or ".join(deciders) if deciders else "no arm paired with a side race arm")
        + f" takes over {ROOT_LP_BOUND_SHARE:.0%} of {tl:g} s to it.\n"
    )
    print(f"| instance | {' | '.join(race)} |\n|---|{'---|' * len(race)}")
    for i in instances:
        cells = (
            f"{'>=' if i in censored[a] else ''}{median(times[a][i]):.2f}"
            if i in times[a]
            else "-"
            for a in race
        )
        print(f"| {i}{' *' if i in bound else ''} | {' | '.join(cells)} |")
    for a in (a for a in race if wins[a]):
        won = ", ".join(f"{w} {n}" for w, n in sorted(wins[a].items()))
        print(f"\n{a}'s side root LP race won by: {won}.")
    print(
        "\nRoot-LP-bound: "
        + (", ".join(bound) + " (report them with `--instances`)" if bound else "none")
        + "."
    )


def print_bounds(output: str, arms: list[str], instances: list[str]) -> None:
    """Bound sharing per race arm that reports it, seed by seed: the median
    and the largest blocking-time share over the instances, and the bounds
    exported and imported in all."""
    rows = []
    for a in (a for a in arms if a in RACE_ARMS):
        for seed_dir in sorted(os.listdir(os.path.join(output, a))):
            logs = os.path.join(output, a, seed_dir)
            found = [
                b
                for i in instances
                if os.path.isfile(log := os.path.join(logs, f"{i}.log"))
                and (b := bound_sharing(log)) is not None
            ]
            if seed_dir.startswith("seed") and found:
                shares = [b[0] for b in found]
                rows.append(
                    (
                        a,
                        seed_dir,
                        len(found),
                        median(shares),
                        max(shares),
                        sum(b[1] for b in found),
                        sum(b[2] for b in found),
                    )
                )
    if not rows:
        return
    print("\n### Bound sharing\n")
    print(
        "Time blocked on the bound pool's shard locks as a share of the HiGHS workers' run time, and the bounds they exported and imported.\n"
    )
    print(
        "| arm | seed | instances | median blocked | max blocked | exported | imported |\n"
        "|---|---|---|---|---|---|---|"
    )
    for a, seed, n, mid, worst, exported, imported in rows:
        print(
            f"| {a} | {seed.removeprefix('seed')} | {n} | {mid:.4%} | {worst:.4%} "
            f"| {exported} | {imported} |"
        )


def measure_busy(
    output: str, a: str, seed_dir: str, i: str
) -> tuple[float, float | None] | None:
    """One run's measured busy threads (`race_cpu` or `highs_cpu`), None
    without a log or a CPU record."""
    log = os.path.join(arm_dir(output, a), seed_dir, f"{i}.log")
    if not os.path.isfile(log):
        return None
    if a in RACE_ARMS:
        return race_cpu(log)
    return highs_cpu(cpu_path(output, a, seed_dir, i))


def print_busy(
    output: str,
    arms: list[str],
    instances: list[str],
    busy: dict[str, str],
    measured: bool,
) -> None:
    """Busy threads per arm, seed by seed, declared and measured: a race's
    process CPU time over its run time, and the lowest worker's CPU share of
    its wall time; a HiGHS run's process CPU time over its wall time."""

    rows, unmeasured = [], []
    for a in arms:
        for seed_dir in sorted(os.listdir(arm_dir(output, a))):
            if not seed_dir.startswith("seed"):
                continue
            found = [
                m
                for i in instances
                if (m := measure_busy(output, a, seed_dir, i)) is not None
            ]
            if found:
                rows.append((a, seed_dir, found))
            # In a tree `run` made, a HiGHS run with a log and no CPU record:
            # one run before it measured them.
            missing = measured and sum(
                os.path.isfile(os.path.join(arm_dir(output, a), seed_dir, f"{i}.log"))
                and highs_cpu(cpu_path(output, a, seed_dir, i)) is None
                for i in instances
                if a not in RACE_ARMS
            )
            if missing:
                unmeasured.append(
                    f"{a} seed {seed_dir.removeprefix('seed')}: {missing}"
                )
    if not rows and not unmeasured:
        return
    print("\n### Busy threads\n")
    print(
        "Declared: the threads the arm keeps busy (the manifest's `busy_threads`);"
        " a HiGHS arm's plain count: its threads, its tree search on all of them,"
        " plus two long-lived heuristic threads for a CUDA build's `all` that saw"
        " a device;"
        " a HiGHS arm's `1+N` (a tree run on HiGHS 1.15.1): one search worker,"
        " and heuristics on N threads in bursts; a race's `T+N`: T threads,"
        " and a side root LP race on N threads while its seats are at their"
        " roots."
        "  Measured, median and minimum over the instances: for a race, its"
        " process's CPU seconds over its run time, a multi-threaded seat's"
        " engine threads and a side root LP race's included (from a build"
        " without the `racecpu` line: its workers' own threads only, a side"
        " race's `+N` declared only); for a HiGHS arm, the CPU"
        " seconds of its harness process and the HiGHS run under it over that"
        " process's wall time; for scip, its driver process's.  Lowest CPU"
        " share: per race, the lowest share of"
        " a worker's own wall time it had the CPU for (well below 1: the worker"
        " waited, or shared a CPU), its median and minimum over the"
        " instances.\n"
    )
    print(
        "| arm | seed | declared | instances | median | min | lowest CPU share |\n"
        "|---|---|---|---|---|---|---|"
    )
    for a, seed, found in rows:
        threads = [b for b, _ in found]
        shares = [s for _, s in found if s is not None]
        cells = f"{median(threads):.2f} | {min(threads):.2f}"
        share = f"{median(shares):.1%} median, {min(shares):.1%} min" if shares else "-"
        print(
            f"| {a} | {seed.removeprefix('seed')} | {busy[a]} | {len(found)} "
            f"| {cells} | {share} |"
        )
    if unmeasured:
        print(
            "\nHiGHS runs with a log but no CPU record, left out above: "
            + "; ".join(unmeasured)
        )


def print_hardware(manifest: dict) -> None:
    """The tree's hardware protocol: cores, pinning and each invocation's
    frequency policy (bench/README.md)."""
    m = manifest.get("machine", {})
    # A list of the distinct widths; an int in a tree's older record.
    smt = m.get("threads_per_core") or "?"
    smt = "/".join(map(str, smt)) if isinstance(smt, list) else smt
    print("\n### Hardware\n")
    print(
        f"- {m.get('cpu') or 'unknown CPU'}: {m.get('physical_cores') or '?'}"
        f" physical cores, {smt} threads per core, {m.get('hw_threads')} CPUs"
    )
    pinning = manifest.get("pinning")
    print(
        "- pinning: "
        + (f"CPUs {','.join(map(str, pinning))}, one per core" if pinning else "none")
    )
    for inv in manifest.get("invocations", []):
        f = inv.get("frequency")
        if f is None:
            continue
        turbo = {True: "on", False: "off", None: "unknown"}[f["turbo"]]
        print(
            f"- {inv['started']}: {'/'.join(f['driver']) or '?'},"
            f" governor {'/'.join(f['governor']) or '?'}, turbo {turbo}"
            + (f", max {max(f['max_khz']) / 1e6:.2f} GHz" if f["max_khz"] else "")
        )


def print_lns(output: str, arms: list[str], instances: list[str]) -> None:
    """LNS per race arm that reports it, seed by seed, over the instances
    whose log has `lns` lines: each operator's neighbourhoods tried and
    improving, and the races whose final incumbent an LNS worker found."""
    rows = []
    for a in (a for a in arms if a in RACE_ARMS):
        for seed_dir in sorted(os.listdir(os.path.join(output, a))):
            logs = os.path.join(output, a, seed_dir)
            races = [
                c
                for i in instances
                if os.path.isfile(log := os.path.join(logs, f"{i}.log"))
                and (c := lns_counts(log)) is not None
            ]
            if seed_dir.startswith("seed") and races:
                rows.append((a, seed_dir, races))
    if not rows:
        return
    print("\n### LNS\n")
    print(
        "Neighbourhoods tried and improving the pool per operator, summed over the instances;"
        " success = improved / (improved + no better + limit), leaving out the ones the race's"
        " stop cut short.  Final: races whose last incumbent an LNS worker found.\n"
    )
    head = " | ".join(f"{op} tried | improved | success" for op in LNS_OPERATORS)
    print(f"| arm | seed | instances | {head} | final by LNS |")
    print(f"|---|---|---|{'---|' * 3 * len(LNS_OPERATORS)}---|")
    for a, seed, races in rows:
        cells = []
        for op in LNS_OPERATORS:
            tried = sum(c[op][0] for c, _ in races)
            improved = sum(c[op][1] for c, _ in races)
            decided = sum(c[op][2] for c, _ in races)
            rate = f"{improved / decided:.1%}" if decided else "-"
            cells += [str(tried), str(improved), rate]
        final = sum(by_lns for _, by_lns in races)
        print(
            f"| {a} | {seed.removeprefix('seed')} | {len(races)} | {' | '.join(cells)} "
            f"| {final}/{len(races)} |"
        )


def scip_extras(path: str) -> tuple[float, str] | None:
    """The SCIP driver's own lines in a `scip` log: its presolve seconds
    (SCIP's concurrent solve presolves once, serially, before its solvers
    start) and its trace check (`ok` when the trace's last objective is SCIP's
    final primal bound); None for a log without them (a killed run)."""
    with open(path) as f:
        text = f.read()
    # The last: the driver prints them after SCIP's own log.
    presolve = SCIP_PRESOLVE_RE.findall(text)
    check = SCIP_CHECK_RE.findall(text)
    if not presolve or not check:
        return None
    return float(presolve[-1]), check[-1]


def print_scip(
    output: str, arms: list[str], instances: list[str], results: dict, tl: float
) -> None:
    """Per `scip` run: its presolve time, its run time and how far past the
    limit it returned, its incumbents and its trace check."""
    if SCIP_ARM not in arms:
        return
    print("\n### SCIP\n")
    print(
        "The scip arm: SCIP's concurrent solve through bench/scip/scip_trace.cpp,"
        " a driver that times each new best solution any of its solvers finds."
        "  Presolve: SCIP's presolve, run once and serially before its solvers"
        " start.  Over: seconds past the limit it returned.  Incumbents: those"
        " scored, as returned (see bench/README.md) and by the report's limit."
        "  Trace check: whether the trace's last"
        " objective is SCIP's final primal bound, as the run returned.\n"
    )
    print(
        "| instance | seed | presolve [s] | time [s] | over [s] | incumbents "
        "| trace check |\n|---|---|---|---|---|---|---|"
    )
    for seed, runs in sorted(results[SCIP_ARM].items()):
        for i in (i for i in instances if i in runs):
            r = runs[i]
            extras = scip_extras(log_path(output, SCIP_ARM, seed, i))
            presolve, check = (
                ("-", "-") if extras is None else (f"{extras[0]:.1f}", extras[1])
            )
            # A killed run returned no time.
            times = (
                "- | -"
                if r.killed
                else f"{r.solve_time:.1f} | {max(0.0, r.solve_time - tl):.1f}"
            )
            print(
                f"| {i} | {seed} | {presolve} | {times} | {len(r.incumbents)} | {check} |"
            )


def print_per_instance(
    output: str,
    arms: list[str],
    instances: list[str],
    per_arm: dict,
    results: dict,
) -> None:
    """The primal integral of every instance under every arm, from the
    harness's seed-median run, a race arm's followed by the bounds its HiGHS
    workers exported and imported, summed over every seed it ran on the
    instance with bound sharing: whether sharing fired there at all, beside
    what the arm scored.  Summed rather than the median run's own, since the
    question is whether sharing fires on the instance: a sum answers it from
    every run, whichever run the harness's median picks."""
    print("\n### Primal integral per instance\n")
    print(
        "From the harness's seed-median run; after a race arm that shared bounds, the bounds"
        " its HiGHS workers exported / imported, summed over its seeds.\n"
    )
    print(f"| instance | {' | '.join(arms)} |")
    print(f"|---|{'---|' * len(arms)}")
    for i in instances:
        cells = []
        for a in arms:
            cell = f"{per_arm[a][i]['primal_integral']:.4f}"
            if a in RACE_ARMS:
                shared = []
                for seed in sorted(s for s, runs in results[a].items() if i in runs):
                    with open(log_path(output, a, seed, i)) as f:
                        counts = bound_counts(f.read())
                    if counts is not None:
                        shared.append(counts)
                if shared:
                    exported, imported = map(sum, zip(*shared))
                    cell += f" ({exported}/{imported})"
            cells.append(cell)
        print(f"| {i} | {' | '.join(cells)} |")


def parse_pair(text: str) -> tuple[str, str]:
    """`A/B`, two different arms: the numerator and the denominator of a pair."""
    a, sep, b = text.partition("/")
    if not sep or a not in ARMS or b not in ARMS or a == b:
        raise argparse.ArgumentTypeError(f"{text!r} is not A/B, two different arms")
    return a, b


def print_paired(
    ar: ModuleType,
    results: dict[str, dict[int, dict[str, Any]]],
    score: Callable[[Any, str], float],
    pairs: list[tuple[str, str]],
    instances: list[str],
    busy: dict[str, str],
    gpu: dict[str, str | None],
) -> None:
    """Each pair's paired per-instance log-ratio of the primal integral.

    Everything is the harness's: `seed_paired_values` gives each arm's
    integral per instance as the shifted geometric mean over the seeds both
    arms ran, so the ratio is that of the arms' SGMs over every paired run,
    and names the instances whose seed sets differ (a failed or missing
    run), which flags the pair: it is compared only on the common seeds, so
    an arm cannot gain by losing its bad runs unseen.  `paired` gives the
    ratio, its t_{n-1} interval and p, the median ratio and the sign test.
    A pair whose arms keep different numbers of threads busy is labelled
    with both: its difference includes the CPU each arm had; likewise a
    pair of which one arm ran on a GPU and the other did not.
    """
    shift = ar.MIPFEAS_SHIFT
    rows, per_instance = [], {}
    for a, b in pairs:
        sp = ar.seed_paired_values(results, a, b, instances, score, shift)
        seeds = [
            len(set(sp.differing[i][0]) & set(sp.differing[i][1]))
            if i in sp.differing
            else sum(1 for runs in results[a].values() if i in runs)
            for i in sp.instances
        ]
        label = f"{a}/{b}" + (" (A/A)" if twin_of(b) == a else "")
        if len(sp.instances) < 2:
            rows.append(
                f"| {label} | {len(sp.instances)} | - | - | - | - | - | - | - | too few instances |"
            )
            continue
        st = ar.paired(sp.a, sp.b, shift)
        diffs = [math.log(x + shift) - math.log(y + shift) for x, y in zip(sp.a, sp.b)]
        per_instance[label] = dict(zip(sp.instances, diffs))
        verdict = (
            "better" if st.ci_hi < 1.0 else "worse" if st.ci_lo > 1.0 else "undecided"
        )
        # An instance with no common seed is dropped from the pair, which
        # loses its seeds as surely as one paired on fewer.
        if sp.differing or sp.unpaired:
            verdict += ", unequal seeds"
        if busy[a] != busy[b]:
            verdict += f", busy threads {busy[a]}/{busy[b]}"
        if gpu[a] and gpu[b] and gpu[a] != gpu[b]:
            verdict += f", {gpu[a]}/{gpu[b]}"
        span = f"{min(seeds)}" + (f"-{max(seeds)}" if max(seeds) > min(seeds) else "")
        rows.append(
            f"| {label} | {st.n} | {span} | {st.ratio:.3f} "
            f"| [{st.ci_lo:.3f}, {st.ci_hi:.3f}] | {st.p:.3f} "
            f"| {st.median_ratio:.3f} | {st.better}/{st.tied}/{st.worse} "
            f"| {st.sign_p:.3f} | {verdict} |"
        )
    if not rows:
        return
    print("\n### Paired comparisons\n")
    print(
        "Primal integral, numerator over denominator; lower is better.  Each"
        " instance's integral is the SGM over the seeds both arms ran (the arms"
        " table above shows one seed-median run).  Ratio, 95% CI and p: the"
        " harness's paired log-ratio, exp(mean +- t se), t the 97.5% point of t with"
        " n - 1 degrees of freedom, and its two-sided t p-value.  Median ratio:"
        " exp(median log-ratio).  Sign p: the sign test."
        "  Verdict: better or worse when the interval excludes 1, else undecided;"
        " `unequal seeds`: the arms ran different seeds on some instance (a failed"
        " or missing run), compared on the common ones; `busy threads A/B`: the"
        " arms keep A and B threads busy (see Busy threads); `GPU/CPU`: one arm ran"
        " on a GPU (a CUDA build's long-lived GPU arm), the other did not.  An A/A pair runs one"
        " binary under two labels at different seeds: its interval is the noise.\n"
    )
    print(
        "| pair | instances | seeds | ratio | 95% CI | p | median ratio "
        "| better/tied/worse | sign p | verdict |\n|---|---|---|---|---|---|---|---|---|---|"
    )
    print("\n".join(rows))
    if not per_instance:
        return
    print("\n### Paired log-ratio per instance\n")
    print(
        f"log((numerator + {shift:g}) / (denominator + {shift:g})); negative: the"
        " numerator is better.\n"
    )
    print(f"| instance | {' | '.join(per_instance)} |")
    print(f"|---|{'---|' * len(per_instance)}")
    for i in instances:
        cells = (f"{d[i]:+.3f}" if i in d else "-" for d in per_instance.values())
        print(f"| {i} | {' | '.join(cells)} |")


def cmd_report(args: argparse.Namespace) -> None:
    """The harness's own summary of its arms, then every arm side by side and a per-run CSV."""
    output = os.path.abspath(args.output)
    resolve_defaults(args, output)
    bench = harness_bench(output, args.build_dir)
    arms = args.arms or [a for a in ARMS if has_arm(output, a)]
    absent = [a for a in arms if not has_arm(output, a)]
    if absent:
        die(f"no runs of {' '.join(absent)} in {output}")
    if not arms:
        die(f"no arm's runs in {output}")
    unpaired = {a for p in args.pairs or () for a in p if a not in arms}
    if unpaired:
        die(f"--pairs names {' '.join(sorted(unpaired))}, not among the report's arms")
    harness_arms = [a for a in HARNESS_ARMS if a in arms]
    selection = ["--instances", args.instances] if args.instances else []
    if harness_arms:
        subprocess.run(
            [
                sys.executable,
                os.path.join(bench, "analyze_results.py"),
                output,
                "--configs",
                *harness_arms,
                "--time-limit",
                f"{args.time_limit:g}",
                "--summary",
                *selection,
            ],
            check=True,
        )
    # The pinned harness's parser, reference objectives, seed aggregation and
    # win count, so these columns cannot drift from its own.
    ar = import_harness(bench, "analyze_results")
    ph = import_harness(bench, "parse_highs_log")

    tl = args.time_limit
    results = ar.load_results(output, harness_arms) if harness_arms else {}
    for arm in arms:
        if arm in TRACED_ARMS:
            results[arm] = load_race_results(ph, output, arm)
    if args.instances:
        results, _ = ar.filter_results(
            results, ar.read_instance_list(args.instances), None
        )
    instances = ar.get_common_instances(results, arms)
    # Read before any run is cut, and the scip arm as recorded.
    recorded = {
        a: load_race_results(ph, output, a, False) if a == SCIP_ARM else results[a]
        for a in arms
    }
    aligned = recorded.pop(CUOPT_ALIGNED_ARM, None)
    traces = trace_rows(recorded, instances)
    # The same rows with the `cuopt` arm's on the common clock.
    aligned_traces = aligned and trace_rows(recorded | {CUOPT_ARM: aligned}, instances)
    # Late against the limit the tree ran at, which a report at a shorter
    # `tl` does not change; every run is still read cut at `tl`.
    ran_at = (read_manifest(output) or {}).get("time_limit")
    late = clip_late_runs(ph, results, tl, ran_at, set(instances))
    # The harness's runs the cut changed: returned past `tl` and its grace.
    cut = sum(
        r.solve_time > tl + ph.MIPFEAS_LIMIT_GRACE_S
        for a in harness_arms
        for runs in results[a].values()
        for i, r in runs.items()
        if i in instances
    )
    if cut:
        print(
            f"\nThe harness's summary above reads its logs uncut: {cut} of its"
            f" runs returned past the {tl:g} s limit and its grace, and their"
            " final values there are as of their return.  The tables below"
            " read them cut at the limit."
        )
    z = ar.parse_mipfeas_z(os.path.join(bench, "mipfeas_optimal_objective.csv"))
    agg = ar.aggregate_results(results, arms, tl)
    ref = args.reference if args.reference in arms else None

    def metrics(r, ref_z: float | None) -> dict[str, object]:
        # Counted at `tl`, so a tree run at a longer limit scores as if cut
        # there.  "opt. found", "opt. proven" and the scored solve time are
        # the harness's.
        t1 = r.time_to_first_feasible
        gap = ar.score_gap(r, tl, ref_z)
        return {
            "feasible": t1 is not None and t1 < tl + ph.MIPFEAS_LIMIT_GRACE_S,
            "t_first": t1,
            "primal_bound": r.primal_bound,
            "reference": ref_z,
            "primal_integral": round(r.mipfeas_integral(tl, ref_z), 6),
            "opt_found": ar.opt_found(r, tl, ref_z),
            "opt_proven": ar.opt_proven(r, tl),
            "solve_time": ar.scored_time(r, tl),
            "status": r.status,
            "killed": r.killed,
            "primal_gap": ar.missing_gap() if gap is None else gap,
        }

    per_arm = {a: {i: metrics(agg[a][i], z.get(i)) for i in instances} for a in arms}
    print(f"\n## Arms ({len(instances)} instances, {tl:g} s, seed-median run)\n")
    print(
        "| arm | PI SGM | feasible | opt. found | opt. proven | time SGM [s] "
        f"| wins vs {ref or '-'} | losses vs {ref or '-'} "
        "| first SGM [s] | gap SGM | killed |"
    )
    print("|---|---|---|---|---|---|---|---|---|---|---|")
    for a in arms:
        ms = list(per_arm[a].values())
        pi = ar.shifted_geomean([m["primal_integral"] for m in ms], ar.MIPFEAS_SHIFT)
        t = ar.shifted_geomean([m["solve_time"] for m in ms], 1.0)
        # The time to the first incumbent over the runs feasible by the
        # limit, and the primal gap at the limit with a run that found none
        # at the harness's missing value.
        t1s = [m["t_first"] for m in ms if m["feasible"]]
        first = f"{ar.shifted_geomean(t1s, 1.0):.1f}" if t1s else "-"
        gap = ar.shifted_geomean([m["primal_gap"] for m in ms], 0.001)
        killed = sum(bool(m["killed"]) for m in ms)
        counts = [
            sum(bool(m[k]) for m in ms) for k in ("feasible", "opt_found", "opt_proven")
        ]
        # Pairwise against the reference, with the harness's own rule:
        # strictly better final primal bound, ties within 1e-6 to neither.
        if ref is None or a == ref:
            wl = ["-", "-"]
        else:
            w = ar.count_wins(agg, [a, ref], instances, time_limit=tl)
            wl = [str(w[a]), str(w[ref])]
        print(
            f"| {a} | {pi:.4f} | {' | '.join(map(str, counts))} | {t:.1f} "
            f"| {' | '.join(wl)} | {first} | {gap:.4f} | {killed} |"
        )
    print(
        "\nPI SGM shift 0.001, time SGM shift 1 s; wins and losses: strictly better or"
        " worse final objective than the reference arm.  First SGM (shift 1 s) over"
        " the runs feasible by the limit; gap SGM (shift 0.001): the MIPFEAS primal"
        " gap at the limit.  With several seeds each instance is its harness"
        " seed-median run here; the paired comparisons use every seed."
    )
    print_late(late, ran_at, ph.MIPFEAS_LIMIT_GRACE_S)
    pairs = args.pairs or [p for p in COMPARISONS if p[0] in arms and p[1] in arms]
    manifest = read_manifest(output) or {}
    # What each arm ran, from the manifest of a tree `run` made.
    records = manifest.get("arms", {})
    busy = {a: declared_busy(records, a) for a in arms}
    gpu = {a: declared_gpu(records, a) for a in arms}
    print_paired(
        ar,
        results,
        lambda r, i: metrics(r, z.get(i))["primal_integral"],
        pairs,
        instances,
        busy,
        gpu,
    )
    if records:
        print("\n### Binaries\n")
        print(
            "| arm | binary sha256 | built from | busy threads | GPU |\n|---|---|---|---|---|"
        )
        for a in arms:
            rec = records.get(a)
            if rec is None:
                continue
            if "mip_concurrent" in rec:
                state = rec["mip_concurrent"]
                origin = f"mip-concurrent {state['commit'][:12]}" + (
                    " (dirty)" if state["dirty"] else ""
                )
            elif "mip_heuristics" in rec:
                origin = f"mip-heuristics {rec['mip_heuristics'][:12]}"
            else:
                origin = rec["binary"]
            # `?` where the record cannot tell (a CUDA build's `all` from
            # before #145).
            device = rec.get("gpu") or (
                "?" if gpu[a] is None and rec.get("cuda") else "-"
            )
            print(f"| {a} | {rec['sha256'][:12]} | {origin} | {busy[a]} | {device} |")
    if manifest:
        print_hardware(manifest)
    print_busy(output, arms, instances, busy, bool(manifest))
    print_overhead(output, arms, instances)
    print_bounds(output, arms, instances)
    print_root_lp(output, arms, instances, tl)
    print_lns(output, arms, instances)
    print_scip(output, arms, instances, results, tl)
    print_per_instance(output, arms, instances, per_arm, results)

    # The machine-readable per-run table lands in the tree only when the tree
    # is one `run` made; any other tree (e.g. mip-heuristics' own) needs --csv.
    csv_path = args.csv
    if csv_path is None and read_manifest(output) is not None:
        csv_path = os.path.join(output, "runs.csv")
    if csv_path is None:
        print("per-run table: not written (not a tree `run` made; pass --csv PATH)")
        return
    with open(csv_path, "w", newline="") as f:
        w = None
        for a in arms:
            for seed, runs in sorted(results.get(a, {}).items()):
                for i in instances:
                    if i not in runs:
                        continue
                    row = {"config": a, "seed": seed, "instance": i}
                    row |= metrics(runs[i], z.get(i))
                    # CPU seconds over wall seconds, empty where unmeasured.
                    m = measure_busy(output, a, f"seed{seed}", i)
                    row["busy_threads"] = "" if m is None else f"{m[0]:.3f}"
                    if w is None:
                        w = csv.DictWriter(f, fieldnames=list(row))
                        w.writeheader()
                    w.writerow(row)
    print(f"per-run table: {csv_path}")
    traces_path = args.traces or os.path.join(os.path.dirname(csv_path), "traces.csv")
    with open(traces_path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=TRACE_FIELDS)
        w.writeheader()
        w.writerows(traces)
    print(f"traces: {traces_path}")
    if aligned_traces:
        stem, ext = os.path.splitext(traces_path)
        with open(f"{stem}-aligned{ext}", "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=TRACE_FIELDS)
            w.writeheader()
            w.writerows(aligned_traces)
        print(f"traces, {CUOPT_ARM} on the common clock: {stem}-aligned{ext}")


# The per-run traces' columns: `event` is `incumbent` for each new solution and
# `end` for the run's return; `dual` is empty where the log gives none.
TRACE_FIELDS = ["config", "seed", "instance", "event", "time", "primal", "dual"]


def trace_rows(results, instances: list[str]) -> list[dict[str, object]]:
    """Every run's trace as its log recorded it, for analysis beyond the
    report's (other limits, primal curves, the P-D integral): its incumbents,
    each with the dual bound the log printed beside it, then its return, with
    its solve time and final bounds.  Nothing is cut at the limit, and a
    `scip` run is as its driver recorded it, every solver's new best, not as
    SCIP returned it.  A killed run without a report has no `end` row."""

    def bound(v: float) -> str:
        return repr(v) if math.isfinite(v) else ""

    rows: list[dict[str, object]] = []
    for arm, seeds in results.items():
        for seed, runs in sorted(seeds.items()):
            for i in instances:
                r = runs.get(i)
                if r is None:
                    continue
                key = {"config": arm, "seed": seed, "instance": i}
                for inc in r.incumbents:
                    rows.append(
                        key
                        | {
                            "event": "incumbent",
                            "time": repr(inc.time),
                            "primal": repr(inc.objective),
                            "dual": bound(inc.dual_bound),
                        }
                    )
                # A killed run without a report: the parsers leave its time at 0.
                if not (r.killed and r.solve_time == 0):
                    rows.append(
                        key
                        | {
                            "event": "end",
                            "time": repr(r.solve_time),
                            "primal": bound(r.primal_bound),
                            "dual": bound(r.dual_bound),
                        }
                    )
    return rows


def main() -> None:
    # No bytecode, here or in the harness processes: the harness lies in the
    # staged tree or the fetched build tree, and a `__pycache__` there would
    # be a file that a resume or a report changed.
    sys.dont_write_bytecode = True
    os.environ["PYTHONDONTWRITEBYTECODE"] = "1"
    p = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    sub = p.add_subparsers(dest="cmd", required=True)
    measure = sub.add_parser(
        "measure", help="internal: the CPU-measuring wrapper round a harness process"
    )
    measure.add_argument("--cpu-file", required=True)
    measure.add_argument("--lock-fd", type=int)
    measure.add_argument("command", nargs=argparse.REMAINDER)
    import_cuopt = sub.add_parser(
        "import-cuopt",
        help="lay a cuOpt run made outside `run` (<instance>/seed<k>/{cuopt.log,"
        "time}) out as a tree's cuopt arm, for `report`",
    )
    import_cuopt.add_argument("source", help="the run's directory")
    import_cuopt.add_argument("--output", required=True, help="results tree")
    import_cuopt.add_argument(
        "--log-times",
        help="birth and last write of each cuopt.log where the run was made, for"
        " the clock offsets: find <run> -name cuopt.log -printf"
        " '%%p birth=%%B@ mtime=%%T@\\n'",
    )
    for name in ("run", "report"):
        s = sub.add_parser(name)
        s.add_argument(
            "--suite",
            choices=SUITES,
            default="smoke",
            help="smoke: bench/smoke/instances.txt at 60 s; feature: "
            "bench/feature/instances.txt at 60 s; final: the 50 instances of "
            "bench/final/instances.txt at 60 s and seeds 0-2, #81's ten arms; "
            "hard25: bench/hard25/instances.txt at 600 s, seed 0, vanilla and "
            "stage4, 14 workers (default: %(default)s)",
        )
        s.add_argument("--output", help="results tree (default: the suite's)")
        s.add_argument(
            "--time-limit",
            type=float,
            help="seconds per solve (default: the tree's, else the suite's)",
        )
        s.add_argument(
            "--build-dir",
            help=f"configured build (default: {os.path.join(REPO, 'build')}); an "
            "earlier stage's arms need theirs named",
        )
    run, report = sub.choices["run"], sub.choices["report"]
    run.add_argument("--instances", help="instance list (default: the suite's)")
    run.add_argument(
        "--arms",
        nargs="+",
        choices=RUN_ARMS,
        help=f"default: the suite's; smoke and feature {' '.join(SUITES['smoke']['arms'])}, "
        f"final {' '.join(SUITES['final']['arms'])}, "
        f"hard25 {' '.join(SUITES['hard25']['arms'])}; an earlier stage's arms only from "
        "that stage's build (--build-dir), named here",
    )
    run.add_argument(
        "--seeds",
        type=int,
        nargs="+",
        help="interleaved per instance (default: the suite's; smoke and feature "
        f"{' '.join(map(str, SUITES['smoke']['seeds']))}, "
        f"final {' '.join(map(str, SUITES['final']['seeds']))}, "
        f"hard25 {' '.join(map(str, SUITES['hard25']['seeds']))})",
    )
    run.add_argument(
        "--workers",
        type=int,
        help=f"W: a race runs its portfolio's first W + {HEURISTIC_THREADS} entries "
        f"and a HiGHS arm W + {HEURISTIC_THREADS} threads (default: the suite's; "
        f"{DEFAULT_WORKERS}, "
        f"hard25 {SUITES['hard25']['workers']})",
    )
    run.add_argument(
        "--jobs",
        type=int,
        default=DEFAULT_JOBS,
        help="solves in parallel, harness instances then races (default: %(default)s, "
        "each solve alone on the machine)",
    )
    run.add_argument(
        "--wall-time-budget",
        type=float,
        metavar="SECONDS",
        help="stop launching new runs after this",
    )
    run.add_argument(
        "--lock",
        default=os.environ.get("BENCH_LOCK", DEFAULT_LOCK),
        help="flock held for the whole run; '' for none (default: $BENCH_LOCK or %(default)s)",
    )
    run.add_argument(
        "--vanilla",
        default=os.environ.get("VANILLA_HIGHS", DEFAULT_VANILLA),
        help="unpatched HiGHS of the pinned tag (default: $VANILLA_HIGHS or %(default)s)",
    )
    run.add_argument(
        "--scip",
        default=os.environ.get("SCIP_TRACE"),
        help="the scip arm's driver, bench/scip/scip_trace.cpp built against a SCIP "
        "release with a threading library (default: $SCIP_TRACE)",
    )
    run.add_argument(
        "--data-dir",
        help="MIPLIB directory (default: the harness's search: $MIPLIB_DIR, ~/data/miplib, /tmp/miplib)",
    )
    run.add_argument(
        "--pin",
        action="store_true",
        help="pin every solve to --workers + 2 CPUs, one per physical core; a tree "
        "keeps the pinning it was started with",
    )
    run.add_argument(
        "--dry-run",
        action="store_true",
        help="check the inputs and print the commands; stage and solve nothing",
    )
    report.add_argument(
        "--instances", help="restrict the tables to this list (default: every instance)"
    )
    report.add_argument(
        "--arms", nargs="+", choices=ARMS, help="default: every arm in the tree"
    )
    report.add_argument(
        "--reference",
        choices=ARMS,
        help="the arm wins and losses count against (default: the suite's; all, "
        f"hard25 {SUITES['hard25']['reference']})",
    )
    report.add_argument(
        "--pairs",
        nargs="+",
        metavar="A/B",
        type=parse_pair,
        help="arm pairs to compare, numerator first (default: those of "
        "COMPARISONS whose arms the report has)",
    )
    report.add_argument(
        "--csv",
        help="per-run CSV (default: <output>/runs.csv for a tree `run` made)",
    )
    report.add_argument(
        "--traces",
        help="per-run traces CSV, every incumbent and the run's return, uncut "
        "(default: traces.csv beside the per-run CSV)",
    )
    args = p.parse_args()
    if args.cmd == "measure":
        args.command = args.command[args.command[:1] == ["--"] :]
        cmd_measure(args)
    if args.cmd == "import-cuopt":
        cmd_import_cuopt(args)
        return
    suite = SUITES[args.suite]
    args.output = args.output or suite["output"]
    args.build_dir_named = args.build_dir is not None
    args.build_dir = args.build_dir or os.path.join(REPO, "build")
    if args.cmd == "run":
        args.instances = args.instances or suite["instances"]
        args.seeds = list(dict.fromkeys(args.seeds or suite["seeds"]))
        args.arms_named = args.arms is not None
        args.arms = args.arms or suite["arms"]
        if args.workers is None:
            args.workers = suite.get("workers", DEFAULT_WORKERS)
        # Taken before anything is read from the tree, so a run that waited
        # sees what the previous holder finished.
        with bench_lock(None if args.dry_run else args.lock) as lock_fd:
            cmd_run(args, lock_fd)
    else:
        args.reference = args.reference or suite.get("reference", "all")
        cmd_report(args)


if __name__ == "__main__":
    main()
