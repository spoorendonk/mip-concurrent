"""The README's examples run as written and print what they show (smoke.py).

The `python` block runs in a child process with its model path pointed at
HiGHS's bundled flugpl; the `console` command runs the built executable on the
bundled model it names.
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

import pytest
from common import EXECUTABLE, FLUGPL

README = Path(__file__).resolve().parents[2] / "README.md"
BUNDLED = "build/_deps/highs-src/check/instances/"


def _blocks(language: str) -> list[str]:
    return re.findall(
        rf"^```{language}\n(.*?)^```$", README.read_text(), re.MULTILINE | re.DOTALL
    )


def test_readme_has_one_example_of_each() -> None:
    # A block lost to a fence typo would otherwise drop out of the run unseen.
    assert len(_blocks("python")) == 1
    assert len(_blocks("console")) == 1


def test_readme_python_example_runs_and_prints() -> None:
    (code,) = _blocks("python")
    assert '"model.mps"' in code
    assert "time_limit=60" in code
    code = code.replace('"model.mps"', repr(str(FLUGPL))).replace(
        "time_limit=60", "time_limit=10"
    )
    run = subprocess.run(
        [sys.executable, "-c", code],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert run.returncode == 0, run.stdout + run.stderr
    assert run.stdout.split()[:1] == ["optimal"], run.stdout


def test_readme_command_prints_the_lines_shown() -> None:
    """Each output line shown, `...` aside, is a line the command prints."""
    (console,) = _blocks("console")
    command, *shown = console.splitlines()
    executable, model, *args = command.removeprefix("$ ").split()
    assert executable == "./build/mip-concurrent", command
    assert model == BUNDLED + FLUGPL.name, command
    run = subprocess.run(
        [EXECUTABLE, str(FLUGPL), *args],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert run.returncode == 0, run.stdout + run.stderr
    # Bounds print at full precision, so a value shown rounded matches within
    # a relative 1e-9 (the race's import margin); words match exactly.
    printed = {
        key.strip(): value
        for key, value in (
            line.rsplit(maxsplit=1)
            for line in run.stdout.splitlines()
            if " " in line.strip()
        )
    }
    for line in shown:
        if line == "...":
            continue
        key, value = line.rsplit(maxsplit=1)
        assert key.strip() in printed, (line, run.stdout)
        got = printed[key.strip()]
        try:
            assert float(got.rstrip("%")) == pytest.approx(
                float(value.rstrip("%")), rel=1e-9, abs=1e-9
            ), (line, got)
        except ValueError:
            assert got == value, (line, got)
