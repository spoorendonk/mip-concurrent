"""The executable's exit statuses and result block (run by smoke.py)."""

from __future__ import annotations

import os
import re
import subprocess
from pathlib import Path

import pytest
from common import EXECUTABLE, FLUGPL, write_infeasible


def run(*args: str | Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [EXECUTABLE, *map(str, args)], capture_output=True, text=True, check=False
    )


def fields(stdout: str, key: str) -> list[list[str]]:
    """The lines of the result block that start with `key`, split after it."""
    return [
        line[len(key) :].split()
        for line in stdout.splitlines()
        if line.startswith(key + " ")
    ]


# An incumbent's row: its source's letter, or `*`, then its time.
ROW = re.compile(r"[A-Za-z*] +\d+\.\d{3} ")


def incumbent_rows(stdout: str) -> list[list[str]]:
    """The live table's rows that open with a source's letter, split after it."""
    return [line.split()[1:] for line in stdout.splitlines() if ROW.match(line)]


def test_solved_race_exits_0_with_its_result_block() -> None:
    proc = run(FLUGPL, "--threads", "2", "--time-limit", "10", "--mip-rel-gap", "0")
    assert proc.returncode == 0, proc.stderr
    assert fields(proc.stdout, "status")[0][0] == "optimal"
    objective = float(fields(proc.stdout, "objective")[0][0])
    winner = fields(proc.stdout, "winner")[0]
    assert winner[0] == "worker" and winner[1] in ("0", "1")
    # The header comes first, then the table's rows, then the result.
    assert proc.stdout.startswith("mip-concurrent ")
    assert "\nmodel    flugpl: 18 rows, 18 columns (11 integer), " in proc.stdout
    # The rows improve in order and end at the objective reported.
    rows = incumbent_rows(proc.stdout)
    assert rows
    times = [float(row[0]) for row in rows]
    assert times == sorted(times)
    objectives = [float(row[1]) for row in rows]
    assert objectives == sorted(objectives, reverse=True)  # flugpl minimizes
    # Within the import margin: a winner's own arithmetic may differ by an ulp.
    assert objectives[-1] == pytest.approx(objective, rel=1e-9)


def test_infeasible_race_exits_0_without_a_winner(tmp_path: Path) -> None:
    model = write_infeasible(tmp_path)
    proc = run(model, "--threads", "2", "--time-limit", "10")
    assert proc.returncode == 0, proc.stderr
    assert fields(proc.stdout, "status")[0][0] == "infeasible"
    assert fields(proc.stdout, "winner") == [["none"]]
    assert incumbent_rows(proc.stdout) == []


def test_usage_error_exits_2_with_the_usage() -> None:
    proc = run(FLUGPL, "--no-such-flag")
    assert proc.returncode == 2
    assert proc.stderr.startswith("mip-concurrent: ")
    assert "usage: mip-concurrent <model>" in proc.stderr
    assert proc.stdout == ""


def test_missing_model_exits_1(tmp_path: Path) -> None:
    proc = run(tmp_path / "missing.mps", "--threads", "2")
    assert proc.returncode == 1
    assert proc.stderr.startswith("mip-concurrent: ")
    assert proc.stdout == ""


def test_bad_config_exits_1(tmp_path: Path) -> None:
    config = tmp_path / "bad.cfg"
    config.write_text("[seat]\nno_such_option = 1\n")
    proc = run(FLUGPL, "--threads", "2", "--config", config)
    assert proc.returncode == 1
    assert proc.stderr.startswith("mip-concurrent: ")


@pytest.mark.skipif(os.geteuid() == 0, reason="root writes a read-only directory")
def test_every_seat_failing_exits_1_with_the_table(tmp_path: Path) -> None:
    logs = tmp_path / "logs"
    logs.mkdir(mode=0o500)
    proc = run(FLUGPL, "--threads", "2", "--time-limit", "5", "--log-dir", logs)
    assert proc.returncode == 1
    # The race ran: its table and result block are printed, every seat in error.
    assert fields(proc.stdout, "winner") == [["none"]]
    assert "error" in proc.stdout
