"""The installed module against the executable (run by smoke.py)."""

from __future__ import annotations

import inspect
import os
import random
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path

import mip_concurrent
import pytest
from mip_concurrent import _core

INSTANCES = Path(os.environ["MIP_CONCURRENT_INSTANCES_DIR"])
EXECUTABLE = os.environ["MIP_CONCURRENT_EXECUTABLE"]
FLUGPL = INSTANCES / "flugpl.mps"


def cli_objective(*args: str) -> float:
    out = subprocess.run(
        [EXECUTABLE, *args], capture_output=True, text=True, check=True
    ).stdout
    line = next(line for line in out.splitlines() if line.startswith("objective "))
    return float(line.split()[1])


def test_solve_matches_cli() -> None:
    # At a zero relative gap both prove the optimum, so the two independent
    # races agree on the objective, not only within the default gap.
    result = mip_concurrent.solve(FLUGPL, threads=2, time_limit=10, mip_rel_gap=0)
    assert result.status == "optimal"
    assert result.objective == pytest.approx(
        cli_objective(
            str(FLUGPL), "--threads", "2", "--time-limit", "10", "--mip-rel-gap", "0"
        ),
        rel=1e-9,
    )
    assert len(result.solution) == 18  # flugpl's columns
    assert result.winner is not None
    assert result.winner_seat == result.workers[result.winner].seat
    assert [row.worker for row in result.workers] == [0, 1]
    assert all(row.status != "error" for row in result.workers)


def test_switches_become_flags(tmp_path: Path) -> None:
    result = mip_concurrent.solve(
        FLUGPL,
        threads=2,
        time_limit=10,
        no_exchange=True,
        log_dir=tmp_path,
        dfs_seats=False,
    )
    assert result.status == "optimal"
    assert sum(row.imported for row in result.workers) == 0
    assert (tmp_path / "worker_0.log").stat().st_size > 0


def test_bad_path_raises(tmp_path: Path) -> None:
    with pytest.raises(RuntimeError):
        mip_concurrent.solve(tmp_path / "missing.mps", threads=2, time_limit=5)


@pytest.mark.skipif(os.geteuid() == 0, reason="root writes a read-only directory")
def test_every_seat_failing_raises(tmp_path: Path) -> None:
    # The directory exists, so the race starts; no seat can open its log.
    logs = tmp_path / "logs"
    logs.mkdir(mode=0o500)
    with pytest.raises(RuntimeError, match="every HiGHS worker failed"):
        mip_concurrent.solve(FLUGPL, threads=2, time_limit=5, log_dir=logs)


def test_usage_error_is_value_error() -> None:
    with pytest.raises(ValueError, match="no-such-flag"):
        mip_concurrent.solve(FLUGPL, no_such_flag=True)
    with pytest.raises(ValueError):
        mip_concurrent.solve(FLUGPL, threads=2, help=True)
    # True on an option that takes a value is a missing value, wherever it is.
    with pytest.raises(ValueError, match="needs a value"):
        mip_concurrent.solve(FLUGPL, log_dir=True, no_heuristics=True)


def test_gap_defaults_are_the_executables() -> None:
    parameters = inspect.signature(mip_concurrent.solve).parameters
    assert parameters["mip_rel_gap"].default == _core.default_mip_rel_gap
    assert parameters["mip_abs_gap"].default == _core.default_mip_abs_gap


def market_split(path: Path, rows: int, cols: int) -> None:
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


def test_ctrl_c_stops_the_race(tmp_path: Path) -> None:
    model = tmp_path / "split.lp"
    market_split(model, rows=4, cols=40)
    logs = tmp_path / "logs"
    seen: list[bool] = []

    # Python running while the race does shows the GIL released; the
    # interrupt goes in once a worker has written its log, so mid-race.
    # Without a log by then, no interrupt: the race runs to its limit and
    # returns, which fails the test inside `pytest.raises`.
    def interrupt() -> None:
        log = logs / "worker_0.log"
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            if log.exists() and log.stat().st_size > 0:
                seen.append(True)
                signal.raise_signal(signal.SIGINT)
                return
            time.sleep(0.01)

    thread = threading.Thread(target=interrupt)
    thread.start()
    with pytest.raises(KeyboardInterrupt):
        mip_concurrent.solve(model, threads=2, time_limit=30, log_dir=logs)
    thread.join()
    assert seen == [True]


def test_committed_stub_is_current(tmp_path: Path) -> None:
    subprocess.run(
        [
            sys.executable,
            "-m",
            "pybind11_stubgen",
            "mip_concurrent._core",
            "-o",
            str(tmp_path),
        ],
        check=True,
        capture_output=True,
    )
    generated = (tmp_path / "mip_concurrent" / "_core.pyi").read_text()
    committed = (
        Path(__file__).resolve().parents[2] / "python" / "mip_concurrent" / "_core.pyi"
    )
    assert generated == committed.read_text(), (
        "python/mip_concurrent/_core.pyi is stale: regenerate it with pybind11-stubgen"
    )
