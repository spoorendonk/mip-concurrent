"""Correctness tests for bench/stage0.py, run by ctest (standard library only).

No MIPLIB instance is solved here.  The dry-run and failure tests stop before
any solve; the scoring test reads a hand-made results tree; the end-to-end
test solves two of HiGHS's bundled models at a few seconds' limit and is
skipped where no unpatched HiGHS is installed.

Paths come from ctest's environment (`STAGE0_BUILD_DIR`,
`STAGE0_INSTANCES_DIR`) and default to this checkout's `build/`.
"""

from __future__ import annotations

import csv
import math
import os
import re
import shlex
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
STAGE0 = os.path.join(HERE, "stage0.py")
BUILD = os.environ.get("STAGE0_BUILD_DIR", os.path.join(os.path.dirname(HERE), "build"))
INSTANCES = os.environ.get(
    "STAGE0_INSTANCES_DIR",
    os.path.join(BUILD, "_deps", "highs-src", "check", "instances"),
)
PATCHED = os.path.join(BUILD, "bin", "highs")
MH_SRC = os.path.join(BUILD, "_deps", "mip_heuristics-src")
VANILLA = os.environ.get("VANILLA_HIGHS", "/usr/local/bin/highs")


def stage0(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, STAGE0, *args], capture_output=True, text=True, check=False
    )


def fake_highs(path: str, version: str = "1.15.1") -> str:
    """A script that prints an unpatched HiGHS banner, as the harness probes it."""
    with open(path, "w") as f:
        f.write(
            f'#!/bin/sh\necho "Running HiGHS {version} (git hash: n/a): Copyright"\nexit 1\n'
        )
    os.chmod(path, 0o755)
    return path


def flags(cmd: list[str]) -> dict[str, list[str]]:
    """`--flag v1 v2 --other` -> {"--flag": ["v1", "v2"], "--other": []}."""
    out: dict[str, list[str]] = {}
    key = None
    for tok in cmd[2:]:
        if tok.startswith("--"):
            key = tok
            out[key] = []
        else:
            out[key].append(tok)
    return out


