#!/usr/bin/env python3
"""Interleave builds of the exchange-pool microbenchmark and compare them.

Runs `bench/pool_bench.cpp` (target `mip_concurrent_pool_bench`), built at
two commits, for several rounds, each round running every build in each of
three settings: contended (`--publishers 4 --pullers 4`), a lone publisher
and a lone puller.  Per operation it prints each build's median over rounds
of the mean cost, and the ratio head/base with its range over the rounds,
paired by round.  The contention cost of an operation, its contended mean
less its lone mean in the same round, estimates the time it waits for the
pool lock (the pool's spin lock gives no direct count).  An estimate, not
a bound: it also holds what the threads cost each other in cache and memory
bandwidth, and in the head build a publish that evicts an entry a puller
still holds leaves its free to that puller, so the cost of a free moves
from publish to pull under contention.

    bench/pool_bench.py --base BEFORE_BINARY --head AFTER_BINARY --rounds 5

Run it under the machine lock (`xk lock -- bench/pool_bench.py ...`): the
timings are of threads racing on one pool, which any other load distorts.
"""

from __future__ import annotations

import argparse
import statistics
import subprocess

SETTINGS = ["contended", "lone"]  # "lone": a lone publisher's run and a lone puller's
CONTENDED = ["--publishers", "4", "--pullers", "4"]
LONE_PUBLISHER = ["--publishers", "1", "--pullers", "0"]
LONE_PULLER = ["--publishers", "0", "--pullers", "1"]
OPS = ["publish", "pull", "pull+read", "crossover", "crossover+read"]


def run(binary: str, args: list[str], extra: list[str]) -> dict[str, float]:
    """One run's mean cost per operation, in microseconds."""
    out = subprocess.run(
        [binary, *args, *extra], check=True, capture_output=True, text=True
    )
    means = {}
    for line in out.stdout.splitlines():
        fields = line.split()
        if fields and fields[0] in OPS:
            means[fields[0]] = float(fields[2])
    return means


def run_round(binary: str, extra: list[str]) -> dict[str, dict[str, float]]:
    lone = run(binary, LONE_PUBLISHER, extra) | run(binary, LONE_PULLER, extra)
    return {"contended": run(binary, CONTENDED, extra), "lone": lone}


def spread(values: list[float]) -> str:
    return f"{statistics.median(values):.4g} [{min(values):.4g}, {max(values):.4g}]"


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument(
        "--base", required=True, help="the benchmark built at the base commit"
    )
    parser.add_argument(
        "--head", required=True, help="the benchmark built at the head commit"
    )
    parser.add_argument("--rounds", type=int, default=5)
    parser.add_argument("--cols", type=int, default=200_000)
    args = parser.parse_args()
    extra = ["--cols", str(args.cols)]
    rounds: dict[str, list[dict[str, dict[str, float]]]] = {"base": [], "head": []}
    for r in range(args.rounds):
        # Alternate which build goes first, so neither always runs on a
        # machine the other just warmed.
        order = ["base", "head"] if r % 2 == 0 else ["head", "base"]
        for name in order:
            rounds[name].append(run_round(getattr(args, name), extra))

    def per_round(name: str, setting: str, op: str) -> list[float]:
        return [rd[setting][op] for rd in rounds[name]]

    def contention(name: str, op: str) -> list[float]:
        return [rd["contended"][op] - rd["lone"][op] for rd in rounds[name]]

    print(
        f"# {args.rounds} rounds, {args.cols} columns; mean cost per operation in us,"
    )
    print("# median over rounds [min, max]; ratio head/base paired by round")
    for setting in SETTINGS:
        print(f"\n## {setting}")
        print(f"{'op':15} {'base':>26} {'head':>26} {'head/base':>30}")
        for op in OPS:
            base, head = per_round("base", setting, op), per_round("head", setting, op)
            ratios = [h / b for b, h in zip(base, head, strict=True)]
            print(f"{op:15} {spread(base):>26} {spread(head):>26} {spread(ratios):>30}")
    print("\n## contention: contended less lone, an estimate of the lock wait")
    print(f"{'op':15} {'base':>26} {'head':>26}")
    for op in OPS:
        print(
            f"{op:15} {spread(contention('base', op)):>26} {spread(contention('head', op)):>26}"
        )


if __name__ == "__main__":
    main()
