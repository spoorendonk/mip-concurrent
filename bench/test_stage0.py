"""Correctness tests for bench/stage0.py, run by ctest (standard library only).

No MIPLIB instance is solved here.  The dry-run and failure tests stop before
any solve; the resume, budget, failure and lock tests run the real harness
with a fake vanilla binary (a shell script) and at most the patched binary on
a bundled model; the scoring test reads a hand-made results tree; the
end-to-end test solves two of HiGHS's bundled models at a few seconds' limit
and is skipped where no unpatched HiGHS is installed.

Paths come from ctest's environment (`STAGE0_BUILD_DIR`,
`STAGE0_INSTANCES_DIR`) and default to this checkout's `build/`.
"""

from __future__ import annotations

import contextlib
import csv
import fcntl
import json
import math
import os
import re
import shlex
import signal
import subprocess
import sys
import tempfile
import time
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


def fake_highs(path: str, version: str = "1.15.1", on_solve: str = ":") -> str:
    """A script that prints an unpatched HiGHS banner, as the harness probes it.

    Given a model it runs `on_solve` and then exits 1, HiGHS's "warning" status,
    which the harness records as a completed run holding just the banner.
    """
    with open(path, "w") as f:
        f.write(
            "#!/bin/sh\n"
            f'echo "Running HiGHS {version} (git hash: n/a): Copyright"\n'
            f'case "$1" in *.mps*) {on_solve} ;; esac\n'
            "exit 1\n"
        )
    os.chmod(path, 0o755)
    return path


def wait_for(predicate, timeout: float = 60.0) -> bool:
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if predicate():
            return True
        time.sleep(0.05)
    return False


def kill_strays(marker: str) -> None:
    """SIGKILL every process whose command line names `marker`, our tmp dir.

    Everything a test starts (driver, harness, HiGHS, fake binaries) carries a
    path inside the test's tmp dir, and nothing else does; an orphan the test
    lost track of is found that way rather than by its lost parent.
    """
    for pid in filter(str.isdigit, os.listdir("/proc")):
        if int(pid) == os.getpid():
            continue
        try:
            with open(f"/proc/{pid}/cmdline", "rb") as f:
                cmdline = f.read().decode(errors="replace")
        except OSError:
            continue
        if marker in cmdline:
            with contextlib.suppress(ProcessLookupError):
                os.kill(int(pid), signal.SIGKILL)


