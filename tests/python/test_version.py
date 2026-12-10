"""The module's version against the executable's (run by smoke.py)."""

from __future__ import annotations

import importlib.metadata
import re
import subprocess
import sys

import mip_concurrent
from common import EXECUTABLE


def test_version_is_the_executables() -> None:
    assert re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", mip_concurrent.__version__)
    # The wheel's metadata reads the same kVersion.
    assert importlib.metadata.version("mip-concurrent") == mip_concurrent.__version__
    cli = subprocess.run(
        [EXECUTABLE, "--version"], capture_output=True, text=True, check=True
    )
    assert cli.stdout == f"mip-concurrent {mip_concurrent.__version__}\n"


def test_python_m_prints_the_version() -> None:
    proc = subprocess.run(
        [sys.executable, "-m", "mip_concurrent", "--version"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr
    assert proc.stdout == f"mip-concurrent {mip_concurrent.__version__}\n"


def test_python_m_help_prints_the_usage() -> None:
    for flag in ("--help", "-h"):
        proc = subprocess.run(
            [sys.executable, "-m", "mip_concurrent", flag],
            capture_output=True,
            text=True,
            check=False,
        )
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.startswith("usage: python -m mip_concurrent")
        assert proc.stderr == ""


def test_python_m_without_version_is_a_usage_error() -> None:
    for args in ([], ["model.mps"], ["--version", "extra"], ["--help", "extra"]):
        proc = subprocess.run(
            [sys.executable, "-m", "mip_concurrent", *args],
            capture_output=True,
            text=True,
            check=False,
        )
        assert proc.returncode == 2
        assert proc.stdout == ""
        assert proc.stderr.startswith("usage: python -m mip_concurrent")
