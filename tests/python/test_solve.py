"""The installed module against the executable (run by smoke.py)."""

from __future__ import annotations

import inspect
import math
import os
import re
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path

import mip_concurrent
import pytest
from common import EXECUTABLE, FLUGPL, write_infeasible, write_market_split
from mip_concurrent import _core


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
        solution_file=tmp_path / "final.sol",
        solution_dir=tmp_path / "sols",
        dfs_seats=False,
    )
    assert result.status == "optimal"
    assert sum(row.imported for row in result.workers) == 0
    assert (tmp_path / "worker_0.log").stat().st_size > 0
    assert (tmp_path / "final.sol").read_text().splitlines()[1] == "Optimal"
    assert (tmp_path / "sols" / "sol-0001.sol").stat().st_size > 0


def test_infeasible_has_no_solution(tmp_path: Path) -> None:
    result = mip_concurrent.solve(write_infeasible(tmp_path), threads=2, time_limit=10)
    assert result.status == "infeasible"
    assert math.isinf(result.objective)
    assert result.solution == []
    assert result.winner is None
    assert result.winner_seat is None


def test_time_limit_stops_the_race(tmp_path: Path) -> None:
    # Market split is not solved in a second, at any load.
    model = tmp_path / "split.lp"
    write_market_split(model, rows=4, cols=40)
    result = mip_concurrent.solve(model, threads=2, time_limit=1)
    assert result.status == "time limit"
    assert result.run_time < 30
    # Whether or not a solution was found, a winner comes with one.
    assert (result.winner is None) == (result.solution == [])


def test_config_is_a_portfolio(tmp_path: Path) -> None:
    config = tmp_path / "one.cfg"
    config.write_text("[seat]\npresolve = off\n")
    result = mip_concurrent.solve(FLUGPL, threads=2, time_limit=10, config=config)
    assert result.status == "optimal"
    # One seat, cycled: both workers sit in it.
    assert len({row.seat for row in result.workers}) == 1
    bad = tmp_path / "bad.cfg"
    bad.write_text("[seat]\nno_such_option = 1\n")
    with pytest.raises(RuntimeError):
        mip_concurrent.solve(FLUGPL, threads=2, time_limit=5, config=bad)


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
    with pytest.raises(ValueError, match="--version is the executable's"):
        mip_concurrent.solve(FLUGPL, threads=2, version=True)
    # True on an option that takes a value is a missing value, wherever it is.
    with pytest.raises(ValueError, match="needs a value"):
        mip_concurrent.solve(FLUGPL, log_dir=True, no_heuristics=True)


def test_a_keyword_per_flag() -> None:
    usage = subprocess.run(
        [EXECUTABLE, "--help"], capture_output=True, text=True, check=True
    ).stdout
    flags = set(re.findall(r"--[a-z][a-z-]*", usage)) - {"--help", "--version"}
    assert {"--" + name.replace("_", "-") for name in _core.keywords} == flags


def test_value_of_the_wrong_kind_is_value_error() -> None:
    for keywords, message in (
        ({"threads": "2"}, "--threads must be an integer"),
        ({"threads": 0}, "--threads must be an integer"),
        ({"lns_time_limit": "3"}, "--lns-time-limit needs a number"),
        ({"no_heuristics": 1}, "--no-heuristics is a switch"),
        ({"local_mip_restart": "worst"}, "--local-mip-restart must be one of"),
        ({"seed": 2**31}, "--seed must be an integer"),
        ({"no_bound_sharing": True, "integer_bounds_only": True}, "shares bounds"),
    ):
        with pytest.raises(ValueError, match=message):
            mip_concurrent.solve(FLUGPL, **keywords)


def test_none_or_false_leaves_any_keyword_out() -> None:
    # As before: the flag is left out, so even an unknown name is no error.
    with pytest.raises(ValueError, match="--threads must be"):
        mip_concurrent.solve(FLUGPL, no_such_flag=None, help=False, threads=0)


def test_integer_like_values_are_numbers() -> None:
    class Index:  # as a numpy integer: __index__ and __float__
        def __index__(self) -> int:
            return 2

        def __float__(self) -> float:
            return 2.0

    result = mip_concurrent.solve(
        FLUGPL, threads=Index(), time_limit=Index(), seed=Index(), mip_rel_gap=0
    )
    assert len(result.workers) == 2


def test_trace_and_callback_agree() -> None:
    seen: list[mip_concurrent.Incumbent] = []
    result = mip_concurrent.solve(
        FLUGPL, threads=2, time_limit=10, mip_rel_gap=0, on_incumbent=seen.append
    )
    assert result.status == "optimal"
    assert result.trace
    assert seen == result.trace
    times = [entry.time for entry in result.trace]
    assert times == sorted(times)
    objectives = [entry.objective for entry in result.trace]
    assert objectives == sorted(objectives, reverse=True)  # flugpl minimizes
    assert objectives[-1] == pytest.approx(result.objective, rel=1e-9)
    assert all(0 <= entry.worker < len(result.workers) for entry in result.trace)
    assert all(len(entry.source) == 1 for entry in result.trace)


def test_callback_exception_is_raised() -> None:
    # Mid-race it stops the race as Ctrl-C does; flugpl may be solved before
    # the first poll, which hands the trace over after the race.
    calls: list[float] = []

    def refuse(entry: mip_concurrent.Incumbent) -> None:
        calls.append(entry.objective)
        raise LookupError(entry.objective)

    with pytest.raises(LookupError):
        mip_concurrent.solve(FLUGPL, threads=2, time_limit=10, on_incumbent=refuse)
    assert len(calls) == 1
    with pytest.raises(TypeError, match="on_incumbent"):
        mip_concurrent.solve(FLUGPL, threads=2, on_incumbent=calls)


def test_gap_defaults_are_the_executables() -> None:
    parameters = inspect.signature(mip_concurrent.solve).parameters
    assert parameters["mip_rel_gap"].default == _core.default_mip_rel_gap
    assert parameters["mip_abs_gap"].default == _core.default_mip_abs_gap


def test_ctrl_c_stops_the_race(tmp_path: Path) -> None:
    model = tmp_path / "split.lp"
    write_market_split(model, rows=4, cols=40)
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