def lock_is_free(path: str) -> bool:
    with open(path, "a") as f:
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            return False
        fcntl.flock(f, fcntl.LOCK_UN)
        return True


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
        # Cleanups rather than tearDown, so a test's own cleanups run first
        # (they are LIFO), then stray processes die, then the dir goes.
        self.addCleanup(self.tmp.cleanup)
        self.dir = self.tmp.name
        self.addCleanup(kill_strays, self.dir)
        self.vanilla = fake_highs(os.path.join(self.dir, "vanilla-highs"))
        self.list = self.instance_list("flugpl", "egout")

    def instance_list(self, *names: str) -> str:
        path = os.path.join(self.dir, "instances.txt")
        with open(path, "w") as f:
            f.write("# comment\n" + "".join(n + "\n" for n in names))
        return path

    def run_args(self, *extra: str, **overrides: str) -> list[str]:
        opts = {
            "--output": os.path.join(self.dir, "out"),
            "--instances": self.list,
            "--data-dir": INSTANCES,
            "--vanilla": self.vanilla,
            "--build-dir": BUILD,
            "--lock": "",
            **{"--" + k.replace("_", "-"): v for k, v in overrides.items()},
        }
        return ["run", *(x for kv in opts.items() for x in kv), *extra]

    def stage0_run(
        self, *extra: str, **overrides: str
    ) -> subprocess.CompletedProcess[str]:
        return stage0(*self.run_args(*extra, **overrides))

    def dry_run(
        self, *extra: str, **overrides: str
    ) -> subprocess.CompletedProcess[str]:
        return self.stage0_run("--dry-run", *extra, **overrides)

    def popen(self, log: str, *extra: str, **overrides: str) -> subprocess.Popen:
        with open(log, "w") as out:
            return subprocess.Popen(
                [sys.executable, STAGE0, *self.run_args(*extra, **overrides)],
                stdout=out,
                stderr=subprocess.STDOUT,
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


class Resume(Stage0Case):
    """A zero budget stages the tree and launches nothing, which is what these need."""

    def setUp(self) -> None:
        super().setUp()
        self.out = os.path.join(self.dir, "out")
        first = self.stage0_run("--wall-time-budget", "0", time_limit="5")
        self.assertEqual(first.returncode, 0, first.stderr)

    def test_budget_stops_launching(self) -> None:
        self.assertFalse(os.path.exists(os.path.join(self.out, "all")))
        self.assertFalse(os.path.exists(os.path.join(self.out, "vanilla")))
        proc = self.stage0_run("--wall-time-budget", "0")
        self.assertIn("2/2 instances pending; rerun", proc.stdout)

    def test_refuses_another_time_limit(self) -> None:
        proc = self.stage0_run("--wall-time-budget", "0", time_limit="9")
        self.assertFails(proc, "time_limit: tree has 5.0, this run has 9.0")

    def test_refuses_another_vanilla_binary(self) -> None:
        other = fake_highs(os.path.join(self.dir, "other-highs"), on_solve="true")
        proc = self.stage0_run("--wall-time-budget", "0", vanilla=other)
        self.assertFails(proc, "vanilla_sha256: tree has")

    def test_refuses_a_modified_staged_binary(self) -> None:
        with open(os.path.join(self.out, "_harness", "highs"), "ab") as f:
            f.write(b"\0")
        proc = self.stage0_run("--wall-time-budget", "0")
        self.assertFails(proc, "patched_sha256: tree has")

    def test_manifest_records_every_invocation(self) -> None:
        proc = self.stage0_run(
            "--wall-time-budget", "0", "--jobs", "3", "--seeds", "0", "1"
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        with open(os.path.join(self.out, "_harness", "manifest.json")) as f:
            manifest = json.load(f)
        self.assertEqual(manifest["time_limit"], 5.0)
        self.assertEqual(len(manifest["invocations"]), 2)
        last = manifest["invocations"][-1]
        self.assertEqual((last["jobs"], last["seeds"]), (3, [0, 1]))
        self.assertEqual(last["instances"]["path"], self.list)
        self.assertEqual(len(last["instances"]["sha256"]), 64)
        self.assertEqual(last["data_dir"], os.path.abspath(INSTANCES))
        self.assertIn(last["mip_concurrent"]["dirty"], (True, False))


class RunFailure(Stage0Case):
    def test_a_run_that_left_no_log_fails(self) -> None:
        # The harness exits 0 even when every solve failed; only the logs tell.
        broken = fake_highs(os.path.join(self.dir, "broken-highs"), on_solve="exit 255")
        proc = self.stage0_run(
            vanilla=broken, time_limit="5", instances=self.instance_list("flugpl")
        )
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        self.assertIn("flugpl: FAILED", proc.stdout)
        err = os.path.join(self.dir, "out", "vanilla", "seed0", "flugpl.log.err")
        self.assertTrue(os.path.exists(err))


class Lock(Stage0Case):
    def setUp(self) -> None:
        super().setUp()
        self.lock = os.path.join(self.dir, "bench.lock")

    def waiting(self, log: str) -> bool:
        """Whether a run has printed that it is blocked on the lock."""
        return wait_for(lambda: "waiting for" in open(log).read(), timeout=30)

    def test_waits_while_another_run_holds_the_lock(self) -> None:
        log = os.path.join(self.dir, "run.out")
        with open(self.lock, "a") as held:
            fcntl.flock(held, fcntl.LOCK_EX)
            proc = self.popen(log, "--wall-time-budget", "0", lock=self.lock)
            self.assertTrue(self.waiting(log), "the run did not wait for the lock")
            self.assertIsNone(proc.poll(), "the run went ahead under a held lock")
        self.assertEqual(proc.wait(timeout=60), 0)

    def test_killed_driver_leaves_the_lock_with_its_harness(self) -> None:
        # The vanilla solve blocks until the test releases it, so the harness
        # is mid-instance when the driver is killed.  Its orphan must keep the
        # lock, and a rerun must wait for it rather than start the same
        # instance a second time.  No step depends on how long anything takes.
        release = os.path.join(self.dir, "release")

        def release_orphan() -> None:
            # On a failure past the kill, let the orphan finish while its dir
            # still exists; kill_strays then catches anything left.
            open(release, "w").close()
            wait_for(lambda: lock_is_free(self.lock), timeout=30)

        self.addCleanup(release_orphan)
        blocked = fake_highs(
            os.path.join(self.dir, "blocked-highs"),
            on_solve=f"while [ ! -e {release} ]; do sleep 0.05; done",
        )
        args = {
            "vanilla": blocked,
            "lock": self.lock,
            "instances": self.instance_list("flugpl"),
        }
        patched_log = os.path.join(self.dir, "out", "all", "seed0", "flugpl.log")
        driver = self.popen(os.path.join(self.dir, "1.out"), time_limit="5", **args)
        self.assertTrue(wait_for(lambda: os.path.exists(patched_log)))
        driver.send_signal(signal.SIGKILL)
        driver.wait()
        self.assertFalse(lock_is_free(self.lock), "SIGKILL freed the lock")

        rerun_log = os.path.join(self.dir, "2.out")
        rerun = self.popen(rerun_log, **args)
        self.assertTrue(
            self.waiting(rerun_log), "the rerun did not wait for the orphan"
        )
        self.assertIsNone(rerun.poll())
        open(release, "w").close()
        self.assertEqual(rerun.wait(timeout=60), 0)
        with open(rerun_log) as f:
            self.assertIn("0/1 instances pending", f.read())  # the orphan finished it
        self.assertTrue(lock_is_free(self.lock))


# ── scoring ──────────────────────────────────────────────────────────────────
#
# A hand-made results tree at T = 100 s.  Instances named after MIPFEAS ones
# are scored against the benchmark's own z*; the two `late-*` ones have none.
# Every expected value is worked by hand from the benchmark script's formula,
# which is what the harness implements and what the published numbers use:
#
#   p = 2 before the first incumbent, 1 on opposite signs, else
#       max(0, round((z - z*) / max(|z|, |z*|, 1), 6))   (minimisation)
#   P = (1/T) * sum p(t_i) (t_{i+1} - t_i)
#
# Three of the SHARED rows (mad, cbs-cta, s100) separate it from the paper's
# |z - z*| / max(|z|, |z*|), 0 when both are below 1e-6: each scores
# differently there (in brackets).  ns1116954 exercises the script's rounding
# and agrees with the paper, whose own near-zero rule also gives 0.
KILLED = "killed"
TRUNCATED = "truncated"  # neither a Solving report nor the runner's kill marker
TLR = "Time limit reached"
T = 100.0
Z_STAR = {
    "30n20b8": 302,
    "mik-250-20-75-4": -52301,
    "air05": 26374,
    "neos-911970": 54.76,
    "mad": 0.0268,
    "cbs-cta": 0,
    "ns1116954": 0,
    "s100": -0.1697235270583,
    "p200x1188c": 15078,
}
SHARED = {
    # |z| and |z*| below 1: the script divides by 1.   0.5  [0.949]
    "mad": ([(0, 0.5268)], TLR, 100),
    # z* = 0: the script divides by 1.                  0.3  [1]
    "cbs-cta": ([(0, 0.3)], TLR, 100),
    # z* = 0, near-zero incumbent: rounds to 0.         0    [0, both < 1e-6]
    "ns1116954": ([(0, 4e-7)], "Optimal", 1),
    # Better than z*: floored at 0.                     0    [0.151]
    "s100": ([(0, -0.2)], "Optimal", 1),
    # Proved optimal only after T, as when a 600 s tree is scored at 100 s:
    # not proven by the limit, and its time counts at the limit.
    "p200x1188c": ([(10, 15078)], "Optimal", 150),
    # Feasible within the 1 s grace past T, not after it; neither counts in P.
    "late-a": ([(100.5, 7)], TLR, 101),
    "late-b": ([(101.5, 7)], TLR, 250),
    # Stopped by the limit but reporting a shade under it: counts at T.
    "tlr-early": ([], TLR, 99.99),
    # A log cut off with no report and no kill marker: no status, counts at T.
    "no-report": ([], TRUNCATED, None),
}
# (timeline, status or KILLED, solve time)
RUNS = {
    "vanilla": {
        # 2 on [0, 10), 0.5 on [10, 50), 0 after: (20 + 20) / 100.
        "30n20b8": ([(10, 604), (50, 302)], "Optimal", 50),
        # Opposite signs from 20 s to the limit: (40 + 80) / 100.
        "mik-250-20-75-4": ([(20, 100)], TLR, 100),
        "air05": ([], TLR, 100),
        # Killed: no Solving report, so no solve time; 0.5 from 40 s: (80 + 30) / 100.
        "neos-911970": ([(40, 109.52)], KILLED, None),
        **SHARED,
    },
    "all": {
        "30n20b8": ([(5, 302)], "Optimal", 5),
        # 2 on [0, 10), 26150.5 / 52301 = 0.5 on [10, 30): (20 + 10) / 100.
        "mik-250-20-75-4": ([(10, -26150.5), (30, -52301)], "Optimal", 30),
        "air05": ([], TLR, 100),
        "neos-911970": ([(40, 54.76)], "Optimal", 60),
        **SHARED,
    },
}
# (primal integral, feasible, opt. found, opt. proven, scored time)
EXPECTED_SHARED = {
    "mad": (0.5, True, False, False, 100),
    "cbs-cta": (0.3, True, False, False, 100),
    "ns1116954": (0.0, True, True, True, 1),
    "s100": (0.0, True, True, True, 1),
    "p200x1188c": (0.2, True, True, False, 100),
    "late-a": (2.0, True, False, False, 100),
    "late-b": (2.0, False, False, False, 100),
    "tlr-early": (2.0, False, False, False, 100),
    "no-report": (2.0, False, False, False, 100),
}
EXPECTED = {
    "vanilla": {
        "30n20b8": (0.4, True, True, True, 50),
        "mik-250-20-75-4": (1.2, True, False, False, 100),
        "air05": (2.0, False, False, False, 100),
        "neos-911970": (1.1, True, False, False, 100),
        **EXPECTED_SHARED,
    },
    "all": {
        "30n20b8": (0.1, True, True, True, 5),
        "mik-250-20-75-4": (0.3, True, True, True, 30),
        "air05": (2.0, False, False, False, 100),
        "neos-911970": (0.8, True, True, True, 60),
        **EXPECTED_SHARED,
    },
}


def highs_log(timeline: list[tuple[float, float]], status: str, solve_time) -> str:
    """A HiGHS log reduced to the lines `parse_highs_log.py` reads."""
    rows = [
        "Src  Proc. InQueue |  Leaves   Expl. | BestBound  BestSol  Gap | Cuts InLp Confl. | LpIters Time",
        "         0       0         0   0.00%   -inf            inf                  inf        0      0      0         0     0.0s",
    ]
    for t, z in timeline:
        rows.append(
            f" H       0       0         0   0.00%   -inf            {z:<20g} inf        0      0      0         0 {t:7.1f}s"
        )
    if status == KILLED:
        rows += ["", "--- runner ---", "TIMEOUT: process killed after 270.0s"]
    if status in (KILLED, TRUNCATED):
        return "\n".join(rows) + "\n"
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
        for arm, runs in RUNS.items():
            os.makedirs(os.path.join(self.tree, arm, "seed0"))
            for inst, run in runs.items():
                with open(
                    os.path.join(self.tree, arm, "seed0", f"{inst}.log"), "w"
                ) as f:
                    f.write(highs_log(*run))

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_reference_objectives_are_the_benchmarks(self) -> None:
        # Guards the fixture: the hand computations above assume these z*.
        path = os.path.join(MH_SRC, "bench", "mipfeas_optimal_objective.csv")
        with open(path, newline="") as f:
            rows = {r[0]: r[10] for r in csv.reader(f)}
        for inst, z in Z_STAR.items():
            self.assertAlmostEqual(float(rows[inst]), z, places=12, msg=inst)
        self.assertNotIn("late-a", rows)

    def test_report_matches_the_hand_computed_scores(self) -> None:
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
        self.assertEqual(len(got), sum(map(len, EXPECTED.values())))
        for arm, runs in EXPECTED.items():
            for inst, (pi, feasible, found, proven, t) in runs.items():
                row = got[arm, inst]
                msg = f"{arm} {inst}"
                self.assertAlmostEqual(float(row["primal_integral"]), pi, 6, msg)
                self.assertEqual(row["feasible"], str(feasible), msg)
                self.assertEqual(row["opt_found"], str(found), msg)
                self.assertEqual(row["opt_proven"], str(proven), msg)
                self.assertEqual(float(row["solve_time"]), t, msg)

        # Aggregate: the harness's own mipfeas headline block.  Its #Feasible
        # counts any incumbent, late-b's too.
        headline = proc.stdout.split("## mipfeas Headline Metrics", 1)[1]
        for arm, runs in EXPECTED.items():
            m = re.search(
                rf"^{arm}\s+([\d.]+)\s+(\d+)\s+(\d+)$", headline, re.MULTILINE
            )
            self.assertIsNotNone(m, headline)
            self.assertAlmostEqual(
                float(m.group(1)), sgm([r[0] for r in runs.values()], 0.001), 6
            )
            self.assertEqual(int(m.group(2)), sum(bool(RUNS[arm][i][0]) for i in runs))
            self.assertEqual(int(m.group(3)), len(runs))

        # The Stage 0 table: PI SGM, feasible, opt. found, opt. proven, time SGM, wins.
        rows = {
            m.group(1): m.group(2).split(" | ")
            for m in re.finditer(
                r"^\| (all|vanilla) \| (.*) \|$", proc.stdout, re.MULTILINE
            )
        }
        for arm, runs in EXPECTED.items():
            cols = list(zip(*runs.values()))
            self.assertAlmostEqual(float(rows[arm][0]), sgm(cols[0], 0.001), 4)
            self.assertEqual(rows[arm][1:4], [str(sum(c)) for c in cols[1:4]])
            self.assertAlmostEqual(float(rows[arm][4]), sgm(cols[4], 1.0), 1)
        # all wins mik-250-20-75-4 outright and neos-911970, where vanilla was
        # killed (a killed run has no primal bound; see bench/stage0/README.md).
        self.assertEqual((rows["all"][5], rows["vanilla"][5]), ("2", "0"))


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
