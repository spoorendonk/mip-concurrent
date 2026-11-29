"""What the test files share: the smoke's environment and small models."""

from __future__ import annotations

import os
import random
from pathlib import Path

INSTANCES = Path(os.environ["MIP_CONCURRENT_INSTANCES_DIR"])
EXECUTABLE = os.environ["MIP_CONCURRENT_EXECUTABLE"]
FLUGPL = INSTANCES / "flugpl.mps"


def write_infeasible(directory: Path) -> Path:
    """Two binaries that must sum to 3: presolve proves it infeasible."""
    path = directory / "infeasible.lp"
    path.write_text(
        "Minimize\n obj: x + y\nSubject To\n c: x + y >= 3\nBinary\n x y\nEnd\n"
    )
    return path


def write_market_split(path: Path, rows: int, cols: int) -> None:
    """Cornuejols and Dawande's market split: hard for branch and bound at
    any size worth writing, so the race is still running when it is stopped."""
    rng = random.Random(0)
    lines = ["Minimize", " obj: x0", "Subject To"]
    for i in range(rows):
        a = [rng.randrange(100) for _ in range(cols)]
        terms = " + ".join(f"{c} x{j}" for j, c in enumerate(a))
        lines.append(f" c{i}: {terms} = {sum(a) // 2}")
    lines += ["Binary", " " + " ".join(f"x{j}" for j in range(cols)), "End"]
    path.write_text("\n".join(lines) + "\n")
