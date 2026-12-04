"""The Python module's smoke, as ctest runs it (`python_smoke`).

Installs the wheel the build made into a clean venv, with pytest, the stub
generator and highspy, and runs this directory's pytest suite in it.  Standard library
only: it runs under the interpreter CMake found, which the wheel was built
for.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

# Exact, as the stub generator's output depends on its version; highspy is
# the caller's modelling layer that test_highspy.py hands to solve(), its
# numpy left to the resolver.
TEST_REQUIREMENTS = ["pytest==9.2.0", "pybind11-stubgen==3.0.0", "highspy==1.16.1"]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--uv", required=True)
    parser.add_argument("--dist", required=True, type=Path)
    parser.add_argument("--venv", required=True, type=Path)
    parser.add_argument("--executable", required=True)
    parser.add_argument("--instances", required=True)
    args = parser.parse_args()

    wheels = sorted(args.dist.glob("mip_concurrent-*.whl"))
    if len(wheels) != 1:
        print(
            f"smoke: expected one wheel in {args.dist}, found {wheels}", file=sys.stderr
        )
        return 1
    shutil.rmtree(args.venv, ignore_errors=True)
    subprocess.run(
        [args.uv, "venv", "--quiet", "--python", sys.executable, str(args.venv)],
        check=True,
    )
    python = args.venv / "bin" / "python"
    subprocess.run(
        [
            args.uv,
            "pip",
            "install",
            "--quiet",
            "--python",
            str(python),
            str(wheels[0]),
            *TEST_REQUIREMENTS,
        ],
        check=True,
    )
    env = dict(os.environ)
    env["MIP_CONCURRENT_EXECUTABLE"] = args.executable
    env["MIP_CONCURRENT_INSTANCES_DIR"] = args.instances
    here = Path(__file__).resolve().parent
    # From the venv's directory, so the package imported is the installed one.
    return subprocess.run(
        [str(python), "-m", "pytest", "-q", "-p", "no:cacheprovider", str(here)],
        env=env,
        cwd=args.venv,
        check=False,
    ).returncode


if __name__ == "__main__":
    sys.exit(main())