class Stage0Case(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = self.tmp.name
        self.vanilla = fake_highs(os.path.join(self.dir, "vanilla-highs"))
        self.list = self.instance_list("flugpl", "egout")

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def instance_list(self, *names: str) -> str:
        path = os.path.join(self.dir, "instances.txt")
        with open(path, "w") as f:
            f.write("# comment\n" + "".join(n + "\n" for n in names))
        return path

    def dry_run(
        self, *extra: str, **overrides: str
    ) -> subprocess.CompletedProcess[str]:
        opts = {
            "--output": os.path.join(self.dir, "out"),
            "--instances": self.list,
            "--data-dir": INSTANCES,
            "--vanilla": self.vanilla,
            "--build-dir": BUILD,
            **{"--" + k.replace("_", "-"): v for k, v in overrides.items()},
        }
        return stage0(
            "run", "--dry-run", *(x for kv in opts.items() for x in kv), *extra
        )

    def assertFails(self, proc: subprocess.CompletedProcess[str], message: str) -> None:
        self.assertNotEqual(proc.returncode, 0, proc.stdout)
        self.assertIn(message, proc.stderr)


class DryRun(Stage0Case):
    def test_commands_carry_the_configuration(self) -> None:
        out = os.path.join(self.dir, "out")
        proc = self.dry_run("--seeds", "3", "4", "--jobs", "3", time_limit="7")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        lines = proc.stdout.splitlines()
        cmds = [shlex.split(ln[2:]) for ln in lines if ln.startswith("$ ")]
        staged = os.path.join(out, "_harness")
        self.assertIn(f"stage  {PATCHED} -> {staged}/highs", lines)
        self.assertIn("jobs   3 (one harness process per pending instance)", lines)
        self.assertIn("pending 2/2", lines)
        self.assertEqual(len(cmds), 2)
        for name, cmd in zip(("flugpl", "egout"), cmds):
            self.assertEqual(cmd[0], sys.executable)
            self.assertEqual(cmd[1], f"{staged}/mip-heuristics/bench/run_benchmark.py")
            f = flags(cmd)
            self.assertEqual(f["--binary"], [f"{staged}/highs"])
            self.assertEqual(f["--vanilla-binary"], [self.vanilla])
            self.assertEqual(f["--configs"], ["all", "vanilla"])
            self.assertEqual(f["--threads"], ["1"])
            self.assertEqual(f["--time-limit"], ["7"])
            self.assertEqual(f["--seeds"], ["3", "4"])
            self.assertEqual(f["--output"], [out])
            self.assertEqual(f["--data-dir"], [os.path.abspath(INSTANCES)])
            self.assertEqual(f["--instances"], [f"{staged}/runner/{name}.txt"])
            self.assertIn("--skip-existing", f)
            self.assertIn("--interleave", f)
        self.assertFalse(os.path.exists(out), "a dry run must not create the tree")

    def test_finished_instances_are_not_rerun(self) -> None:
        out = os.path.join(self.dir, "out")
        for arm in ("all", "vanilla"):
            os.makedirs(os.path.join(out, arm, "seed0"))
            with open(os.path.join(out, arm, "seed0", "flugpl.log"), "w") as f:
                f.write("done\n")
        proc = self.dry_run()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("pending 1/2", proc.stdout)
        self.assertNotIn("flugpl.txt", proc.stdout)
        self.assertIn("egout.txt", proc.stdout)


class Failures(Stage0Case):
    def test_missing_build(self) -> None:
        proc = self.dry_run(build_dir=os.path.join(self.dir, "nobuild"))
        self.assertFails(proc, "no configured build at")

    def test_missing_pinned_source(self) -> None:
        os.makedirs(os.path.join(self.dir, "b"))
        proc = self.dry_run(build_dir=os.path.join(self.dir, "b"))
        self.assertFails(proc, "no fetched mip-heuristics source at")

    def test_source_at_another_commit(self) -> None:
        src = os.path.join(self.dir, "b", "_deps", "mip_heuristics-src")
        os.makedirs(src)
        git = ["git", "-C", src, "-c", "user.name=t", "-c", "user.email=t@t"]
        subprocess.run([*git, "init", "-q"], check=True)
        subprocess.run([*git, "commit", "-q", "--allow-empty", "-m", "x"], check=True)
        proc = self.dry_run(build_dir=os.path.join(self.dir, "b"))
        self.assertFails(proc, "CMakeLists.txt pins")

    def test_missing_patched_binary(self) -> None:
        os.makedirs(os.path.join(self.dir, "b", "_deps"))
        os.symlink(MH_SRC, os.path.join(self.dir, "b", "_deps", "mip_heuristics-src"))
        proc = self.dry_run(build_dir=os.path.join(self.dir, "b"))
        self.assertFails(proc, "no patched binary at")

    def test_missing_vanilla_binary(self) -> None:
        proc = self.dry_run(vanilla=os.path.join(self.dir, "none"))
        self.assertFails(proc, "no vanilla binary at")

    def test_patched_binary_as_vanilla(self) -> None:
        proc = self.dry_run(vanilla=PATCHED)
        self.assertFails(proc, "is a *patched* binary")

    def test_vanilla_of_another_version(self) -> None:
        other = fake_highs(os.path.join(self.dir, "old-highs"), version="1.14.0")
        proc = self.dry_run(vanilla=other)
        self.assertFails(proc, "is HiGHS 1.14.0")

    def test_missing_miplib_dir(self) -> None:
        proc = self.dry_run(data_dir=os.path.join(self.dir, "nomiplib"))
        self.assertFails(proc, "no MIPLIB directory at")

    def test_instance_missing_from_miplib_dir(self) -> None:
        proc = self.dry_run(instances=self.instance_list("flugpl", "nosuch"))
        self.assertFails(proc, "1 of 2 instances not found")


# ── scoring ──────────────────────────────────────────────────────────────────
#
# Three MIPFEAS instances, so the harness scores them against the benchmark's
# own z*: 30n20b8 (302), mik-250-20-75-4 (-52301) and air05 (26374).  T = 100 s.
# Each timeline is (time, objective) pairs; the expected integral is worked by
# hand from P(T) = (1/T) sum p(t_i)(t_{i+1} - t_i) with p = 2 before the first
# incumbent, 1 on opposite signs, else |z - z*| / max(|z|, |z*|).  Every
# incumbent is worse than z* and every |value| > 1, so the benchmark script's
# extra `max(..., 1)` and its floor at 0 do not change these numbers.
T = 100.0
TIMELINES = {
    "vanilla": {
        # p = 2 on [0, 10), 0.5 on [10, 50), 0 after: (20 + 20) / 100.
        "30n20b8": ([(10, 604), (50, 302)], "Optimal", 50.0, 0.4),
        # Opposite signs from t = 20 to the limit: (40 + 80) / 100.
        "mik-250-20-75-4": ([(20, 100)], "Time limit reached", 100.0, 1.2),
        # No solution: 2 throughout.
        "air05": ([], "Time limit reached", 100.0, 2.0),
    },
    "all": {
        "30n20b8": ([(5, 302)], "Optimal", 5.0, 0.1),
        # p = 2 on [0, 10), 26150.5 / 52301 = 0.5 on [10, 30): (20 + 10) / 100.
        "mik-250-20-75-4": ([(10, -26150.5), (30, -52301)], "Optimal", 30.0, 0.3),
        "air05": ([], "Time limit reached", 100.0, 2.0),
    },
}


def highs_log(
    timeline: list[tuple[float, float]], status: str, solve_time: float
) -> str:
    """A HiGHS log reduced to the lines `parse_highs_log.py` reads."""
    rows = [
        "Src  Proc. InQueue |  Leaves   Expl. | BestBound  BestSol  Gap | Cuts InLp Confl. | LpIters Time"
    ]
    rows.append(
        "         0       0         0   0.00%   -inf            inf                  inf        0      0      0         0     0.0s"
    )
    for t, z in timeline:
        rows.append(
            f" H       0       0         0   0.00%   -inf            {z:<20g} inf        0      0      0         0 {t:7.1f}s"
        )
    primal = f"{timeline[-1][1]:g}" if timeline else "inf"
    rows += [
        "",
        "Solving report",
        f"  Status            {status}",
        f"  Primal bound      {primal}",
        "  Dual bound        -inf",
        "  Gap               inf",
        f"  Timing            {solve_time:.2f}",
        "  Nodes             0",
        "  LP iterations     0",
    ]
    return "\n".join(rows) + "\n"


def sgm(values: list[float], shift: float) -> float:
    return math.exp(sum(math.log(v + shift) for v in values) / len(values)) - shift


class Scoring(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.tree = self.tmp.name
        for arm, runs in TIMELINES.items():
            os.makedirs(os.path.join(self.tree, arm, "seed0"))
            for inst, (timeline, status, solve_time, _) in runs.items():
                with open(
                    os.path.join(self.tree, arm, "seed0", f"{inst}.log"), "w"
                ) as f:
                    f.write(highs_log(timeline, status, solve_time))

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_report_matches_the_hand_computed_integral(self) -> None:
        runs_csv = os.path.join(self.tree, "runs.csv")
        proc = stage0(
            "report",
            "--output",
            self.tree,
            "--time-limit",
            f"{T:g}",
            "--csv",
            runs_csv,
            "--build-dir",
            BUILD,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)

        # Per run: the machine-readable table.
        with open(runs_csv) as f:
            got = {(r["config"], r["instance"]): r for r in csv.DictReader(f)}
        for arm, runs in TIMELINES.items():
            for inst, (_, _, _, expected) in runs.items():
                self.assertAlmostEqual(
                    float(got[arm, inst]["primal_integral"]),
                    expected,
                    places=6,
                    msg=f"{arm} {inst}",
                )

        # Aggregate: the harness's own mipfeas headline block, and the Stage 0 table.
        headline = proc.stdout.split("## mipfeas Headline Metrics", 1)[1]
        for arm, runs in TIMELINES.items():
            expected = sgm([r[3] for r in runs.values()], 0.001)
            m = re.search(rf"^{arm}\s+([\d.]+)\s+(\d+)\s+3$", headline, re.MULTILINE)
            self.assertIsNotNone(m, headline)
            self.assertAlmostEqual(float(m.group(1)), expected, places=6)
            self.assertEqual(int(m.group(2)), 2)  # feasible: air05 never is

        rows = {
            m.group(1): m.group(2).split(" | ")
            for m in re.finditer(
                r"^\| (all|vanilla) \| (.*) \|$", proc.stdout, re.MULTILINE
            )
        }
        # PI SGM, feasible, opt. found, opt. proven, time SGM, wins.
        self.assertAlmostEqual(
            float(rows["all"][0]), sgm([0.1, 0.3, 2.0], 0.001), places=4
        )
        self.assertEqual(rows["all"][1:4], ["2", "2", "2"])
        self.assertEqual(rows["vanilla"][1:4], ["2", "1", "1"])
        self.assertAlmostEqual(float(rows["all"][4]), sgm([5, 30, 100], 1.0), places=1)
        self.assertAlmostEqual(
            float(rows["vanilla"][4]), sgm([50, 100, 100], 1.0), places=1
        )
        # mik-250-20-75-4 is the only instance with different final objectives.
        self.assertEqual((rows["all"][5], rows["vanilla"][5]), ("1", "0"))


# ── end to end ───────────────────────────────────────────────────────────────


def usable_vanilla() -> bool:
    if not os.access(VANILLA, os.X_OK):
        return False
    banner = subprocess.run([VANILLA], capture_output=True, text=True, check=False)
    return (
        "Running HiGHS 1.15.1" in banner.stdout and "patch active" not in banner.stdout
    )


@unittest.skipUnless(usable_vanilla(), f"no unpatched HiGHS 1.15.1 at {VANILLA}")
class EndToEnd(Stage0Case):
    def test_both_arms_on_bundled_models(self) -> None:
        out = os.path.join(self.dir, "out")
        proc = stage0(
            "run",
            "--output",
            out,
            "--instances",
            self.list,
            "--data-dir",
            INSTANCES,
            "--vanilla",
            VANILLA,
            "--build-dir",
            BUILD,
            "--time-limit",
            "5",
            "--jobs",
            "2",
            "--lock",
            "",
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("0/2 instances pending", proc.stdout)
        for arm in ("all", "vanilla"):
            with open(os.path.join(out, arm, "seed0", "flugpl.log")) as f:
                self.assertIn("Thread count 1 ", f.read())

        proc = stage0("report", "--output", out)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertRegex(proc.stdout, r"(?m)^\| all \| [\d.]+ \| 2 \|")
        self.assertRegex(proc.stdout, r"(?m)^\| vanilla \| [\d.]+ \| 2 \|")
        with open(os.path.join(out, "stage0_runs.csv")) as f:
            self.assertEqual(len(list(csv.DictReader(f))), 4)


if __name__ == "__main__":
    unittest.main()
