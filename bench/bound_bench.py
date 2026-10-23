#!/usr/bin/env python3
"""Interleave builds of the bound-pool microbenchmark and compare them.

Runs `bench/bound_bench.cpp` (target `mip_concurrent_bound_bench`), built at
two commits, for several rounds, the two builds alternating which goes
first.  Per operation it prints each build's median over rounds of the mean
cost, and the ratio head/base with its range over the rounds, paired by
round.

    bench/bound_bench.py --base BEFORE_BINARY --head AFTER_BINARY --rounds 5

Run it under the machine lock (`xk lock -- bench/bound_bench.py ...`): the
contended timings are of threads racing on one pool, which any other load
distorts.
"""

from __future__ import annotations

import argparse
import statistics
import subprocess

OPS = ["seq_publish", "seq_pull", "publish", "pull", "check", "board"]


def run(binary: str, extra: list[str]) -> dict[str, float]:
    """One run's mean cost per operation, in microseconds."""
    out = subprocess.run([binary, *extra], check=True, capture_output=True, text=True)
    means = {}
    for line in out.stdout.splitlines():
        fields = line.split()
        if fields and fields[0] in OPS:
            means[fields[0]] = float(fields[2])
    return means


def spread(values: list[float]) -> str:
    return f"{statistics.median(values):.4g} [{min(values):.4g}, {max(values):.4g}]"


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--base", required=True, help="the benchmark built at the base")
    parser.add_argument("--head", required=True, help="the benchmark built at the head")
    parser.add_argument("--rounds", type=int, default=5)
    parser.add_argument("--cols", type=int, default=200_000)
    args = parser.parse_args()
    extra = ["--cols", str(args.cols)]
    rounds: dict[str, list[dict[str, float]]] = {"base": [], "head": []}
    for r in range(args.rounds):
        order = ["base", "head"] if r % 2 == 0 else ["head", "base"]
        for name in order:
            rounds[name].append(run(getattr(args, name), extra))

    print(
        f"# {args.rounds} rounds, {args.cols} columns; mean cost per operation in us,"
    )
    print("# median over rounds [min, max]; ratio head/base paired by round")
    print(f"{'op':12} {'base':>28} {'head':>28} {'head/base':>28}")
    for op in OPS:
        base = [rd[op] for rd in rounds["base"]]
        head = [rd[op] for rd in rounds["head"]]
        ratios = [h / b for b, h in zip(base, head, strict=True)]
        print(f"{op:12} {spread(base):>28} {spread(head):>28} {spread(ratios):>28}")


if __name__ == "__main__":
    main()
