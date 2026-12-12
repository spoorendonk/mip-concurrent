"""Correctness tests for bench/stages.py, run by ctest (standard library only).

No MIPLIB instance is solved here.  The dry-run and failure tests stop before
any solve; the resume, budget, failure and lock tests run the real harness
with a fake vanilla binary (a shell script) and at most the patched binary on
a bundled model; the scoring tests read hand-made results trees; the
end-to-end tests solve two of HiGHS's bundled models at a few seconds' limit,
the harness's arms only where an unpatched HiGHS is installed.

Paths come from ctest's environment (`STAGES_BUILD_DIR`,
`STAGES_INSTANCES_DIR`) and default to this checkout's `build/`.
"""

from __future__ import annotations

import contextlib
import csv
import fcntl
import gzip
import io
import json
import math
import os
import re
import shlex
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time
import unittest
import unittest.mock
import warnings

HERE = os.path.dirname(os.path.abspath(__file__))
STAGES = os.path.join(HERE, "stages.py")
# The driver's own functions, for the hardware probes on a fake sysfs; no
# `__pycache__` beside it.
sys.dont_write_bytecode = True
sys.path.insert(0, HERE)
import stages as stages_py  # noqa: E402

BUILD = os.environ.get("STAGES_BUILD_DIR", os.path.join(os.path.dirname(HERE), "build"))
INSTANCES = os.environ.get(
    "STAGES_INSTANCES_DIR",
    os.path.join(BUILD, "_deps", "highs-src", "check", "instances"),
)
PATCHED = os.path.join(BUILD, "bin", "highs")
RACE = os.path.join(BUILD, "mip-concurrent")
SPLIT7 = os.path.join(HERE, "configs", "split7.txt")
MH_SRC = os.path.join(BUILD, "_deps", "mip_heuristics-src")
VANILLA = os.environ.get("VANILLA_HIGHS", "/usr/local/bin/highs")
# The HiGHS version the pinned harness accepts for a vanilla binary.
HIGHS_VERSION = stages_py.import_harness(
    os.path.join(MH_SRC, "bench"), "run_benchmark"
).expected_highs_version()
HARNESS_ARMS = ("all", "vanilla")
RACE_ARMS = (
    "stage1",
    "stage1-noexchange",
    "stage1-noheur",
    "stage2",
    "stage3",
    "stage4",
    "stage4-aa",
    "stage4-nobounds",
    "stage4-alldual",
    "stage4-lnsold",
    "stage4-lnslive",
    "stage4-import3",
    "stage4-noperm",
    "stage4-dualimport",
    "stage4-intbounds",
    "stage4-importany",
    "stage4-nosolx",
    "stage4-noexchange",
    "stage4-noseatls",
    "stage4-nohpresolve",
    "stage4-xrestart",
    "stage4-lnswait",
    "stage4-split7",
    "stage4-repair",
    "stage4-lnsext",
    "stage4-dfs",
    "stage4-lmbest",
    "stage4-earlyfj",
    "stage4-rootlp",
    "stage4-seat2",
    "stage4-seat4",
)


def stages(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, STAGES, *args], capture_output=True, text=True, check=False
    )


def fake_highs(path: str, version: str = HIGHS_VERSION, on_solve: str = ":") -> str:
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
    for pid, cmdline in command_lines():
        if pid != os.getpid() and marker in cmdline:
            with contextlib.suppress(ProcessLookupError):
                os.kill(pid, signal.SIGKILL)


def command_lines() -> list[tuple[int, str]]:
    """(pid, command line) of every process: from /proc, else `ps` (macOS)."""
    if not os.path.isdir("/proc"):
        out = subprocess.run(
            ["ps", "-axww", "-o", "pid=,command="],
            capture_output=True,
            text=True,
            check=False,
        ).stdout
        return [
            (int(pid), cmdline)
            for pid, _, cmdline in (
                ln.strip().partition(" ") for ln in out.splitlines()
            )
            if pid.isdigit()
        ]
    found = []
    for pid in filter(str.isdigit, os.listdir("/proc")):
        try:
            with open(f"/proc/{pid}/cmdline", "rb") as f:
                found.append((int(pid), f.read().decode(errors="replace")))
        except OSError:
            continue
    return found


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


class StagesCase(unittest.TestCase):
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

    # Stage 0's arms unless a test names others.
    arms = HARNESS_ARMS

    def run_args(self, *extra: str, **overrides: str) -> list[str]:
        opts = {
            "--output": os.path.join(self.dir, "out"),
            "--instances": self.list,
            "--data-dir": INSTANCES,
            "--vanilla": self.vanilla,
            "--build-dir": BUILD,
            "--lock": "",
            # One seed unless a test names others (a later --seeds wins).
            "--seeds": "0",
            **{"--" + k.replace("_", "-"): v for k, v in overrides.items()},
        }
        flat = (x for kv in opts.items() for x in kv)
        return ["run", *flat, "--arms", *self.arms, *extra]

    def stages_run(
        self, *extra: str, **overrides: str
    ) -> subprocess.CompletedProcess[str]:
        return stages(*self.run_args(*extra, **overrides))

    def dry_run(
        self, *extra: str, **overrides: str
    ) -> subprocess.CompletedProcess[str]:
        return self.stages_run("--dry-run", *extra, **overrides)

    def popen(self, log: str, *extra: str, **overrides: str) -> subprocess.Popen:
        with open(log, "w") as out:
            return subprocess.Popen(
                [sys.executable, STAGES, *self.run_args(*extra, **overrides)],
                stdout=out,
                stderr=subprocess.STDOUT,
            )

    def fake_build(self, race: bool = False) -> str:
        """A build with the pinned source and the patched binary; with `race`,
        also a race binary that works but differs from the real build's."""
        build = os.path.join(self.dir, "b")
        os.makedirs(os.path.join(build, "_deps"))
        os.makedirs(os.path.join(build, "bin"))
        os.symlink(MH_SRC, os.path.join(build, "_deps", "mip_heuristics-src"))
        os.symlink(PATCHED, os.path.join(build, "bin", "highs"))
        with open(os.path.join(build, "CMakeCache.txt"), "w") as f:
            f.write(f"CMAKE_HOME_DIRECTORY:INTERNAL={os.path.dirname(HERE)}\n")
        if race:
            other = os.path.join(build, "mip-concurrent")
            shutil.copy2(RACE, other)
            with open(other, "ab") as f:
                f.write(b"\0")
        return build

    def assertFails(self, proc: subprocess.CompletedProcess[str], message: str) -> None:
        self.assertNotEqual(proc.returncode, 0, proc.stdout)
        self.assertIn(message, proc.stderr)


class DryRun(StagesCase):
    def test_commands_carry_the_configuration(self) -> None:
        out = os.path.join(self.dir, "out")
        proc = self.dry_run("--seeds", "3", "4", "--jobs", "3", time_limit="7")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        lines = proc.stdout.splitlines()
        cmds = [shlex.split(ln[2:]) for ln in lines if ln.startswith("$ ")]
        staged = os.path.join(out, "_harness")
        self.assertIn(f"stage  {PATCHED} -> {staged}/highs (all)", lines)
        self.assertIn(
            "jobs   3 (one harness process per pending HiGHS arm, "
            "one race per pending race arm)",
            lines,
        )
        self.assertIn("seeds  3 4 (interleaved per instance)", lines)
        self.assertIn("pending 2/2", lines)
        # A harness process per HiGHS arm, in the harness's order.
        runs = [
            (n, s, a)
            for n in ("flugpl", "egout")
            for s in ("3", "4")
            for a in ("all", "vanilla")
        ]
        self.assertEqual(len(cmds), len(runs))
        for (name, seed, arm), cmd in zip(runs, cmds):
            self.assertEqual(cmd[0], sys.executable)
            self.assertEqual(cmd[1], f"{staged}/mip-heuristics/bench/run_benchmark.py")
            f = flags(cmd)
            self.assertEqual(f["--binary"], [f"{staged}/highs"])
            self.assertEqual(f["--vanilla-binary"], [self.vanilla])
            self.assertEqual(f["--configs"], [arm])
            self.assertEqual(f["--threads"], ["10"])  # the default race: 8 seats + 2
            self.assertEqual(f["--time-limit"], ["7"])
            self.assertEqual(f["--seeds"], [seed])
            self.assertEqual(f["--output"], [out])
            self.assertEqual(f["--data-dir"], [os.path.abspath(INSTANCES)])
            self.assertEqual(
                f["--instances"], [f"{staged}/runner/{name}.seed{seed}.{arm}.txt"]
            )
            self.assertIn("--skip-existing", f)
            self.assertIn("--interleave", f)
        self.assertFalse(os.path.exists(out), "a dry run must not create the tree")

    def test_pinning(self) -> None:
        proc = self.dry_run()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("pin    none", proc.stdout.splitlines())
        if not stages_py.cpu_topology():
            self.skipTest("no CPU topology in sysfs")
        # --workers 2: four CPUs, one per physical core of this machine.
        cpus = stages_py.pin_cpus(stages_py.cpu_topology(), stages_py.allowed_cpus(), 4)
        if cpus is None:
            self.skipTest("fewer than 4 physical cores")
        proc = self.dry_run("--pin", "--workers", "2")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn(f"pin    cpus {','.join(map(str, cpus))}", proc.stdout)
        cores = {stages_py.cpu_topology()[c] for c in cpus}
        self.assertEqual(len(cores), 4)

    def test_pinning_runs_one_solve_at_a_time(self) -> None:
        # Concurrent solves would all share the pinned CPUs.
        proc = self.dry_run("--pin", "--jobs", "2")
        self.assertFails(proc, "--pin runs one solve at a time")

    def test_pinning_needs_a_core_per_thread(self) -> None:
        if sys.platform == "darwin":
            self.skipTest("no CPU topology on macOS: --pin refuses before counting")
        proc = self.dry_run("--pin", "--workers", "4000")
        self.assertFails(proc, "--pin needs 4002 physical cores (--workers 4000 + 2)")

    def test_default_arms_are_stage0_and_the_newest_stage(self) -> None:
        # An earlier stage's arms run only when named: today's build is the
        # newest stage, and must not be recorded under an older one's label.
        args = self.run_args("--dry-run")
        proc = stages(*args[: args.index("--arms")], "--dry-run")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn(
            "arms   vanilla all stage4 stage4-aa stage4-nobounds stage4-alldual stage4-lnsold stage4-lnslive"
            " stage4-import3 stage4-noperm stage4-dualimport stage4-intbounds"
            " stage4-importany stage4-nosolx stage4-noexchange"
            " stage4-noseatls stage4-nohpresolve stage4-xrestart stage4-lnswait"
            " stage4-split7 stage4-repair stage4-lnsext stage4-dfs stage4-lmbest"
            " stage4-earlyfj stage4-rootlp stage4-seat2 stage4-seat4",
            proc.stdout.splitlines(),
        )

    def test_race_commands_carry_the_configuration(self) -> None:
        out = os.path.join(self.dir, "out")
        self.arms = RACE_ARMS
        proc = self.dry_run("--seeds", "3", "--workers", "5", time_limit="7")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        lines = proc.stdout.splitlines()
        # One copy of the race binary, named by its hash, for every race arm.
        staged = [ln for ln in lines if ln.startswith(f"stage  {RACE} -> ")]
        self.assertEqual(len(staged), 1, lines)
        self.assertTrue(staged[0].endswith(f" ({' '.join(RACE_ARMS)})"))
        binary = staged[0].split(" -> ")[1].split(" ")[0]
        self.assertRegex(binary, rf"^{out}/_harness/mip-concurrent-[0-9a-f]{{12}}$")
        self.assertIn("races  5 workers", lines)
        # One solve at a time by default.
        self.assertTrue(any(ln.startswith("jobs   1 (") for ln in lines), lines)
        cmds = [shlex.split(ln[2:]) for ln in lines if ln.startswith("$ ")]
        # At seed 3 the arms' order is rotated by 3 places (seed mod arms);
        # the A/A twin runs at seed 3 + 1000.
        expected = [
            (name, seed, arm_flags)
            for name in ("flugpl", "egout")
            for seed, arm_flags in (
                ("3", []),  # stage2
                ("3", []),  # stage3
                ("3", []),  # stage4
                ("1003", []),  # stage4-aa
                ("3", ["--no-bound-sharing"]),
                ("3", ["--confine-dual-reductions"]),
                ("3", ["--lns-min-improve", "0", "--no-lns-pool-bounds"]),
                ("3", ["--lns-live-cutoff"]),
                ("3", ["--import-tries", "3"]),
                ("3", ["--no-permute-rows"]),
                ("3", ["--dual-worker-import-only"]),
                ("3", ["--integer-bounds-only"]),
                ("3", ["--bound-import-any"]),
                ("3", ["--no-solution-exchange"]),
                ("3", ["--no-exchange"]),
                ("3", ["--no-seat-local-search"]),
                ("3", ["--no-heuristic-presolve"]),
                ("3", ["--crossover-restarts"]),
                ("3", ["--no-lns-least-violated-start"]),
                ("3", ["--config", SPLIT7]),
                ("3", ["--repair-imports"]),
                ("3", ["--lns-extended-operators"]),
                ("3", ["--dfs-seats"]),
                ("3", ["--no-local-mip-violation-patience"]),
                ("3", ["--early-fj"]),
                ("3", ["--root-lp-race", "on"]),
                ("3", ["--seat-threads", "2"]),
                ("3", ["--seat-threads", "4"]),
                ("3", []),  # stage1
                ("3", ["--no-exchange", "--no-heuristics"]),
                ("3", ["--no-heuristics"]),
            )
        ]
        self.assertEqual(len(cmds), len(expected))
        for cmd, (name, seed, extra) in zip(cmds, expected):
            model = os.path.join(os.path.abspath(INSTANCES), f"{name}.mps")
            self.assertEqual(
                cmd,
                [
                    binary,
                    model,
                    "--time-limit",
                    "7",
                    # This build takes the portfolio's first 5 + 2 entries,
                    # or 5 without heuristics.
                    "--threads",
                    "5" if "--no-heuristics" in extra else "7",
                    "--seed",
                    seed,
                    *extra,
                ],
            )
        self.assertFalse(os.path.exists(out), "a dry run must not create the tree")

    def test_runs_interleave_per_instance_and_seed(self) -> None:
        # Per instance, per seed, every arm in turn: each HiGHS arm's harness
        # process, then each race arm, so drift falls on every arm alike;
        # the race arms' order rotates with the seed.  A run already in the
        # tree is skipped without changing the order.
        out = os.path.join(self.dir, "out")
        done = os.path.join(out, "stage4-nobounds", "seed1")
        os.makedirs(done)
        with open(os.path.join(done, "flugpl.log"), "w") as f:
            f.write("done\n")
        self.arms = ("all", "vanilla", "stage4", "stage4-nobounds")
        proc = self.dry_run("--seeds", "0", "1")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        order = []
        for ln in proc.stdout.splitlines():
            if not ln.startswith("$ "):
                continue
            cmd = shlex.split(ln[2:])
            if cmd[0] == sys.executable:
                f = flags(cmd)
                name = os.path.basename(f["--instances"][0]).split(".")[0]
                order.append((name, f["--seeds"][0], f["--configs"][0]))
            else:
                model = os.path.basename(cmd[1]).split(".")[0]
                arm = "stage4-nobounds" if "--no-bound-sharing" in cmd else "stage4"
                order.append((model, cmd[cmd.index("--seed") + 1], arm))
        self.assertEqual(
            order,
            [
                ("flugpl", "0", "all"),
                ("flugpl", "0", "vanilla"),
                ("flugpl", "0", "stage4"),
                ("flugpl", "0", "stage4-nobounds"),
                ("flugpl", "1", "all"),
                ("flugpl", "1", "vanilla"),
                ("flugpl", "1", "stage4"),  # stage4-nobounds seed 1 is done
                ("egout", "0", "all"),
                ("egout", "0", "vanilla"),
                ("egout", "0", "stage4"),
                ("egout", "0", "stage4-nobounds"),
                ("egout", "1", "all"),
                ("egout", "1", "vanilla"),
                ("egout", "1", "stage4-nobounds"),
                ("egout", "1", "stage4"),
            ],
        )

    def test_final_suite_runs_every_stage(self) -> None:
        self.assertEqual(
            stages_py.SUITES["final"]["arms"],
            [
                "vanilla",
                "all",
                "stage1",
                "stage1-noexchange",
                "stage1-noheur",
                "stage2",
                "stage3",
                "stage4",
                "stage4-aa",
                "stage4-nobounds",
            ],
        )
        self.assertEqual(stages_py.SUITES["final"]["seeds"], [0, 1, 2])
        # Unnamed, the earlier stages' arms would be staged from today's
        # build: refused before anything is staged, with the command that
        # stages the first of them from its own build.  A dry run, which
        # stages nothing, warns and prints every run.
        args = self.run_args()
        args = [*args[: args.index("--arms")], "--suite", "final"]
        proc = stages(*args, "--wall-time-budget", "0")
        self.assertFails(proc, "then stage each earlier stage from its own build")
        self.assertIn(
            "--arms stage1 stage1-noexchange stage1-noheur --build-dir <stage1 build>",
            proc.stderr,
        )
        self.assertFalse(os.path.exists(os.path.join(self.dir, "out")))
        proc = stages(*args, "--dry-run")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("then stage each earlier stage from its own build", proc.stderr)
        self.assertIn(
            "arms   " + " ".join(stages_py.SUITES["final"]["arms"]), proc.stdout
        )
        self.assertEqual(proc.stdout.count("$ "), 2 * 10)  # at run_args' one seed

    def test_unnamed_stages_skip_what_the_tree_has(self) -> None:
        # Named, or a twin of an arm in the tree, or the newest stage's: no refusal.
        check = stages_py.check_unnamed_stages
        check(["stage1", "stage2"], {}, True, False)
        check(["vanilla", "all", "stage4", "stage4-aa"], {}, False, False)
        check(["stage1-aa"], {"stage1-aa": {}}, False, False)
        with self.assertRaises(SystemExit) as e:
            check(["stage4", "stage3"], {}, False, False)
        self.assertIn("--arms stage3 --build-dir <stage3 build>", str(e.exception))

    def test_smoke_suite_runs_five_seeds(self) -> None:
        args = self.run_args("--dry-run")
        i = args.index("--seeds")
        proc = stages(*args[:i], *args[i + 2 :])
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("seeds  0 1 2 3 4 (interleaved per instance)", proc.stdout)
        self.assertEqual(proc.stdout.count("$ "), 2 * 5 * 2)

    def test_feature_suite_runs_its_own_list(self) -> None:
        # Its list, not the smoke list, whose MIPLIB instances the bundled
        # models' directory lacks; the check stops before anything is written.
        args = self.run_args("--dry-run", "--suite", "feature")
        for opt in ("--instances", "--seeds", "--output"):
            i = args.index(opt)
            del args[i : i + 2]
        proc = stages(*args)
        self.assertFails(proc, "10 of 10 instances not found")
        self.assertIn("csched007", proc.stderr)

    def test_hard25_suite_runs_at_sixteen_threads(self) -> None:
        # The suite's arms, seed, limit and workers, unless named: the race
        # and the HiGHS arm at 16 threads, 600 s.
        args = self.run_args("--dry-run", "--suite", "hard25")
        i = args.index("--seeds")
        del args[i : i + 2]
        i = args.index("--arms")
        del args[i : i + 1 + len(self.arms)]
        proc = stages(*args)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("arms   vanilla stage4", proc.stdout)
        self.assertIn("races  14 workers", proc.stdout)
        self.assertIn("--threads 16 --seed 0", proc.stdout)  # the race
        self.assertIn("--threads 16 --skip-existing", proc.stdout)  # HiGHS
        # Without `all`, the harness still needs a --binary that exists.
        self.assertIn("run_benchmark.py --binary ", proc.stdout)
        self.assertIn("--time-limit 600 ", proc.stdout)
        self.assertEqual(proc.stdout.count("$ "), 2 * 2)
        proc = stages(*args, "--workers", "2")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("races  2 workers", proc.stdout)

    def test_lists_are_held_apart(self) -> None:
        # MIPFEAS instances (each has the benchmark's reference objective):
        # the feature list's ten on no other list, the tuning list's eleven
        # on neither the smoke nor the feature list, the final list's fifty
        # both lists and thirty more, none of them the tuning list's.
        def names(path: str) -> list[str]:
            with open(path) as f:
                return [
                    ln.split()[0] for ln in f if ln.strip() and not ln.startswith("#")
                ]

        feature = names(os.path.join(HERE, "feature", "instances.txt"))
        tuning = names(os.path.join(HERE, "tuning", "instances.txt"))
        smoke = names(os.path.join(HERE, "smoke", "instances.txt"))
        mipfeas = names(os.path.join(MH_SRC, "bench", "instances_mipfeas.txt"))
        self.assertEqual(len(set(feature)), len(feature))
        self.assertEqual(len(feature), 10)
        self.assertEqual(len(set(tuning)), len(tuning))
        self.assertEqual(len(tuning), 11)
        self.assertFalse(set(feature) & set(smoke))
        self.assertFalse(set(tuning) & (set(smoke) | set(feature)))
        self.assertLessEqual(set(feature) | set(tuning), set(mipfeas))
        final = names(os.path.join(HERE, "final", "instances.txt"))
        self.assertEqual(len(set(final)), len(final))
        self.assertEqual(len(final), 50)
        self.assertLessEqual(set(smoke) | set(feature), set(final))
        self.assertFalse(set(final) & set(tuning))
        self.assertLessEqual(set(final), set(mipfeas))
        # The hard list is drawn from all of MIPFEAS, whatever list holds it.
        hard25 = names(os.path.join(HERE, "hard25", "instances.txt"))
        self.assertEqual(len(set(hard25)), len(hard25))
        self.assertEqual(len(hard25), 25)
        self.assertLessEqual(set(hard25), set(mipfeas))

    def test_finished_instances_are_not_rerun(self) -> None:
        out = os.path.join(self.dir, "out")
        for arm in ("all", "vanilla"):
            os.makedirs(os.path.join(out, arm, "seed0"))
            with open(os.path.join(out, arm, "seed0", "flugpl.log"), "w") as f:
                f.write("done\n")
        # egout has only its vanilla run: just the `all` run is pending.
        os.makedirs(os.path.join(out, "vanilla", "seed0"), exist_ok=True)
        with open(os.path.join(out, "vanilla", "seed0", "egout.log"), "w") as f:
            f.write("done\n")
        proc = self.dry_run()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("pending 1/2", proc.stdout)
        self.assertNotIn("flugpl.seed0", proc.stdout)
        self.assertIn("egout.seed0.all.txt", proc.stdout)
        self.assertNotIn("egout.seed0.vanilla.txt", proc.stdout)


class Failures(StagesCase):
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

    def test_missing_race_binary(self) -> None:
        self.arms = ("stage1",)
        proc = self.dry_run(build_dir=self.fake_build())
        self.assertFails(proc, "no race binary at")

    def test_race_binary_without_a_trace(self) -> None:
        # A mip-concurrent from before the incumbent trace prints no
        # `incumbent` in its usage, and its runs could not be scored.
        build = self.fake_build()
        old = os.path.join(build, "mip-concurrent")
        with open(old, "w") as f:
            f.write('#!/bin/sh\necho "usage: mip-concurrent <model>"\n')
        os.chmod(old, 0o755)
        self.arms = ("stage1",)
        proc = self.dry_run(build_dir=build)
        self.assertFails(proc, "prints its incumbent trace")

    def test_tree_of_the_old_driver(self) -> None:
        harness = os.path.join(self.dir, "out", "_harness")
        os.makedirs(harness)
        with open(os.path.join(harness, "manifest.json"), "w") as f:
            json.dump({"time_limit": 5.0, "patched_sha256": "x"}, f)
        proc = self.dry_run()
        self.assertFails(proc, "was written by bench/stage0.py")


class Resume(StagesCase):
    """A zero budget stages the tree and launches nothing, which is what these need."""

    def setUp(self) -> None:
        super().setUp()
        self.out = os.path.join(self.dir, "out")
        first = self.stages_run("--wall-time-budget", "0", time_limit="5")
        self.assertEqual(first.returncode, 0, first.stderr)

    def test_budget_stops_launching(self) -> None:
        self.assertFalse(os.path.exists(os.path.join(self.out, "all")))
        self.assertFalse(os.path.exists(os.path.join(self.out, "vanilla")))
        proc = self.stages_run("--wall-time-budget", "0")
        self.assertIn("2/2 instances pending; rerun", proc.stdout)

    def test_refuses_another_time_limit(self) -> None:
        proc = self.stages_run("--wall-time-budget", "0", time_limit="9")
        self.assertFails(proc, "time_limit: tree has 5.0, this run has 9.0")

    def test_missing_vanilla_binary_on_resume(self) -> None:
        proc = self.stages_run(
            "--wall-time-budget", "0", vanilla=os.path.join(self.dir, "none")
        )
        self.assertFails(proc, "no vanilla binary at")
        self.assertNotIn("Traceback", proc.stderr)

    def test_refuses_another_vanilla_binary(self) -> None:
        other = fake_highs(os.path.join(self.dir, "other-highs"), on_solve="true")
        proc = self.stages_run("--wall-time-budget", "0", vanilla=other)
        self.assertFails(proc, "vanilla sha256: tree has")

    def test_refuses_a_modified_staged_binary(self) -> None:
        with open(os.path.join(self.out, "_harness", "highs"), "ab") as f:
            f.write(b"\0")
        proc = self.stages_run("--wall-time-budget", "0")
        self.assertFails(proc, "all sha256: tree has")

    def manifest(self) -> dict:
        with open(os.path.join(self.out, "_harness", "manifest.json")) as f:
            return json.load(f)

    def test_a_stage_adds_its_arms_to_the_tree(self) -> None:
        # How the smoke tree grows: a later stage's race arms join the tree
        # Stage 0's arms are in, staged from the build of the day.
        self.arms = RACE_ARMS
        proc = self.stages_run("--wall-time-budget", "0")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        arms = self.manifest()["arms"]
        self.assertEqual(set(arms), {*HARNESS_ARMS, *RACE_ARMS})
        for arm, threads in zip(
            RACE_ARMS,
            (
                10,
                8,
                8,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
                10,
            ),
            strict=True,
        ):
            record = arms[arm]
            self.assertEqual(record["workers"], 8)
            self.assertEqual(record["threads"], threads)
            # Every race thread is busy: the ablations without the
            # heuristic workers keep two fewer.
            self.assertEqual(record["busy_threads"], threads)
            # The side root LP race's two threads, beside them at the root.
            self.assertEqual(
                record["root_lp_threads"], 2 if arm == "stage4-rootlp" else 0
            )
            self.assertTrue(os.path.exists(record["binary"]))
            self.assertEqual(record["sha256"], arms["stage1"]["sha256"])
        self.assertEqual(
            arms["stage1-noexchange"]["args"], ["--no-exchange", "--no-heuristics"]
        )
        self.assertEqual(arms["all"]["threads"], 10)  # the default race: 8 seats + 2
        # A HiGHS arm searches the tree on all its threads (HiGHS's
        # defaults, #116); `all`'s heuristics share them, but for a CUDA
        # build's two long-lived ones where it sees a device (#145).
        self.assertEqual(arms["all"]["busy_threads"], 12 if arms["all"]["gpu"] else 10)
        self.assertEqual(arms["vanilla"]["busy_threads"], 10)
        self.assertEqual(arms["all"]["heuristic_threads"], 0)
        self.assertEqual(arms["vanilla"]["heuristic_threads"], 0)

    def test_refuses_a_race_arm_at_another_worker_count(self) -> None:
        self.arms = ("stage1",)
        proc = self.stages_run("--wall-time-budget", "0")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        proc = self.stages_run("--wall-time-budget", "0", "--workers", "4")
        self.assertFails(proc, "stage1 workers: tree has 8, this run has 4")

    def test_refuses_a_highs_arm_at_another_thread_count(self) -> None:
        # The HiGHS arms ran at the default race's 10 threads; a race at
        # another --workers would be compared with them at unequal threads.
        self.arms = ("stage1",)
        proc = self.stages_run("--wall-time-budget", "0", "--workers", "3")
        self.assertFails(proc, "all threads: tree has 10, this run has 5")

    def test_cuda_all_counts_its_long_lived_threads(self) -> None:
        # A CUDA build's `all` on a host that sees a device runs mip-
        # heuristics' GPU defaults, two long-lived CPU threads beside its 10
        # (#145): declared 12, the device recorded, and a resume that sees
        # none refused.  Without a device it is the CPU build's 10.
        build = self.fake_build()
        with open(os.path.join(build, "CMakeCache.txt"), "a") as f:
            f.write("MIP_CONCURRENT_CUDA_BUILD:INTERNAL=ON\n")
        bin_dir = os.path.join(self.dir, "fakebin")
        os.makedirs(bin_dir)
        smi = os.path.join(bin_dir, "nvidia-smi")
        with open(smi, "w") as f:
            f.write("#!/bin/sh\necho '0, RTX 3060'\n")
        os.chmod(smi, 0o755)
        env = {k: v for k, v in os.environ.items() if k != "CUDA_VISIBLE_DEVICES"}
        env["PATH"] = bin_dir + os.pathsep + env["PATH"]
        out = os.path.join(self.dir, "cuda")
        with unittest.mock.patch.dict(os.environ, env, clear=True):
            proc = self.stages_run(
                "--wall-time-budget", "0", build_dir=build, output=out
            )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        with open(os.path.join(out, "_harness", "manifest.json")) as f:
            arms = json.load(f)["arms"]
        self.assertEqual(arms["all"]["threads"], 10)
        self.assertEqual(arms["all"]["busy_threads"], 12)
        self.assertEqual((arms["all"]["cuda"], arms["all"]["gpu"]), (True, "RTX 3060"))
        self.assertEqual(arms["vanilla"]["busy_threads"], 10)
        self.assertEqual(stages_py.declared_busy(arms, "all"), "12")
        self.assertEqual(stages_py.declared_gpu(arms, "all"), "GPU")
        with unittest.mock.patch.dict(os.environ, {"CUDA_VISIBLE_DEVICES": ""}):
            proc = self.stages_run(
                "--wall-time-budget", "0", build_dir=build, output=out
            )
            self.assertFails(proc, "all gpu: tree has 'RTX 3060', this run has None")
            hidden = os.path.join(self.dir, "hidden")
            proc = self.stages_run(
                "--wall-time-budget", "0", build_dir=build, output=hidden
            )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        with open(os.path.join(hidden, "_harness", "manifest.json")) as f:
            record = json.load(f)["arms"]["all"]
        self.assertEqual((record["busy_threads"], record["gpu"]), (10, None))

    def test_refuses_a_modified_staged_race_binary(self) -> None:
        self.arms = ("stage1",)
        proc = self.stages_run("--wall-time-budget", "0")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        with open(self.manifest()["arms"]["stage1"]["binary"], "ab") as f:
            f.write(b"\0")
        proc = self.stages_run("--wall-time-budget", "0")
        self.assertFails(proc, "stage1 sha256: tree has")

    def test_refuses_a_stage_arm_from_another_build(self) -> None:
        # stage1's ablations are compared with stage1: all from one build.
        self.arms = ("stage1",)
        proc = self.stages_run("--wall-time-budget", "0")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.arms = ("stage1-noheur",)
        proc = self.stages_run(
            "--wall-time-budget", "0", build_dir=self.fake_build(race=True)
        )
        self.assertFails(proc, "a stage's arms share one binary")
        self.assertIn("new --output", proc.stderr)

    def test_stages_an_earlier_stage_from_its_own_build(self) -> None:
        # An earlier stage's build fetched its own mip-heuristics: its race
        # arm joins the tree with that commit and its own checkout recorded,
        # while a new tree or `all` from that build stays held to the pin.
        old = os.path.join(self.dir, "old")
        os.makedirs(old)
        for cmd in (
            ["init", "-q"],
            [
                "-c",
                "user.name=t",
                "-c",
                "user.email=t",
                "commit",
                "-q",
                "--allow-empty",
                "-m",
                "x",
            ],
        ):
            subprocess.run(["git", "-C", old, *cmd], check=True)
        head = stages_py.git("-C", old, "rev-parse", "HEAD")
        build = os.path.join(self.dir, "b")
        os.makedirs(os.path.join(build, "_deps"))
        os.symlink(old, os.path.join(build, "_deps", "mip_heuristics-src"))
        shutil.copy2(RACE, os.path.join(build, "mip-concurrent"))
        with open(os.path.join(build, "CMakeCache.txt"), "w") as f:
            f.write(f"CMAKE_HOME_DIRECTORY:INTERNAL={old}\n")
        self.arms = ("stage1",)
        proc = self.stages_run("--wall-time-budget", "0", build_dir=build)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        record = self.manifest()["arms"]["stage1"]
        self.assertEqual(record["mip_heuristics"], head)
        self.assertEqual(record["mip_concurrent"], {"commit": head, "dirty": False})
        proc = self.dry_run(build_dir=build, output=os.path.join(self.dir, "new"))
        self.assertFails(proc, "stage1: start the tree from today's build first")
        # The newest stage is today's build: held to the pin.
        self.arms = ("stage4",)
        proc = self.dry_run(build_dir=build)
        self.assertFails(proc, f"is at {head}, CMakeLists.txt pins")
        # An earlier stage needs its build named.
        self.arms = ("stage2",)
        args = self.run_args("--wall-time-budget", "0")
        i = args.index("--build-dir")
        proc = stages(*args[:i], *args[i + 2 :])
        self.assertFails(proc, "stage2: name the stage's own build with --build-dir")

    def test_aa_twin_runs_its_arms_staged_binary(self) -> None:
        # The A/A control joins a tree its arm is in without a build: it runs
        # that arm's staged binary, so the two are one binary by construction.
        self.arms = ("stage4",)
        proc = self.stages_run("--wall-time-budget", "0")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.arms = ("stage4-aa",)
        nobuild = os.path.join(self.dir, "nobuild")
        staged = self.manifest()["arms"]["stage4"]["binary"]
        proc = self.dry_run(build_dir=nobuild)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn(f"twin   stage4-aa runs stage4's {staged}", proc.stdout)
        self.assertNotIn("stage  ", proc.stdout)
        # Held to its arm's record before it has one of its own.
        proc = self.dry_run("--workers", "4", build_dir=nobuild)
        self.assertFails(proc, "stage4-aa workers: tree has 8, this run has 4")
        proc = self.stages_run("--wall-time-budget", "0", build_dir=nobuild)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        arms = self.manifest()["arms"]
        self.assertEqual(arms["stage4"]["seed_offset"], 0)
        self.assertEqual(arms["stage4-aa"], arms["stage4"] | {"seed_offset": 1000})

        # A tree whose twin ran at another seed offset is refused.
        manifest = self.manifest()
        manifest["arms"]["stage4-aa"]["seed_offset"] = 7
        with open(os.path.join(self.out, "_harness", "manifest.json"), "w") as f:
            json.dump(manifest, f)
        proc = self.dry_run(build_dir=nobuild)
        self.assertFails(proc, "stage4-aa seed_offset: tree has 7, this run has 1000")

    def test_manifest_records_the_hardware(self) -> None:
        # The measuring wrapper's staged copy, beside the harness.
        staged = os.path.join(self.out, "_harness", "stages.py")
        with open(staged, "rb") as a, open(STAGES, "rb") as b:
            self.assertEqual(a.read(), b.read())
        manifest = self.manifest()
        self.assertIsNone(manifest["pinning"])
        topology = stages_py.cpu_topology()
        self.assertEqual(
            manifest["machine"]["physical_cores"], len(set(topology.values())) or None
        )
        smt = manifest["machine"]["threads_per_core"]
        self.assertTrue(smt is None or all(n >= 1 for n in smt), smt)
        frequency = manifest["invocations"][-1]["frequency"]
        self.assertEqual(
            set(frequency),
            {"driver", "governor", "energy_performance_preference", "max_khz", "turbo"},
        )
        self.assertIn(frequency["turbo"], (True, False, None))

    def test_warns_of_more_threads_than_cores(self) -> None:
        # `all`'s heuristics run on its 10 threads: the warning counts them.
        # The cores this process may use, as the warning counts them.
        cores = stages_py.allowed_cores(
            stages_py.cpu_topology(), stages_py.allowed_cpus()
        )
        if not 0 < cores < 10:
            self.skipTest("10 or more usable physical cores, or no topology")
        proc = self.stages_run("--wall-time-budget", "0")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        # 12 for a CUDA build's `all` that sees a device (#145).
        busy = self.manifest()["arms"]["all"]["busy_threads"]
        self.assertIn(f"{busy} busy threads on {cores} physical cores", proc.stderr)

    def test_refuses_another_pinning(self) -> None:
        manifest = self.manifest()
        manifest["pinning"] = [0]
        with open(os.path.join(self.out, "_harness", "manifest.json"), "w") as f:
            json.dump(manifest, f)
        proc = self.dry_run()
        self.assertFails(proc, "pinning: tree has [0], this run has None")

    def test_manifest_records_every_invocation(self) -> None:
        proc = self.stages_run(
            "--wall-time-budget", "0", "--jobs", "3", "--seeds", "0", "1"
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        with open(os.path.join(self.out, "_harness", "manifest.json")) as f:
            manifest = json.load(f)
        self.assertEqual(manifest["time_limit"], 5.0)
        self.assertEqual(len(manifest["invocations"]), 2)
        last = manifest["invocations"][-1]
        self.assertEqual((last["jobs"], last["seeds"]), (3, [0, 1]))
        self.assertEqual(last["arms"], list(HARNESS_ARMS))
        self.assertEqual(last["instances"]["path"], self.list)
        self.assertEqual(len(last["instances"]["sha256"]), 64)
        self.assertEqual(last["data_dir"], os.path.abspath(INSTANCES))
        self.assertIn(last["mip_concurrent"]["dirty"], (True, False))


class RunFailure(StagesCase):
    def test_a_run_that_left_no_log_fails(self) -> None:
        # The harness exits 0 even when every solve failed; only the logs tell.
        broken = fake_highs(os.path.join(self.dir, "broken-highs"), on_solve="exit 255")
        proc = self.stages_run(
            vanilla=broken, time_limit="5", instances=self.instance_list("flugpl")
        )
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        self.assertIn("flugpl vanilla seed0: FAILED", proc.stdout)
        err = os.path.join(self.dir, "out", "vanilla", "seed0", "flugpl.log.err")
        self.assertTrue(os.path.exists(err))


SCIP_VERSION = "SCIP version 10.1.0 [precision: 8 byte] [mode: optimized]"


def fake_scip(
    path: str, tpi: str = "tinycthread 1.2", objective: str = "1201500"
) -> str:
    """A script answering as bench/scip/scip_trace.cpp does: `--version`, and
    a solve that prints its arguments and the race's result lines."""
    with open(path, "w") as f:
        f.write(
            "#!/bin/sh\n"
            'if [ "$1" = --version ]; then\n'
            f'  echo "{SCIP_VERSION}"; echo "tpi {tpi}"; exit 0\n'
            "fi\n"
            'echo "args $*"\n'
            "printf 'status      optimal\\n'\n"
            f"printf 'objective   {objective}\\n'\n"
            "printf 'time        0.500\\n'\n"
            f"printf 'incumbent   0.250 {objective} 3\\n'\n"
            "printf 'presolve    0.100\\ntrace check ok\\n'\n"
        )
    os.chmod(path, 0o755)
    return path


class ScipArm(StagesCase):
    """The scip arm with a fake driver: never staged, held to its bytes."""

    arms = ("scip",)

    def setUp(self) -> None:
        super().setUp()
        self.scip = fake_scip(os.path.join(self.dir, "scip_trace"))

    def test_dry_run_runs_the_driver_after_the_harness_arms(self) -> None:
        self.arms = ("vanilla", "scip")
        proc = self.dry_run(time_limit="7", scip=self.scip)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn(
            f"scip   {self.scip} ({SCIP_VERSION}; tpi tinycthread 1.2), 10 threads",
            proc.stdout,
        )
        cmds = [
            shlex.split(ln[2:])
            for ln in proc.stdout.splitlines()
            if ln.startswith("$ ")
        ]
        self.assertEqual(len(cmds), 4)
        for name, (harness, scip) in zip(
            ("flugpl", "egout"), zip(cmds[::2], cmds[1::2])
        ):
            self.assertEqual(flags(harness)["--configs"], ["vanilla"])
            self.assertEqual(scip[0], self.scip)
            self.assertIn(name, os.path.basename(scip[1]))
            self.assertEqual(scip[2:], ["10", "7", "0"])
        # Run in place, never staged.
        self.assertNotIn(f"stage  {self.scip}", proc.stdout)

    def test_missing_driver(self) -> None:
        proc = self.dry_run(scip=os.path.join(self.dir, "none"))
        self.assertFails(proc, "no SCIP driver at")

    def test_not_the_driver(self) -> None:
        proc = self.dry_run(scip=self.vanilla)
        self.assertFails(proc, "is not bench/scip/scip_trace.cpp's driver")

    def test_scip_without_threads(self) -> None:
        serial = fake_scip(os.path.join(self.dir, "serial"), tpi="none")
        proc = self.dry_run(scip=serial)
        self.assertFails(proc, "has no threading library")

    def test_run_records_the_driver_and_resume_holds_it(self) -> None:
        one = self.instance_list("flugpl")
        proc = self.stages_run(time_limit="5", scip=self.scip, instances=one)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        out = os.path.join(self.dir, "out")
        with open(os.path.join(out, "scip", "seed0", "flugpl.log")) as f:
            log = f.read()
        self.assertIn("\nargs ", log)
        self.assertTrue(log.startswith(f"$ {self.scip} "))
        cpu = os.path.join(out, "_harness", "cpu", "scip", "seed0", "flugpl.txt")
        self.assertTrue(os.path.isfile(cpu))
        with open(os.path.join(out, "_harness", "manifest.json")) as f:
            record = json.load(f)["arms"]["scip"]
        self.assertEqual(record["binary"], self.scip)
        self.assertEqual(record["threads"], 10)
        self.assertEqual(record["version"], f"{SCIP_VERSION}; tpi tinycthread 1.2")
        report = stages("report", "--output", out, "--build-dir", BUILD)
        self.assertEqual(report.returncode, 0, report.stderr)
        self.assertRegex(
            report.stdout, r"(?m)^\| flugpl \| 0 \| 0\.1 \| 0\.5 \| 0\.0 \| 1 \| ok \|$"
        )
        other = fake_scip(os.path.join(self.dir, "other"), objective="1201501")
        proc = self.stages_run(time_limit="5", scip=other, instances=one)
        self.assertFails(proc, "scip sha256: tree has")

    def test_resume_holds_the_version_of_the_same_bytes(self) -> None:
        # A SCIP rebuilt under the driver's rpath: same bytes, another line.
        driver = fake_scip(os.path.join(self.dir, "rpath"), tpi='$(cat "$0.tpi")')
        with open(driver + ".tpi", "w") as f:
            f.write("tinycthread 1.2\n")
        one = self.instance_list("flugpl")
        proc = self.stages_run(time_limit="5", scip=driver, instances=one)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        with open(driver + ".tpi", "w") as f:
            f.write("openmp\n")
        proc = self.stages_run(
            time_limit="5", scip=driver, instances=self.instance_list("egout")
        )
        self.assertFails(proc, "scip version: tree has")

    def test_a_failed_solve_is_recorded(self) -> None:
        broken = os.path.join(self.dir, "broken")
        with open(broken, "w") as f:
            f.write(
                "#!/bin/sh\n"
                'if [ "$1" = --version ]; then\n'
                f'  echo "{SCIP_VERSION}"; echo "tpi tinycthread 1.2"; exit 0\n'
                "fi\n"
                "echo 'SCIP Error (-1)' >&2; exit 1\n"
            )
        os.chmod(broken, 0o755)
        proc = self.stages_run(
            time_limit="5", scip=broken, instances=self.instance_list("flugpl")
        )
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        self.assertIn("flugpl scip seed0: FAILED", proc.stdout)
        err = os.path.join(self.dir, "out", "scip", "seed0", "flugpl.log.err")
        with open(err) as f:
            text = f.read()
        self.assertIn("SCIP Error (-1)", text)
        self.assertIn("exited 1", text)
        log = os.path.join(self.dir, "out", "scip", "seed0", "flugpl.log")
        self.assertFalse(os.path.exists(log))
        self.assertFalse(os.path.exists(log + ".stdout"))


def fake_sysfs(
    root: str, siblings: dict[int, int], list_name: str = "core_cpus_list", **files: str
) -> str:
    """A sysfs CPU tree: package 0, CPU c on core siblings[c] (its CPUs in
    `list_name`, `core_id` 0 on every CPU, as across dies), plus `files` (a
    path relative to the root, `/` written as `__`, and its content)."""

    def write(rel: str, text: str) -> None:
        path = os.path.join(root, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text + "\n")

    write("online", f"0-{max(siblings)}")
    for cpu, core in siblings.items():
        write(f"cpu{cpu}/topology/physical_package_id", "0")
        write(f"cpu{cpu}/topology/core_id", "0")
        same = (c for c, k in siblings.items() if k == core)
        write(f"cpu{cpu}/topology/{list_name}", ",".join(map(str, same)))
    for rel, text in files.items():
        write(rel.replace("__", "/"), text)
    return root


class Hardware(unittest.TestCase):
    """The hardware probes on a fake sysfs: topology, pinning, frequency policy."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        # Four cores, SMT-2 numbered as Linux numbers it on x86: CPU c and
        # c + 4 are siblings.
        self.smt = {c: c % 4 for c in range(8)}

    def test_cpu_lists(self) -> None:
        self.assertEqual(
            stages_py.parse_cpu_list("0-3,8,10-11"), [0, 1, 2, 3, 8, 10, 11]
        )
        self.assertEqual(stages_py.parse_cpu_list(""), [])

    def test_topology(self) -> None:
        root = fake_sysfs(self.tmp.name, self.smt)
        topology = stages_py.cpu_topology(root)
        # Cores by the CPUs they hold, not by core_id, which repeats here.
        self.assertEqual(topology, {c: (0, c % 4) for c in range(8)})
        self.assertEqual(stages_py.cpu_topology(os.path.join(root, "none")), {})

    def test_topology_from_the_older_siblings_list(self) -> None:
        root = fake_sysfs(self.tmp.name, self.smt, list_name="thread_siblings_list")
        self.assertEqual(
            stages_py.cpu_topology(root), {c: (0, c % 4) for c in range(8)}
        )

    def test_cores_this_process_may_use(self) -> None:
        topology = stages_py.cpu_topology(fake_sysfs(self.tmp.name, self.smt))
        self.assertEqual(stages_py.allowed_cores(topology, set(range(8))), 4)
        self.assertEqual(stages_py.allowed_cores(topology, {0, 4, 1}), 2)

    def test_one_cpu_per_core_away_from_core_0(self) -> None:
        topology = stages_py.cpu_topology(fake_sysfs(self.tmp.name, self.smt))
        every = set(range(8))
        self.assertEqual(stages_py.pin_cpus(topology, every, 2), [2, 3])
        self.assertEqual(stages_py.pin_cpus(topology, every, 4), [0, 1, 2, 3])
        # More threads than cores: refused, never doubled up on siblings.
        self.assertIsNone(stages_py.pin_cpus(topology, every, 5))
        self.assertIsNone(stages_py.pin_cpus(topology, every, 0))
        # Only CPUs this process may use: core 3 by its sibling 7, core 2 not.
        self.assertEqual(stages_py.pin_cpus(topology, {0, 1, 5, 7}, 3), [0, 1, 7])

    def test_frequency_policy(self) -> None:
        per_cpu = {
            f"cpu{c}__cpufreq__{name}": value
            for c in range(8)
            for name, value in (
                ("scaling_driver", "amd-pstate-epp"),
                ("scaling_governor", "performance" if c else "powersave"),
                ("scaling_max_freq", "3000000"),
            )
        }
        root = fake_sysfs(self.tmp.name, self.smt, cpufreq__boost="0", **per_cpu)
        self.assertEqual(
            stages_py.frequency_policy(root),
            {
                "driver": ["amd-pstate-epp"],
                "governor": ["performance", "powersave"],
                "energy_performance_preference": [],
                "max_khz": [3000000],
                "turbo": False,
            },
        )

    def test_per_cpu_boost_over_the_pinned_cpus(self) -> None:
        # amd-pstate: a boost switch per CPU, the global one beside it.
        per_cpu = {f"cpu{c}__cpufreq__boost": "1" if c == 7 else "0" for c in range(8)}
        root = fake_sysfs(self.tmp.name, self.smt, cpufreq__boost="0", **per_cpu)
        self.assertIs(stages_py.frequency_policy(root)["turbo"], True)
        self.assertIs(stages_py.frequency_policy(root, cpus=[2, 3])["turbo"], False)

    def test_intel_turbo_and_none(self) -> None:
        root = fake_sysfs(self.tmp.name, self.smt, intel_pstate__no_turbo="0")
        self.assertIs(stages_py.frequency_policy(root)["turbo"], True)
        os.remove(os.path.join(root, "intel_pstate", "no_turbo"))
        self.assertIsNone(stages_py.frequency_policy(root)["turbo"])

    def test_root_lp_race_threads_are_declared(self) -> None:
        # An arm with the side root LP race declares its two threads beside
        # the race's own, from its flags or its manifest record; `off` adds none.
        arms = {
            "x-on": ("--root-lp-race", "on"),
            "x-auto": ("--seed-offset", "1", "--root-lp-race", "auto"),
            "x-off": ("--root-lp-race", "off"),
        }
        with unittest.mock.patch.dict(stages_py.RACE_ARMS, arms):
            self.assertEqual(stages_py.root_lp_threads("x-on"), 2)
            self.assertEqual(stages_py.root_lp_threads("x-auto"), 2)
            self.assertEqual(stages_py.root_lp_threads("x-off"), 0)
            self.assertEqual(stages_py.root_lp_threads("stage1"), 0)
            self.assertEqual(stages_py.root_lp_threads("vanilla"), 0)
            self.assertEqual(stages_py.declared_busy({}, "x-on"), "10+2")
            self.assertEqual(stages_py.declared_busy({}, "x-off"), "10")
            record = {"busy_threads": 6, "root_lp_threads": 2}
            self.assertEqual(stages_py.declared_busy({"x-on": record}, "x-on"), "6+2")
        # A HiGHS arm keeps all its threads busy (#116); a tree from HiGHS
        # 1.15.1 recorded one search worker and `all`'s heuristic bursts, in
        # each of the record forms it was written in.
        busy = stages_py.declared_busy
        self.assertEqual(busy({}, "all"), "10")
        today = {"threads": 6, "busy_threads": 6, "heuristic_threads": 0}
        self.assertEqual(busy({"all": today}, "all"), "6")
        self.assertEqual(busy({"vanilla": today}, "vanilla"), "6")
        for all_rec, vanilla_rec in (
            (
                {"threads": 10, "busy_threads": 1, "heuristic_threads": 10},
                {"threads": 10, "busy_threads": 1, "heuristic_threads": 0},
            ),
            ({"threads": 10, "busy_threads": 1}, {"threads": 10, "busy_threads": 1}),
            ({"threads": 10}, {"threads": 10}),
        ):
            self.assertEqual(busy({"all": all_rec}, "all"), "1+10", all_rec)
            self.assertEqual(
                busy({"vanilla": vanilla_rec}, "vanilla"), "1", vanilla_rec
            )

    def test_gpu(self) -> None:
        # A race arm ran on a GPU when its record names a device; a record
        # from before mip-concurrent #142 names none; `all`'s is unknown here.
        gpu = stages_py.declared_gpu
        self.assertEqual(gpu({"stage4": {"cuda": True, "gpu": "RTX"}}, "stage4"), "GPU")
        self.assertEqual(gpu({"stage4": {"cuda": True, "gpu": None}}, "stage4"), "CPU")
        self.assertEqual(gpu({"stage4": {"busy_threads": 16}}, "stage4"), "CPU")
        self.assertEqual(gpu({}, "vanilla"), "CPU")
        # `all`'s record names the device it saw (#145); one from before
        # names none and is unknown.
        self.assertEqual(gpu({"all": {"cuda": True, "gpu": "RTX"}}, "all"), "GPU")
        self.assertEqual(gpu({"all": {"cuda": True, "gpu": None}}, "all"), "CPU")
        self.assertIsNone(gpu({"all": {"cuda": True}}, "all"))
        self.assertIsNone(gpu({}, "all"))
        # A pinned run warns when an arm keeps more threads busy throughout
        # than the pinned cores: a CUDA build's `all` that sees a device.
        for seen, warned in (("RTX", True), (None, False)):
            manifest = {
                "pinning": list(range(10)),
                "arms": {"all": {"cuda": True, "gpu": seen}, "stage4": {}},
                "invocations": [{"frequency": {"turbo": False}}],
            }
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                stages_py.warn_hardware(manifest, ["all", "stage4"], 8)
            self.assertEqual(
                "12 busy threads on 10 pinned cores" in err.getvalue(), warned
            )
            self.assertEqual("warning" in err.getvalue(), warned, err.getvalue())
        # The build says whether it is a CUDA one; a build from before the
        # switch is not.
        with tempfile.TemporaryDirectory() as build:
            self.assertFalse(stages_py.build_cuda(build))
            cache = os.path.join(build, "CMakeCache.txt")
            for value, cuda in (("ON", True), ("OFF", False)):
                with open(cache, "w") as f:
                    f.write(f"MIP_CONCURRENT_CUDA_BUILD:INTERNAL={value}\n")
                self.assertEqual(stages_py.build_cuda(build), cuda)
        # CUDA_VISIBLE_DEVICES hiding every device, or naming none CUDA
        # knows, leaves none, whatever the host.
        for hidden in ("", "-1", "foo"):
            with unittest.mock.patch.dict(os.environ, {"CUDA_VISIBLE_DEVICES": hidden}):
                self.assertIsNone(stages_py.gpu_device())
        # A CUDA build's race arm resumes only on the device it first saw.
        with tempfile.NamedTemporaryFile() as binary:
            manifest = {
                "time_limit": 60.0,
                "pinning": None,
                "arms": {
                    "stage4": {
                        "sha256": stages_py.sha256(binary.name),
                        "args": list(stages_py.RACE_ARMS["stage4"]),
                        "workers": 8,
                        "cuda": True,
                        "gpu": "RTX",
                    }
                },
            }

            def resume(seen: str | None) -> None:
                with unittest.mock.patch.object(
                    stages_py, "gpu_device", return_value=seen
                ):
                    stages_py.check_resume(
                        manifest, {"stage4": binary.name}, 8, 60.0, None
                    )

            resume("RTX")
            with self.assertRaisesRegex(SystemExit, "stage4 gpu: tree has 'RTX'"):
                resume(None)
            # A CPU build's record is not held to the host's devices.
            manifest["arms"]["stage4"].update(cuda=False, gpu=None)
            resume("RTX")


class RootLp(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def log(self, arm: str, seed: int, inst: str, text: str) -> None:
        path = os.path.join(self.tmp.name, arm, f"seed{seed}")
        os.makedirs(path, exist_ok=True)
        with open(os.path.join(path, f"{inst}.log"), "w") as f:
            f.write(text)

    def test_root_lp_bound_instances_and_winners(self) -> None:
        # stage4 takes 8 s (seed median) to its root LP on slow: over 10% of
        # 60 s, so slow is root-LP-bound; fast is not.  The side race arm's
        # own times do not decide it.
        for seed, (slow, fast) in enumerate(((8.0, 0.5), (9.0, 0.4), (2.0, 0.6))):
            self.log("stage4", seed, "slow", f"root LP     {slow}\nroot LP race off\n")
            self.log("stage4", seed, "fast", f"root LP     {fast}\nroot LP race off\n")
        # stage4 cut at the limit before its root LP on every seed of cut:
        # root-LP-bound at its run time, a lower bound.  stage3 is no side
        # race arm's base, so its slow root LP on fast decides nothing.
        for seed in range(3):
            self.log("stage4", seed, "cut", "time        60.0\nroot LP     none\n")
            self.log("stage3", seed, "fast", "root LP     30.0\nroot LP race off\n")
            # A log from before #75: no `root LP` line, left out.
            self.log("stage3", seed, "cut", "time        60.0\n")
        self.log("stage4-rootlp", 0, "slow", "root LP     3.0\nroot LP race ipx 2.5\n")
        self.log(
            "stage4-rootlp", 0, "fast", "time 0.2\nroot LP     none\nroot LP race\n"
        )
        self.log("stage4-rootlp", 2, "fast", "root LP     none\nroot LP race none\n")
        self.log("stage4-rootlp", 1, "fast", "root LP     7.0\nroot LP race pdlp 0.1\n")
        self.assertEqual(
            stages_py.root_lp(
                os.path.join(self.tmp.name, "stage4", "seed0", "slow.log")
            ),
            (8.0, True, None),
        )
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            stages_py.print_root_lp(
                self.tmp.name,
                ["vanilla", "stage3", "stage4", "stage4-rootlp"],
                ["slow", "fast", "cut"],
                60.0,
            )
        text = out.getvalue()
        self.assertIn("| slow * | - | 8.00 | 3.00 |", text)
        self.assertIn("| fast | 30.00 | 0.50 | >=3.60 |", text)
        self.assertIn("| cut * | - | >=60.00 | - |", text)
        self.assertIn("Root-LP-bound (`*`): stage4 takes over", text)
        self.assertIn(
            "stage4-rootlp's side root LP race won by: ipx 1, none 1, pdlp 1.", text
        )
        self.assertIn(
            "Root-LP-bound: slow, cut (report them with `--instances`).", text
        )

    def test_silent_without_a_side_race_arm(self) -> None:
        self.log("stage4", 0, "slow", "root LP     8.0\n")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            stages_py.print_root_lp(self.tmp.name, ["stage4"], ["slow"], 60.0)
        self.assertEqual(out.getvalue(), "")


class Lock(StagesCase):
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
        # It marks its start: the HiGHS arms run in a process each, so the
        # driver is killed only once vanilla's harness holds the solve.
        started = os.path.join(self.dir, "started")
        blocked = fake_highs(
            os.path.join(self.dir, "blocked-highs"),
            on_solve=f"touch {started}; while [ ! -e {release} ]; do sleep 0.05; done",
        )
        args = {
            "vanilla": blocked,
            "lock": self.lock,
            "instances": self.instance_list("flugpl"),
        }
        driver = self.popen(os.path.join(self.dir, "1.out"), time_limit="5", **args)
        self.assertTrue(wait_for(lambda: os.path.exists(started)))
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
        # The orphan's measuring wrapper recorded the run it finished.
        cpu = os.path.join(self.dir, "out", "_harness", "cpu", "vanilla", "seed0")
        self.assertTrue(os.path.isfile(os.path.join(cpu, "flugpl.txt")))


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
        proc = stages(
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
        # counts any incumbent, late-b's too.  Its #OptFound, #OptProven and
        # SGM(Time) columns are the harness's to test: it scores them
        # against its own resolved reference.
        headline = proc.stdout.split("## mipfeas Headline Metrics", 1)[1]
        for arm, runs in EXPECTED.items():
            m = re.search(
                rf"^{arm}\s+([\d.]+)\s+(\d+)\s+\d+\s+\d+\s+[\d.]+\s+(\d+)$",
                headline,
                re.MULTILINE,
            )
            self.assertIsNotNone(m, headline)
            self.assertAlmostEqual(
                float(m.group(1)), sgm([r[0] for r in runs.values()], 0.001), 6
            )
            self.assertEqual(int(m.group(2)), sum(bool(RUNS[arm][i][0]) for i in runs))
            self.assertEqual(int(m.group(3)), len(runs))

        # The arms table: PI SGM, feasible, opt. found, opt. proven, time
        # SGM, then wins and losses against the reference arm, `all`.
        rows = arm_rows(proc.stdout)
        for arm, runs in EXPECTED.items():
            cols = list(zip(*runs.values()))
            self.assertAlmostEqual(float(rows[arm][0]), sgm(cols[0], 0.001), 4)
            self.assertEqual(rows[arm][1:4], [str(sum(c)) for c in cols[1:4]])
            self.assertAlmostEqual(float(rows[arm][4]), sgm(cols[4], 1.0), 1)
        # all wins mik-250-20-75-4 outright and neos-911970, where vanilla was
        # killed (a killed run has no primal bound; see bench/README.md).
        self.assertEqual(rows["all"][5:7], ["-", "-"])
        self.assertEqual(rows["vanilla"][5:7], ["0", "2"])


# ── race arms ────────────────────────────────────────────────────────────────
#
# A race's log is mip-concurrent's result block and incumbent trace, its live
# table's rows (`live_log`) or, from a build before the table, the `incumbent`
# lines after the result (`race_log`); the report turns it into the harness's SolveResult and scores it with the
# harness's functions.  Same T, same z*, and the `all` runs above as the
# reference.  The race's status is its own word, which the report maps to
# HiGHS's.
RACE_RUNS = {
    # 2 on [0, 10), 0.5 on [10, 50), 0 after: 0.4.  Proved at 50 s.
    "30n20b8": ([(10, 604), (50, 302)], "optimal", 50),
    # Nothing found by the limit.
    "air05": ([], "time limit", 100),
    # Killed before it printed an incumbent.
    "neos-911970": ([], KILLED, None),
    # 2 on [0, 10), 0.5 on [10, 30), 0 after: 0.3; reached z*, unproven.
    "mik-250-20-75-4": ([(10, -26150.5), (30, -52301)], "time limit", 100),
    # z* = 0: 2 on [0, 5), 0.1 on [5, 20), 0 after: (10 + 1.5) / 100.
    "cbs-cta": ([(5, 0.1), (20, 0)], "time limit", 100),
}
EXPECTED_RACE = {
    "30n20b8": (0.4, True, True, True, 50),
    "air05": (2.0, False, False, False, 100),
    "neos-911970": (2.0, False, False, False, 100),
    "mik-250-20-75-4": (0.3, True, True, False, 100),
    "cbs-cta": (0.115, True, True, False, 100),
}


def race_log(timeline: list[tuple[float, float]], status: str, run_time) -> str:
    """A race's log as the driver writes it: the command, then mip-concurrent's output."""
    rows = ["$ mip-concurrent model.mps.gz --time-limit 100 --workers 2 --seed 0"]
    if status == KILLED:
        rows += ["", "--- runner ---", "TIMEOUT: process killed after 270.0s"]
        return "\n".join(rows) + "\n"
    objective = f"{timeline[-1][1]:.17g}" if timeline else "inf"
    rows += [
        "worker  seat     status   primal bound  dual bound  time (s)",
        "     0  default  stopped  1  0  1.00",
        "",
        f"status      {status} (gap limit reached)",
        f"objective   {objective}",
        "dual bound  -inf",
        "gap         inf%",
        f"time        {run_time:.3f}",
        "exchange    on",
        "winner      worker 0 (default)",
    ]
    rows += [
        f"incumbent   {t:.3f} {z:.17g} {i % 2}" for i, (t, z) in enumerate(timeline)
    ]
    return "\n".join(rows) + "\n"


def live_log(timeline: list[tuple[float, float]], status: str, run_time) -> str:
    """`race_log`'s run from a build that prints the race live: a header, a row
    per new best objective with heartbeat rows between, then the result lines
    without the incumbent lines.  Worker 0, a HiGHS seat, finds by one source
    after another, a capital, a small letter and none.  Worker 1's seat has a blank in its name, as a
    --config portfolio's may."""
    command, *result = race_log(timeline, status, run_time).splitlines()
    rows = [
        command,
        "mip-concurrent 0.1.0",
        "model    model: 3 rows, 2 columns (2 integer), 6 nonzeros, minimize",
        "race     2 threads: 1 HiGHS seat, 1 LocalMIP; exchange on, bound sharing on",
        "limits   time 100 s, relative gap 0, seed 0",
        "",
        "      time           objective   dual bound      gap    nodes  found by",
        "     1.000                   -            -        -        0",
    ]
    for i, (t, z) in enumerate(timeline):
        letter, finder = (
            ("Tz*"[i // 2 % 3], "0 default") if i % 2 == 0 else ("M", "1 local mip")
        )
        # Nothing but the objective is known at the first.
        bound, gap, nodes = ("-", "-", "-") if i == 0 else (-1e5, "12.34%", i)
        rows += [
            f"{letter} {t:>8.3f} {z!r:>19} {bound:>12} {gap:>8} {nodes:>8}  {finder}",
            f"  {t + 1:>8.3f} {z!r:>19} {-1e5:>12} {'12.34%':>8} {i:>8}",
        ]
    result = [line for line in result if not line.startswith("incumbent")]
    return "\n".join(["\n".join(rows), *result]) + "\n"


def scip_log(timeline: list[tuple[float, float]], status: str, run_time) -> str:
    """The SCIP driver's log as `run` writes it: the command, SCIP's own
    output (none of whose lines the race's parser reads), the race's result
    lines and the driver's own."""
    head = [
        "$ scip_trace model.mps.gz 16 100 0",
        "SCIP version 10.1.0 [precision: 8 byte] [memory: block] [mode: optimized]",
        "presolving:",
        "L 0.5s|     1 |     0 |    25 |     - | alns|   0 |  10 |  5 | 1.0 | 2.0 ",
        "SCIP Status       : solving was interrupted [time limit reached]",
        "Total Time         :     100.00",
        "  solving          :     100.00",
    ]
    race = race_log(timeline, status, run_time).splitlines()[1:]
    tail = (
        []
        if status == KILLED
        else ["presolve    1.234", f"scip time   {run_time:.3f}", "trace check ok"]
    )
    return "\n".join([*head, *race, *tail]) + "\n"


def arm_rows(stdout: str) -> dict[str, list[str]]:
    """The arms table's cells after the arm's name, by arm."""
    table = stdout.split("## Arms", 1)[1].split("###", 1)[0]
    return {
        m.group(1): m.group(2).split(" | ")
        for m in re.finditer(r"^\| ([\w-]+) \| (.*) \|$", table, re.MULTILINE)
        if m.group(1) != "arm"
    }


def traces(tree: str) -> dict[tuple[str, str], list[tuple[str, float, float]]]:
    """The report's traces.csv beside its runs.csv: (event, time, primal) by
    (arm, instance), an empty primal as infinity."""
    out: dict[tuple[str, str], list[tuple[str, float, float]]] = {}
    with open(os.path.join(tree, "traces.csv")) as f:
        for r in csv.DictReader(f):
            primal = float(r["primal"]) if r["primal"] else math.inf
            out.setdefault((r["config"], r["instance"]), []).append(
                (r["event"], float(r["time"]), primal)
            )
    return out


class RaceScoring(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.tree = self.tmp.name
        for arm, runs, log in (
            ("all", {i: RUNS["all"][i] for i in RACE_RUNS}, highs_log),
            ("stage1", RACE_RUNS, race_log),
        ):
            os.makedirs(os.path.join(self.tree, arm, "seed0"))
            for inst, run in runs.items():
                with open(
                    os.path.join(self.tree, arm, "seed0", f"{inst}.log"), "w"
                ) as f:
                    f.write(log(*run))

    def report(self, *extra: str) -> subprocess.CompletedProcess[str]:
        csv_path = os.path.join(self.tree, "runs.csv")
        return stages(
            "report",
            "--output",
            self.tree,
            "--time-limit",
            f"{T:g}",
            "--csv",
            csv_path,
            "--build-dir",
            BUILD,
            *extra,
        )

    def test_report_scores_a_race_with_the_harness(self) -> None:
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        with open(os.path.join(self.tree, "runs.csv")) as f:
            got = {(r["config"], r["instance"]): r for r in csv.DictReader(f)}
        self.assertEqual(len(got), 2 * len(RACE_RUNS))
        for inst, (pi, feasible, found, proven, t) in EXPECTED_RACE.items():
            row = got["stage1", inst]
            self.assertAlmostEqual(float(row["primal_integral"]), pi, 6, inst)
            self.assertEqual(row["feasible"], str(feasible), inst)
            self.assertEqual(row["opt_found"], str(found), inst)
            self.assertEqual(row["opt_proven"], str(proven), inst)
            self.assertEqual(float(row["solve_time"]), t, inst)
        self.assertEqual(got["stage1", "air05"]["status"], "Time limit reached")
        self.assertEqual(got["stage1", "neos-911970"]["killed"], "True")
        # The harness's word for a killed run, as for a killed HiGHS log.
        self.assertEqual(got["stage1", "neos-911970"]["status"], "Killed (timeout)")
        # Busy threads are a column of every row, empty where a run has no
        # CPU record (these hand-made logs carry no `cpu` lines).
        self.assertTrue(all(r["busy_threads"] == "" for r in got.values()))
        # A killed race returned nothing: its trace has no end; every other
        # run's ends with its return.
        trace = traces(self.tree)
        ends = {k for k, rows in trace.items() if rows[-1][0] == "end"}
        self.assertEqual(
            ends,
            {("stage1", i) for i in RACE_RUNS if i != "neos-911970"}
            | {k for k in trace if k[0] == "all"},
        )

        rows = arm_rows(proc.stdout)
        self.assertEqual(list(rows), ["all", "stage1"])
        cols = list(zip(*EXPECTED_RACE.values()))
        self.assertAlmostEqual(float(rows["stage1"][0]), sgm(cols[0], 0.001), 4)
        self.assertEqual(rows["stage1"][1:4], [str(sum(c)) for c in cols[1:4]])
        # Against all: ties on 30n20b8 and mik-250-20-75-4, nothing on air05,
        # a loss on neos-911970 (the race was killed), a win on cbs-cta.
        self.assertEqual(rows["stage1"][5:7], ["1", "1"])
        # Then the first-incumbent SGM over the three feasible runs (10, 10
        # and 5 s), the primal-gap SGM at the limit and the one killed run.
        self.assertAlmostEqual(float(rows["stage1"][7]), sgm([10, 10, 5], 1.0), 1)
        gaps = [float(got["stage1", i]["primal_gap"]) for i in RACE_RUNS]
        self.assertAlmostEqual(float(rows["stage1"][8]), sgm(gaps, 0.001), 4)
        self.assertEqual(rows["stage1"][9], "1")
        self.assertNotIn("### Late returns", proc.stdout)
        # One per-instance row per instance, a column per arm.
        per_instance = proc.stdout.split("### Primal integral per instance", 1)[1]
        self.assertRegex(per_instance, r"(?m)^\| 30n20b8 \| 0\.1000 \| 0\.4000 \|$")

    def test_live_rows_score_as_incumbent_lines(self) -> None:
        # The same runs in both forms: the same report, rows and traces.
        # cbs-cta's last incumbent is its LNS worker's, read from its row too.
        reports = []
        for log in (race_log, live_log):
            for inst, run in RACE_RUNS.items():
                path = os.path.join(self.tree, "stage1", "seed0", f"{inst}.log")
                with open(path, "w") as f:
                    f.write(log(*run))
                    if inst == "cbs-cta":
                        f.write("lns         1 mutation 4 2 2 0\n")
            proc = self.report()
            self.assertEqual(proc.returncode, 0, proc.stderr)
            with open(os.path.join(self.tree, "runs.csv")) as f:
                reports.append((proc.stdout, f.read(), traces(self.tree)))
        self.assertRegex(reports[0][0], r"(?m)^\| stage1 \| .* \| 1/1 \|$")
        self.assertEqual(reports[0], reports[1])

    def test_a_killed_race_scores_the_rows_it_printed(self) -> None:
        # Killed while it wrote its second incumbent's row, at 50 s: 2 on
        # [0, 10), 0.5 on [10, 100).  The cut row is no incumbent.
        text = live_log([(10, 604), (50, 302)], "optimal", 50)
        cut = text[: text.index(" local mip")]
        self.assertRegex(cut, r"\nM +50\.000 +302 .* 1$")
        with open(os.path.join(self.tree, "stage1", "seed0", "30n20b8.log"), "w") as f:
            f.write(f"{cut}\n--- runner ---\nTIMEOUT: process killed after 270.0s\n")
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        with open(os.path.join(self.tree, "runs.csv")) as f:
            got = {(r["config"], r["instance"]): r for r in csv.DictReader(f)}
        row = got["stage1", "30n20b8"]
        self.assertAlmostEqual(float(row["primal_integral"]), 0.65, 6)
        self.assertEqual((row["killed"], row["feasible"]), ("True", "True"))
        self.assertEqual(row["status"], "Killed (timeout)")
        self.assertEqual(
            traces(self.tree)["stage1", "30n20b8"], [("incumbent", 10, 604)]
        )

    def test_report_scores_scip_as_a_race(self) -> None:
        # The SCIP driver's log is SCIP's own output, then the race's lines
        # and its own: scored by the race's parser, with the same numbers.
        os.makedirs(os.path.join(self.tree, "scip", "seed0"))
        # cbs-cta returns 20 s late, optimal with an incumbent found after the
        # limit: cut there, as stage1's run, with neither.
        late = {
            "cbs-cta": ([*RACE_RUNS["cbs-cta"][0], (T + 10, -1)], "optimal", T + 20)
        }
        for inst, run in (RACE_RUNS | late).items():
            with open(
                os.path.join(self.tree, "scip", "seed0", f"{inst}.log"), "w"
            ) as f:
                f.write(scip_log(*run))
        cpu = os.path.join(self.tree, "_harness", "cpu", "scip", "seed0", "air05.txt")
        os.makedirs(os.path.dirname(cpu))
        with open(cpu, "w") as f:
            f.write("cpu 1500 100\n")
        proc = self.report("--arms", "stage1", "scip")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        with open(os.path.join(self.tree, "runs.csv")) as f:
            got = {(r["config"], r["instance"]): r for r in csv.DictReader(f)}
        for inst, (pi, feasible, found, proven, t) in EXPECTED_RACE.items():
            row = got["scip", inst]
            self.assertAlmostEqual(float(row["primal_integral"]), pi, 6, inst)
            self.assertEqual(row["opt_proven"], str(proven), inst)
            self.assertEqual(float(row["solve_time"]), t, inst)
        self.assertEqual(got["scip", "neos-911970"]["status"], "Killed (timeout)")
        self.assertEqual(got["scip", "cbs-cta"]["status"], "Time limit reached")
        self.assertEqual(float(got["scip", "cbs-cta"]["primal_bound"]), 0)
        # Its trace is as recorded: the incumbent after the limit stays, and a
        # killed run, without a return, has no end.
        trace = traces(self.tree)
        self.assertIn(("incumbent", T + 10, -1), trace["scip", "cbs-cta"])
        self.assertEqual(trace["scip", "cbs-cta"][-1][:2], ("end", T + 20))
        self.assertNotIn("end", [e for e, *_ in trace.get(("scip", "neos-911970"), [])])
        # Its driver's CPU record, as a HiGHS run's.
        self.assertEqual(got["scip", "air05"]["busy_threads"], "15.000")
        self.assertEqual(arm_rows(proc.stdout)["scip"], arm_rows(proc.stdout)["stage1"])
        table = proc.stdout.split("### SCIP", 1)[1].split("###", 1)[0]
        self.assertRegex(
            table, r"(?m)^\| 30n20b8 \| 0 \| 1\.2 \| 50\.0 \| 0\.0 \| 2 \| ok \|$"
        )
        self.assertRegex(
            table, r"(?m)^\| air05 \| 0 \| 1\.2 \| 100\.0 \| 0\.0 \| 0 \| ok \|$"
        )
        self.assertRegex(
            table, r"(?m)^\| cbs-cta \| 0 \| 1\.2 \| 120\.0 \| 20\.0 \| 2 \| ok \|$"
        )
        # A killed run has no driver lines.
        self.assertRegex(
            table, r"(?m)^\| neos-911970 \| 0 \| - \| - \| - \| 0 \| - \|$"
        )

    def test_scip_scores_as_returned(self) -> None:
        # The trace's incumbents better than what SCIP returned are dropped,
        # and a returned objective the trace's improving filter hid goes in at
        # the first dropped incumbent's time.
        ph = stages_py.import_harness(os.path.join(MH_SRC, "bench"), "parse_highs_log")
        path = os.path.join(self.tree, "scip.log")
        for sense, trace, returned, want in (
            # square41's shape: 73 hidden behind 52, put in at 149.4 s.
            (
                "minimize",
                [(148.7, 75), (149.4, 52), (284.5, 26)],
                73,
                [(148.7, 75), (149.4, 73)],
            ),
            # The returned 52 is in the trace; 26 after it is dropped.
            (
                "minimize",
                [(148.7, 75), (149.4, 52), (284.5, 26)],
                52,
                [(148.7, 75), (149.4, 52)],
            ),
            # Within 1e-6 relative of the returned objective: kept.
            ("minimize", [(10, 75), (20, 52 - 1e-6)], 52, [(10, 75), (20, 52 - 1e-6)]),
            # Maximizing: better is larger.
            ("maximize", [(10, 5), (20, 9)], 7, [(10, 5), (20, 7)]),
            # Nothing returned: nothing kept.
            ("minimize", [(10, 75)], math.inf, []),
        ):
            with open(path, "w") as f:
                f.write(f"  Objective        : {sense}, 3 non-zeros\n")
            r = ph.SolveResult(primal_bound=returned)
            r.incumbents = [ph.Incumbent(t, z, "", 0) for t, z in trace]
            stages_py.scip_as_returned(ph, r, path)
            got = [(i.time, i.objective) for i in r.incumbents]
            self.assertEqual(got, want, (sense, trace, returned))
        # Killed before it returned: its trace is kept.
        r = ph.SolveResult(killed=True)
        r.incumbents = [ph.Incumbent(10, 75, "", 0)]
        stages_py.scip_as_returned(ph, r, path)
        self.assertEqual(len(r.incumbents), 1)

    def test_report_cuts_a_late_race_at_the_limit(self) -> None:
        # The race reaches all's 302 only after the limit, proves it, and
        # returns 30 s late: cut at the limit it holds 604, so all wins
        # 30n20b8 (a tie on the final bound), and nothing is proved.
        path = os.path.join(self.tree, "stage1", "seed0", "30n20b8.log")
        with open(path, "w") as f:
            f.write(race_log([(10, 604), (T + 20, 302)], "optimal", T + 30))
        late_row = r"(?m)^\| stage1 \| 0 \| 30n20b8 \| 130\.0 \| 30\.0 \|$"
        # Without a manifest the limit the tree ran at is unknown: the run is
        # cut at T but not listed.
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(arm_rows(proc.stdout)["stage1"][5:7], ["1", "2"])
        self.assertNotIn("### Late returns", proc.stdout)

        def ran_at(limit: float) -> None:
            os.makedirs(os.path.join(self.tree, "_harness"), exist_ok=True)
            path = os.path.join(self.tree, "_harness", "manifest.json")
            with open(path, "w") as f:
                json.dump({"arms": {}, "time_limit": limit}, f)

        ran_at(T)
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        rows = arm_rows(proc.stdout)
        self.assertEqual(rows["stage1"][5:7], ["1", "2"])
        self.assertEqual(rows["stage1"][3], "0")
        self.assertRegex(proc.stdout, late_row)
        with open(os.path.join(self.tree, "runs.csv")) as f:
            got = {(r["config"], r["instance"]): r for r in csv.DictReader(f)}
        self.assertEqual(float(got["stage1", "30n20b8"]["primal_bound"]), 604)
        # It proved optimality only after the limit: at the limit it was
        # still running.
        self.assertEqual(got["stage1", "30n20b8"]["status"], "Time limit reached")
        # Its trace is as it returned, uncut: every incumbent, then its end.
        self.assertEqual(
            traces(self.tree)["stage1", "30n20b8"],
            [("incumbent", 10, 604), ("incumbent", T + 20, 302), ("end", T + 30, 302)],
        )

        # Scored at 2T, the run is not cut, but it was late at the T it ran
        # at, so it is still listed.
        proc = self.report("--time-limit", f"{2 * T:g}")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertRegex(proc.stdout, late_row)

        # A tree run at 2T and scored at T: the same run is on time, so not
        # listed, but still read cut at T.
        ran_at(2 * T)
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(arm_rows(proc.stdout)["stage1"][5:7], ["1", "2"])
        self.assertNotIn("### Late returns", proc.stdout)

    def test_exchange_overhead(self) -> None:
        # Two workers per race.  Cutoff and import shares 0.01, 0.02 and 0.04
        # on three instances; whole-exchange shares (total over wall, summed
        # over the workers) 0.01, 0.02 and 0.04 and setups 0.2, 0.4 and 1 s
        # on three, cbs-cta's log from a build without them and
        # mik-250-20-75-4's without overhead lines; times to search, the
        # latest HiGHS worker's, 2.5 and 6 s on two and, on air05, whose
        # worker 1 never began its search, the race's 100 s; nothing on the
        # killed race.  Adoption shares (over the overhead lines' run time)
        # 0.01 and 0.03 on two, cbs-cta's log from a build before them.
        for inst, rows, whole, setup, search, adopt in (
            (
                "30n20b8",
                [(0.1, 0.4, 50), (0.0, 0.5, 50)],
                [(0.2, 50), (0.8, 50)],
                0.2,
                [1.5, 2.5],
                [0.5, 0.5],
            ),
            (
                "air05",
                [(1, 1, 100), (1, 1, 100)],
                [(1, 100), (3, 100)],
                0.4,
                [2.0, "-"],
                [2, 4],
            ),
            ("cbs-cta", [(2, 2, 100), (2, 2, 100)], [], None, [], []),
            ("mik-250-20-75-4", [], [(4, 100), (4, 100)], 1.0, [6.0, 0.5], []),
        ):
            with open(
                os.path.join(self.tree, "stage1", "seed0", f"{inst}.log"), "a"
            ) as f:
                if setup is not None:
                    f.write(f"setup       {setup:.17g}\n")
                f.writelines(
                    f"overhead    {w} {c:.17g} {i:.17g} {r:.17g}\n"
                    for w, (c, i, r) in enumerate(rows)
                )
                f.writelines(f"search      {w} {t}\n" for w, t in enumerate(search))
                f.writelines(f"adopt       {w} {t:.17g}\n" for w, t in enumerate(adopt))
                f.writelines(
                    f"exchtime    {w} 0.001 0.002 {t:.17g} {wall:.17g}\n"
                    for w, (t, wall) in enumerate(whole)
                )
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        table = proc.stdout.split("### Exchange overhead", 1)[1].split("###", 1)[0]
        rows = re.findall(r"(?m)^\| stage1 \| 0 \| (.+?) \|$", table)
        self.assertEqual(
            rows,
            [
                "cutoff and import share | 3 | 2.0000% | 4.0000%",
                "whole exchange share | 3 | 2.0000% | 4.0000%",
                "adoption share | 2 | 2.0000% | 3.0000%",
                "setup (s) | 3 | 0.400 | 1.000",
                "time to search (s) | 3 | 6.000 | 100.000",
            ],
        )

    def test_bound_sharing(self) -> None:
        # Blocked 0.5 s of 100 s and 1 s of 50 s: shares 0.5% and 2%.  air05
        # has overhead lines but no boundpool line (no bound sharing).
        for inst, blocked, run, bounds in (
            ("30n20b8", 0.5, 100, [(3, 1), (4, 0)]),
            ("cbs-cta", 1.0, 50, [(2, 5)]),
            ("air05", None, 100, []),
        ):
            with open(
                os.path.join(self.tree, "stage1", "seed0", f"{inst}.log"), "a"
            ) as f:
                f.write(f"overhead    0 0 0 {run:.17g}\n")
                f.writelines(
                    f"bounds      {w} {e} {i} 0 0.001 0.002\n"
                    for w, (e, i) in enumerate(bounds)
                )
                if blocked is not None:
                    f.write(f"boundpool   5 9 7 30 2 {blocked:.17g}\n")
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        table = proc.stdout.split("### Bound sharing", 1)[1].split("###", 1)[0]
        self.assertRegex(
            table, r"(?m)^\| stage1 \| 0 \| 2 \| 1\.2500% \| 2\.0000% \| 9 \| 6 \|$"
        )
        # Overhead lines alone, as a build before the whole exchange was
        # timed writes them: the cutoff and import share and no other cost.
        overhead = proc.stdout.split("### Exchange overhead", 1)[1].split("###", 1)[0]
        self.assertEqual(
            re.findall(r"(?m)^\| stage1 \| 0 \| (.+?) \|$", overhead),
            ["cutoff and import share | 3 | 0.0000% | 0.0000%"],
        )
        # Per instance, beside each race's integral, its bounds exported /
        # imported: none for air05 (no bound sharing) and for the HiGHS arm.
        per_instance = proc.stdout.split("### Primal integral per instance", 1)[1]
        self.assertRegex(
            per_instance, r"(?m)^\| 30n20b8 \| 0\.1000 \| 0\.4000 \(7/1\) \|$"
        )
        self.assertRegex(
            per_instance, r"(?m)^\| cbs-cta \| [0-9.]+ \| [0-9.]+ \(2/5\) \|$"
        )
        self.assertRegex(per_instance, r"(?m)^\| air05 \| [0-9.]+ \| [0-9.]+ \|$")

    def test_busy_threads(self) -> None:
        # Races: 95 CPU s over 50 s on 30n20b8 (worker 0 had 45 of its 50 s),
        # from a build without `racecpu`: 1.9 busy threads; on cbs-cta the
        # process's 300 s over 100 (its workers' threads had 180, worker 1
        # 80 of 100; the rest an engine pool's): 3.0.  Lowest shares 90% and
        # 80%.  The killed race has no lines.
        for inst, rows, whole in (
            ("30n20b8", [(45, 50), (50, 50)], None),
            ("cbs-cta", [(100, 100), (80, 100)], 300),
        ):
            with open(
                os.path.join(self.tree, "stage1", "seed0", f"{inst}.log"), "a"
            ) as f:
                f.writelines(
                    f"cpu         {w} {c:.17g} {wall:.17g}\n"
                    for w, (c, wall) in enumerate(rows)
                )
                if whole is not None:
                    f.write(f"racecpu     {whole:.17g}\n")
        # HiGHS: CPU over wall as `run` records it, 30 of 20 s and 12 of
        # 10 s on two instances: 1.5 and 1.2 busy threads.
        for inst, cpu, wall in (("30n20b8", 30, 20), ("air05", 12, 10)):
            path = os.path.join(self.tree, "_harness", "cpu", "all", "seed0")
            os.makedirs(path, exist_ok=True)
            with open(os.path.join(path, f"{inst}.txt"), "w") as f:
                f.write(f"cpu {cpu} {wall}\n")
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        table = proc.stdout.split("### Busy threads", 1)[1].split("###", 1)[0]
        # Declared without a manifest: the rule at the default 8 workers.
        self.assertRegex(
            table, r"(?m)^\| all \| 0 \| 10 \| 2 \| 1\.35 \| 1\.20 \| - \|$"
        )
        self.assertRegex(
            table,
            r"(?m)^\| stage1 \| 0 \| 10 \| 2 \| 2\.45 \| 1\.90 "
            r"\| 85\.0% median, 80\.0% min \|$",
        )

    def test_unmeasured_highs_runs_are_flagged(self) -> None:
        # In a tree `run` made, a HiGHS log without its CPU record is named,
        # not silently dropped.
        os.makedirs(os.path.join(self.tree, "_harness"))
        with open(os.path.join(self.tree, "_harness", "manifest.json"), "w") as f:
            json.dump({"arms": {}}, f)
        path = os.path.join(self.tree, "_harness", "cpu", "all", "seed0")
        os.makedirs(path)
        with open(os.path.join(path, "air05.txt"), "w") as f:
            f.write("cpu 12 10\n")
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        busy = proc.stdout.split("### Busy threads", 1)[1].split("###", 1)[0]
        self.assertRegex(
            busy, r"(?m)^\| all \| 0 \| 10 \| 1 \| 1\.20 \| 1\.20 \| - \|$"
        )
        self.assertIn(
            "HiGHS runs with a log but no CPU record, left out above: all seed 0: "
            f"{len(RACE_RUNS) - 1}",
            busy,
        )

    def test_no_overhead_lines_no_overhead_table(self) -> None:
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertNotIn("### Busy threads", proc.stdout)
        self.assertNotIn("### Exchange overhead", proc.stdout)
        self.assertNotIn("### Bound sharing", proc.stdout)

    def test_lns(self) -> None:
        # race_log alternates its incumbents between workers 0 and 1, so
        # 30n20b8's and cbs-cta's last is worker 1's: an LNS worker's on
        # cbs-cta, not on 30n20b8, whose LNS worker is 0.  air05 has no
        # incumbent; mik-250-20-75-4 has no lns lines (a race without LNS)
        # and is not counted.  30n20b8's 11th mutation was cut short by the
        # stop: tried, but not in the success rate.
        for inst, lns, rows in (
            ("30n20b8", 0, [("mutation", 11, 4, 5, 1), ("crossover", 2, 1, 1, 0)]),
            ("air05", 1, [("mutation", 6, 0, 6, 0), ("crossover", 0, 0, 0, 0)]),
            ("cbs-cta", 1, [("mutation", 4, 2, 2, 0), ("crossover", 3, 0, 3, 0)]),
        ):
            with open(
                os.path.join(self.tree, "stage1", "seed0", f"{inst}.log"), "a"
            ) as f:
                f.writelines(
                    f"lns         {lns} {op} {t} {i} {n} {lim}\n"
                    for op, t, i, n, lim in rows
                )
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        table = proc.stdout.split("### LNS", 1)[1].split("###", 1)[0]
        self.assertRegex(
            table,
            r"(?m)^\| stage1 \| 0 \| 3 \| 21 \| 6 \| 30\.0% \| 5 \| 1 \| 20\.0% "
            r"\| 0 \| 0 \| - \| 0 \| 0 \| - \| 1/3 \|$",
        )

    def test_no_lns_lines_no_lns_table(self) -> None:
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertNotIn("### LNS", proc.stdout)

    def test_another_reference_arm(self) -> None:
        proc = self.report("--reference", "stage1")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        rows = arm_rows(proc.stdout)
        self.assertEqual(rows["all"][5:7], ["1", "1"])
        self.assertEqual(rows["stage1"][5:7], ["-", "-"])


# ── solve traces ─────────────────────────────────────────────────────────────


class SolveTrace(unittest.TestCase):
    """bench/solve_trace.py on hand-made logs, through its command line."""

    def test_a_finished_run(self) -> None:
        log = live_log([(10, 604), (50, 302)], "optimal", 60)
        log = log.replace("dual bound  -inf", "dual bound  302")
        # A value the log gives as `-` is `na`, an unknown node count the last
        # known one, and the end takes the last row's.
        self.assertEqual(
            convert(self, log),
            "* solvetrace file model.trc: ID = mip-concurrent Instance = model\n"
            "* fields are lineNum, seriesID, node, seconds, bestFound, bestBound\n"
            "1, S, 0, 0, na, na\n"
            "2, T, 0, 1.000, na, na\n"
            "3, I, 0, 10.000, 604, na\n"
            "4, T, 0, 11.000, 604, -100000.0\n"
            "5, I, 1, 50.000, 302, -100000.0\n"
            "6, T, 1, 51.000, 302, -100000.0\n"
            "7, E, 1, 60.000, 302, 302\n"
            "* solvetrace file closed\n",
        )

    def test_an_older_builds_log(self) -> None:
        log = race_log([(10, 604), (50, 302)], "time limit", 100.25)
        self.assertEqual(
            trace_records(self, convert(self, log)),
            [
                ["S", "0", "0", "na", "na"],
                ["I", "0", "10.000", "604", "na"],
                ["I", "0", "50.000", "302", "na"],
                ["E", "0", "100.250", "302", "na"],
            ],
        )

    def test_a_run_that_found_nothing(self) -> None:
        for log in (live_log, race_log):
            recs = trace_records(self, convert(self, log([], "time limit", 100)))
            self.assertEqual(recs[-1], ["E", "0", "100.000", "na", "na"])
            self.assertEqual({r[3] for r in recs}, {"na"})

    def test_a_killed_run(self) -> None:
        # Cut within the second incumbent's row, as the file ends or with a
        # runner's words after it: the row is no record, and there is no end.
        log = live_log([(10, 604), (50, 302)], "optimal", 60)
        cut = log[: log.index(" local mip")]
        for text in (cut, f"{cut}\n--- runner ---\nTIMEOUT: process killed\n"):
            recs = trace_records(self, convert(self, text))
            self.assertEqual([r[0] for r in recs], ["S", "T", "I", "T"])
        # Cut within the result's time: 6 s is not when the run ended.
        cut = log[: log.index("\ntime  ") + len("\ntime        6")]
        for text in (cut, f"{cut}\n--- runner ---\nTIMEOUT: process killed\n"):
            recs = trace_records(self, convert(self, text))
            self.assertEqual([r[0] for r in recs], ["S", "T", "I", "T", "I", "T"])

    def test_a_maximization(self) -> None:
        log = live_log([(5, -1.5), (20, 7.25)], "optimal", 30)
        log = log.replace("minimize", "maximize")
        log = log.replace("dual bound  -inf", "dual bound  7.25")
        recs = trace_records(self, convert(self, log), maximize=True)
        self.assertEqual([r[3] for r in recs if r[0] == "I"], ["-1.5", "7.25"])
        self.assertEqual(recs[-1], ["E", "1", "30.000", "7.25", "7.25"])
        # Nothing found: the objective is -inf and the bound inf.
        log = live_log([], "time limit", 100).replace("bound  -inf", "bound  inf")
        log = log.replace("objective   inf", "objective   -inf")
        recs = trace_records(self, convert(self, log), maximize=True)
        self.assertEqual(recs[-1], ["E", "0", "100.000", "na", "na"])

    def test_a_log_of_something_else(self) -> None:
        # Only the start, and a word about it: a run killed before its first
        # row looks the same.
        with self.assertWarns(UserWarning):
            recs = trace_records(self, convert(self, "Running HiGHS 1.16.1\n"))
        self.assertEqual(recs, [["S", "0", "0", "na", "na"]])


def convert(case: unittest.TestCase, log: str) -> str:
    """The trace bench/solve_trace.py writes of `log`, what it says on stderr
    as a warning."""
    with tempfile.TemporaryDirectory() as tmp:
        paths = [os.path.join(tmp, name) for name in ("model.log", "model.trc")]
        with open(paths[0], "w") as f:
            f.write(log)
        script = os.path.join(HERE, "solve_trace.py")
        proc = subprocess.run(
            [sys.executable, script, *paths],
            capture_output=True,
            text=True,
            check=False,
        )
        case.assertEqual(proc.returncode, 0, proc.stderr)
        if proc.stderr:
            warnings.warn(proc.stderr, stacklevel=2)
        with open(paths[1]) as f:
            return f.read()


def trace_records(
    case: unittest.TestCase, text: str, maximize: bool = False
) -> list[list[str]]:
    """The records of the solve trace `text` without their line numbers, once
    the format holds: the comments, the fields, the series in order, monotone
    times and incumbents that improve."""
    lines = text.splitlines()
    case.assertRegex(lines[0], r"^\* solvetrace file \S+\.trc: ID = \S+ Instance = ")
    case.assertTrue(lines[1].startswith("* fields are lineNum, seriesID, node, "))
    case.assertEqual(lines[-1], "* solvetrace file closed")
    number = r"(?:na|-?\d\S*)"
    for i, line in enumerate(lines[2:-1], 1):
        case.assertRegex(
            line, rf"^{i}, [SITE], \d+, \d+(\.\d+)?, {number}, {number}$", text
        )
    recs = [line.split(", ")[1:] for line in lines[2:-1]]
    case.assertRegex("".join(r[0] for r in recs), r"^S[IT]*E?$")
    times = [float(r[2]) for r in recs]
    case.assertEqual(times, sorted(times))
    # No record's solution is worse than the one before it, and each `I`'s is
    # better.
    sense = -1.0 if maximize else 1.0
    best = math.inf
    for series, _, _, found, _ in recs:
        key = math.inf if found == "na" else sense * float(found)
        if series == "I":
            case.assertLess(key, best)
        else:
            case.assertLessEqual(key, best + 1e-9 * max(1.0, abs(key)))
        best = min(best, key)
    return recs


# ── paired comparisons ───────────────────────────────────────────────────────
#
# Race logs over three seeds, each one incumbent at z* at time t: p = 2 on
# [0, t), 0 after, so a run's primal integral is 2t / T.  `stage4-aa` repeats
# `stage4` log for log (the A/A control); `stage3` is worse on every instance
# and has only seeds 0 and 1, so stage4/stage3 pairs on those two and is
# flagged for unequal seeds.
PAIRED_TIMES = {
    # instance: stage4's t per seed 0, 1, 2; stage3's t factor
    "30n20b8": ((5, 10, 20), 2.0),
    "air05": ((1, 2, 4), 3.0),
    "neos-911970": ((10, 10, 10), 2.5),
    "p200x1188c": ((25, 5, 15), 2.0),
}
SHIFT = 0.001
# t_{3, 0.975}: every paired fixture here has four instances.
T975_3 = 3.182446305284263


def log_ratio(a: list[float], b: list[float]) -> float:
    """Per instance: log of the shifted ratio of the two arms' seed SGMs."""
    return math.log(sgm(a, SHIFT) + SHIFT) - math.log(sgm(b, SHIFT) + SHIFT)


def t_interval(diffs: list[float]) -> tuple[float, float, float]:
    """exp(mean), exp(mean -+ t se): the harness's paired ratio and interval."""
    n = len(diffs)
    assert n == 4, "T975_3 is the quantile at four instances"
    mean = sum(diffs) / n
    se = math.sqrt(sum((d - mean) ** 2 for d in diffs) / (n - 1)) / math.sqrt(n)
    return math.exp(mean), math.exp(mean - T975_3 * se), math.exp(mean + T975_3 * se)


def paired_rows(stdout: str) -> dict[str, list[str]]:
    """The paired table's cells after the pair, by pair, in table order."""
    table = stdout.split("### Paired comparisons", 1)[1].split("###", 1)[0]
    return {
        m.group(1): m.group(2).split(" | ")
        for m in re.finditer(r"^\| ([\w/ ()-]+?) \| (.*) \|$", table, re.MULTILINE)
        if m.group(1) != "pair"
    }


def cuopt_log(
    body: str,
    end: str = "Time limit reached. Stopping the solver...",
    scaling: str = "1",
) -> str:
    """A cuOpt 26.10.1 log's shape: the settings and the objective scaling,
    the solution and branch-and-bound lines given, then its closing lines."""
    return (
        "Setting parameter num_cpu_threads to 16\n"
        "Read file m.mps.gz in 0.09 seconds\n"
        f"Objective offset 0.000000 scaling_factor {scaling}\n"
        f"{body}"
        f"{end}\n"
        "Explored 42 nodes (1000 simplex iterations) in 600.01s.\n"
        "Best objective 9.000000e+01, best bound 8.000000e+01, gap 11.11%.\n"
    )


class CuoptScoring(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.ph = stages_py.import_harness(
            os.path.join(MH_SRC, "bench"), "parse_highs_log"
        )

    def parse(self, text: str):
        path = os.path.join(self.tmp.name, "cuopt.log")
        with open(path, "w") as f:
            f.write(text)
        return stages_py.parse_cuopt_log(self.ph, path)

    def test_incumbents_sorted_and_improving(self) -> None:
        # Every kind of solution line, a sub-MIP line logged late, a dive line
        # whose node counts come before its objective, and repeats that do
        # not improve.
        r = self.parse(
            cuopt_log(
                "New solution from early primal heuristics (CPUFJ). "
                "Objective +1.500000e+02. Time 1.556\n"
                "New solution from early primal heuristics (GPUFJ). "
                "Objective +1.400000e+02. Time 2.521\n"
                "New solution from primal heuristics. Objective +1.300000e+02. "
                "Gap -. Time 5.00\n"
                " |  Explored  | Unexplored |     Objective     |     Bound     "
                "| IntInf | Depth | Iter/Node |    Gap    |  Time  |\n"
                "H                              +1.200000e+02     +7.000000e+01"
                "                                  41.7%       10.13\n"
                "          659          583        +1.200000e+02     +7.100000e+01"
                "        35     171   1.9e+01        -         33.31\n"
                "S                              +9.500000e+01     +7.900000e+01"
                "                                   5.5%      340.29\n"
                "S                              +1.000000e+02     +7.800000e+01"
                "                                   5.5%      300.00\n"
                "D         1364          836    +1.100000e+02     +7.500000e+01"
                "         0      67   3.3e+02      28.6%      110.87\n"
                "D         1366          838    +1.100000e+02     +7.500000e+01"
                "         0      67   3.3e+02      28.6%      110.92\n"
                "New solution from primal heuristics. Objective +9.000000e+01. "
                "Time 600.10\n"
            )
        )
        got = [(i.time, i.objective, i.dual_bound) for i in r.incumbents]
        self.assertEqual(
            got,
            [
                (1.556, 150.0, -math.inf),
                (2.521, 140.0, -math.inf),
                (5.0, 130.0, -math.inf),
                (10.13, 120.0, 70.0),
                (110.87, 110.0, 75.0),
                (300.0, 100.0, 78.0),
                (340.29, 95.0, 79.0),
                (600.10, 90.0, -math.inf),
            ],
        )
        self.assertEqual(r.status, "Time limit reached")
        self.assertEqual((r.primal_bound, r.dual_bound), (90.0, 80.0))
        self.assertAlmostEqual(r.gap, 0.1111)
        self.assertEqual(r.solve_time, 600.01)

    def test_closing_lines(self) -> None:
        # Optimal within the gap tolerance is optimal; a run that found
        # nothing, or stopped without saying why, stopped at the limit.
        for end, status in (
            ("Optimal solution found.", "Optimal"),
            (
                "Optimal solution found within relative MIP gap tolerance (1.0e-04)",
                "Optimal",
            ),
            ("No feasible solution was found within the time limit.", TLR),
            ("", TLR),
        ):
            with self.subTest(end=end):
                self.assertEqual(self.parse(cuopt_log("", end)).status, status)
        r = self.parse(
            cuopt_log("", "No feasible solution was found within the time limit.")
        )
        self.assertEqual(r.incumbents, [])
        self.assertEqual(r.primal_bound, self.ph.SolveResult().primal_bound)

    def test_maximization_refused(self) -> None:
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            self.parse(cuopt_log("", scaling="-1.000000"))

    def test_import_and_report(self) -> None:
        # A run laid out as cuopt_cli and /usr/bin/time -v left it imports as
        # a tree's arm, with a CPU record report reads as its busy threads.
        run, tree = (os.path.join(self.tmp.name, d) for d in ("run", "tree"))
        os.makedirs(os.path.join(run, "inst", "seed0"))
        with open(os.path.join(run, "inst", "seed0", "cuopt.log"), "w") as f:
            f.write(
                cuopt_log(
                    "New solution from early primal heuristics (CPUFJ). "
                    "Objective +1.000000e+02. Time 1.000\n",
                    "Optimal solution found.",
                )
            )
        with open(os.path.join(run, "inst", "seed0", "time"), "w") as f:
            f.write(
                '\tCommand being timed: "cuopt_cli --time-limit 600 m.mps.gz"\n'
                "\tUser time (seconds): 100.50\n"
                "\tSystem time (seconds): 20.50\n"
                "\tElapsed (wall clock) time (h:mm:ss or m:ss): 1:00:30.25\n"
                "\tExit status: 0\n"
            )
        p = stages("import-cuopt", run, "--output", tree)
        self.assertEqual(p.returncode, 0, p.stderr)
        log = os.path.join(tree, "cuopt", "seed0", "inst.log")
        self.assertTrue(os.path.isfile(log))
        busy = stages_py.measure_busy(tree, "cuopt", "seed0", "inst")
        self.assertEqual(busy, (121.0 / 3630.25, None))
        # Never over a run already in the tree.
        p = stages("import-cuopt", run, "--output", tree)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("exists", p.stderr)
        self.assertEqual(stages_py.declared_gpu({}, "cuopt"), "GPU")
        # `run` has no runner for it.
        p = stages("run", "--dry-run", "--arms", "cuopt")
        self.assertEqual(p.returncode, 2)
        self.assertIn("invalid choice: 'cuopt'", p.stderr)

    # A run on two clocks: a solution before the version banner, two after it
    # and the solve time.
    BANNER = (
        "New solution from early primal heuristics (CPUFJ). "
        "Objective +1.500000e+02. Time 0.500\n"
        "cuOpt version: 26.10.1, git hash: 08234d62, host arch: x86_64\n"
        "New solution from early primal heuristics (CPUFJ). "
        "Objective +1.400000e+02. Time 0.250\n"
        "H                              +1.200000e+02     +7.000000e+01"
        "                                  41.7%       10.00\n"
    )

    def cuopt_run(self, logs: dict[str, str]) -> str:
        """A cuOpt run directory of one solve per instance, its processes each
        605 s long."""
        run = os.path.join(self.tmp.name, "run")
        for inst, text in logs.items():
            d = os.path.join(run, inst, "seed0")
            os.makedirs(d)
            with open(os.path.join(d, "cuopt.log"), "w") as f:
                f.write(text)
            with open(os.path.join(d, "time"), "w") as f:
                f.write(
                    "\tUser time (seconds): 100.50\n"
                    "\tSystem time (seconds): 20.50\n"
                    "\tElapsed (wall clock) time (h:mm:ss or m:ss): 10:05.00\n"
                )
        return run

    def import_cuopt(
        self, run: str, times: dict[str, tuple[float, float]] | None
    ) -> tuple[str, str]:
        """The tree the run was imported into, and what the import said, with
        each log's birth and last write recorded as `times` (None: no record)."""
        tree = os.path.join(self.tmp.name, "tree")
        record = []
        if times is not None:
            path = os.path.join(self.tmp.name, "log-times")
            with open(path, "w") as f:
                # `time`'s line is not the log's.
                f.writelines(
                    f"./tree/{inst}/seed0/cuopt.log birth={born:.10f} mtime={written:.10f}\n"
                    f"./tree/{inst}/seed0/time birth={born - 1:.10f} mtime={written + 1:.10f}\n"
                    for inst, (born, written) in times.items()
                )
            record = ["--log-times", path]
        p = stages("import-cuopt", run, "--output", tree, *record)
        self.assertEqual(p.returncode, 0, p.stderr)
        return tree, p.stdout

    def report(self, tree: str) -> str:
        p = stages(
            "report",
            "--output",
            tree,
            "--time-limit",
            "600",
            "--csv",
            os.path.join(tree, "runs.csv"),
            "--build-dir",
            BUILD,
        )
        self.assertEqual(p.returncode, 0, p.stderr)
        return p.stdout

    def test_offset_moves_the_solver_clock_alone(self) -> None:
        path = os.path.join(self.tmp.name, "cuopt.log")
        with open(path, "w") as f:
            f.write(cuopt_log(self.BANNER))

        def times(offset: float) -> list[tuple[float, float]]:
            r = stages_py.parse_cuopt_log(self.ph, path, offset)
            return [(i.time, i.objective) for i in r.incumbents] + [
                (round(r.solve_time, 2), r.primal_bound)
            ]

        # As printed, the solution before the banner comes after a better one;
        # on the common clock it came first.
        self.assertEqual(times(0), [(0.25, 140), (10, 120), (600.01, 120)])
        self.assertEqual(
            times(3.5), [(0.5, 150), (3.75, 140), (13.5, 120), (603.51, 120)]
        )

    def test_aligned_arm(self) -> None:
        # One run that found solutions, one that found none.
        tree, said = self.import_cuopt(
            self.cuopt_run(
                {
                    "found": cuopt_log(self.BANNER.replace("Time 0.500", "Time 0.200")),
                    "none": cuopt_log(
                        "cuOpt version: 26.10.1, git hash: 08234d62\n",
                        "No feasible solution was found within the time limit.",
                    ),
                }
            ),
            # The read took 0.09 s from the log's birth, and the solver clock
            # read 600.01 s at its last write.
            {"found": (1e9, 1e9 + 604), "none": (2e9, 2e9 + 602.5)},
        )
        self.assertIn("clock offsets: 2.40 to 3.90 s, median 3.15 s", said)
        offsets = {}
        for inst in ("found", "none"):
            with open(os.path.join(tree, "cuopt", "seed0", f"{inst}.offset")) as f:
                offsets[inst] = f.read()
        self.assertEqual(offsets, {"found": "offset 3.900\n", "none": "offset 2.400\n"})
        out = self.report(tree)
        self.assertNotIn("Late returns", out)

        def rows(name: str) -> list[dict[str, str]]:
            with open(os.path.join(tree, name)) as f:
                return list(csv.DictReader(f))

        # The two traces differ in the solver clock's times alone.
        printed, aligned = rows("traces.csv"), rows("traces-aligned.csv")
        untimed = [[r | {"time": ""} for r in t] for t in (printed, aligned)]
        self.assertEqual(*untimed)
        self.assertEqual(
            [round(float(r["time"]), 2) for r in printed],
            [0.2, 0.25, 10, 600.01, 600.01],
        )
        self.assertEqual(
            [round(float(r["time"]), 2) for r in aligned],
            [0.2, 4.15, 13.9, 603.91, 602.41],
        )
        # Both readings are rows of the per-run table, with one CPU record.
        runs = {(r["config"], r["instance"]): r for r in rows("runs.csv")}
        self.assertEqual(len(runs), 4)
        for inst in ("found", "none"):
            a, b = (runs[arm, inst] for arm in ("cuopt", "cuopt-aligned"))
            self.assertEqual(a["busy_threads"], b["busy_threads"])
            self.assertEqual(a["feasible"], b["feasible"])
            self.assertEqual(a["primal_bound"], b["primal_bound"])
        self.assertEqual(runs["cuopt-aligned", "found"]["t_first"], "0.2")
        self.assertEqual(runs["cuopt-aligned", "none"]["feasible"], "False")

    def test_import_without_usable_log_times(self) -> None:
        # One run's times are its own, the other's are not: no run gets an
        # offset, and the import says why.
        log = cuopt_log(self.BANNER)
        own = (1e9, 1e9 + 604)
        for name, times, why in (
            ("no record", None, "no --log-times"),
            ("a run missing", {"a": own}, "no birth and last write of b/seed0's log"),
            # A copy that kept the last write, and one that did not.
            ("copied", {"a": own, "b": (2e9, 1e9 + 604)}, "b/seed0's log are not"),
            ("rewritten", {"a": own, "b": (2e9, 2e9)}, "b/seed0's log are not"),
            # Written to after its process, of 605 s, had ended.
            ("touched", {"a": own, "b": (1e9, 1e9 + 606)}, "b/seed0's log are not"),
        ):
            with self.subTest(name):
                tree, said = self.import_cuopt(
                    self.cuopt_run({"a": log, "b": log}), times
                )
                self.assertIn("no clock offsets recorded", said)
                self.assertIn(why, said)
                self.assertEqual(
                    sorted(os.listdir(os.path.join(tree, "cuopt", "seed0"))),
                    ["a.log", "b.log"],
                )
                if times is None:
                    # The report is the as-printed one alone.
                    self.assertNotIn("cuopt-aligned", self.report(tree))
                    self.assertFalse(
                        os.path.exists(os.path.join(tree, "traces-aligned.csv"))
                    )
                for d in ("run", "tree"):
                    shutil.rmtree(os.path.join(self.tmp.name, d))

    def test_log_without_a_banner_gives_no_offset(self) -> None:
        _, said = self.import_cuopt(
            self.cuopt_run({"a": cuopt_log("")}), {"a": (1e9, 1e9 + 604)}
        )
        self.assertIn("lacks its read time, version banner or solve time", said)


class PairedScoring(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.tree = self.tmp.name
        self.pi: dict[str, dict[str, list[float]]] = {}
        for inst, (times, factor) in PAIRED_TIMES.items():
            self.write("stage4", inst, times)
            self.write("stage4-aa", inst, times)
            self.write("stage3", inst, [t * factor for t in times[:2]])

    def write(self, arm: str, inst: str, times, log=race_log) -> None:
        """One run per seed, its incumbent at z* at time t."""
        self.pi.setdefault(arm, {})[inst] = [2 * t / T for t in times]
        status = "Time limit reached" if log is highs_log else "time limit"
        for seed, t in enumerate(times):
            path = os.path.join(self.tree, arm, f"seed{seed}")
            os.makedirs(path, exist_ok=True)
            with open(os.path.join(path, f"{inst}.log"), "w") as f:
                f.write(log([(t, Z_STAR[inst])], status, T))

    def report(self, *extra: str) -> subprocess.CompletedProcess[str]:
        return stages(
            "report",
            "--output",
            self.tree,
            "--time-limit",
            f"{T:g}",
            "--csv",
            os.path.join(self.tree, "runs.csv"),
            "--build-dir",
            BUILD,
            *extra,
        )

    def test_paired_intervals_and_the_aa_control(self) -> None:
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        rows = paired_rows(proc.stdout)
        # The default pairs the tree has, in COMPARISONS order.
        self.assertEqual(list(rows), ["stage4/stage3", "stage4/stage4-aa (A/A)"])

        # stage4 against stage3 on the two seeds both ran: every log-ratio
        # negative, the harness's t interval below 1.
        diffs = [
            log_ratio(self.pi["stage4"][i][:2], self.pi["stage3"][i])
            for i in PAIRED_TIMES
        ]
        ratio, lo, hi = t_interval(diffs)
        self.assertLess(hi, 1.0)
        # Both keep 10 threads busy: no label.
        n, seeds, r, ci, _p, med, counts, _sign_p, verdict = rows["stage4/stage3"]
        self.assertEqual((n, seeds, counts), ("4", "2", "4/0/0"))
        self.assertEqual(r, f"{ratio:.3f}")
        self.assertEqual(ci, f"[{lo:.3f}, {hi:.3f}]")
        self.assertEqual(med, f"{math.exp(statistics.median(diffs)):.3f}")
        # stage3 has no seed 2: decided, and flagged.
        self.assertEqual(verdict, "better, unequal seeds")

        # The A/A control: identical runs, so no difference at all.
        self.assertEqual(
            " | ".join(rows["stage4/stage4-aa (A/A)"]),
            "4 | 3 | 1.000 | [1.000, 1.000] | 1.000 | 1.000 | 0/4/0 | 1.000 | undecided",
        )

        # Per instance, the log-ratio of each pair.
        table = proc.stdout.split("### Paired log-ratio per instance", 1)[1]
        for inst, d in zip(PAIRED_TIMES, diffs):
            self.assertRegex(table, rf"(?m)^\| {inst} \| {d:+.3f} \| \+0\.000 \|$")

    def test_bound_counts_sum_over_seeds(self) -> None:
        # air05 under stage4 ends 3, 1 and 2 above z* at seeds 0, 1, 2: the
        # integral is the harness's seed-median run's, seed 2's.  The bound
        # counts sum over the seeds that shared bounds, 0 and 2 (seed 1's log
        # has no boundpool line): 1 + 21 exported, 0 + 2 imported.
        z = Z_STAR["air05"]
        for seed, above in enumerate((3, 1, 2)):
            with open(
                os.path.join(self.tree, "stage4", f"seed{seed}", "air05.log"), "w"
            ) as f:
                f.write(race_log([(1.0, z + above)], "time limit", T))
                if seed != 1:
                    f.write(f"bounds      0 {10 * seed + 1} {seed} 0 0.001 0.002\n")
                    f.write("boundpool   5 9 7 30 2 0.001\n")
        proc = self.report()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        per_instance = proc.stdout.split("### Primal integral per instance", 1)[1]
        pi = (2 * 1.0 + round(2 / z, 6) * (T - 1.0)) / T
        self.assertRegex(
            per_instance,
            rf"(?m)^\| air05 \| [0-9.]+ \| {pi:.4f} \(22/2\) \| [0-9.]+ \|$",
        )

    def test_mixed_signs_are_undecided(self) -> None:
        # One seed each.  Integrals 2t / T with t (stage2, stage1) = (10, 5),
        # (4, 8), (5, 10), (20, 10): log-ratios about +log 2, -log 2,
        # -log 2, +log 2, mean 0.000925, sd 0.7946, se 0.3973, so
        # exp(mean -+ 3.1824 se) = [0.282, 3.546], p = 0.998; median ratio
        # exp((-0.68696 + 0.68818) / 2) = 1.001; 2 better, 2 worse, sign p 1.
        for inst, (t2, t1) in zip(
            PAIRED_TIMES, ((10, 5), (4, 8), (5, 10), (20, 10)), strict=True
        ):
            self.write("stage2", inst, [t2])
            self.write("stage1", inst, [t1])
        proc = self.report("--pairs", "stage2/stage1")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(
            " | ".join(paired_rows(proc.stdout)["stage2/stage1"]),
            "4 | 1 | 1.001 | [0.282, 3.546] | 0.998 | 1.001 | 2/0/2 | 1.000 | undecided",
        )

    def test_named_pairs_with_a_highs_arm(self) -> None:
        # `all`, a HiGHS arm, takes twice stage4's time at every seed.
        for inst, (times, _) in PAIRED_TIMES.items():
            self.write("all", inst, [2 * t for t in times], log=highs_log)
        proc = self.report("--pairs", "stage4/stage4-aa", "stage4/all")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        rows = paired_rows(proc.stdout)
        # In the order named, not COMPARISONS'.
        self.assertEqual(list(rows), ["stage4/stage4-aa (A/A)", "stage4/all"])
        diffs = [
            log_ratio(self.pi["stage4"][i], self.pi["all"][i]) for i in PAIRED_TIMES
        ]
        ratio, lo, hi = t_interval(diffs)
        row = rows["stage4/all"]
        self.assertEqual(row[:4], ["4", "3", f"{ratio:.3f}", f"[{lo:.3f}, {hi:.3f}]"])
        # Unlabelled: the race and `all` both keep 10 threads busy (#116).
        self.assertEqual((row[6], row[8]), ("4/0/0", "better"))

    def test_gpu_pairs_are_labelled(self) -> None:
        # stage4 ran on a GPU, stage3 (a CUDA build too) saw none: labelled.
        # The A/A twin saw the same device, and an `all` record from before
        # #145 names none: neither labelled.
        for inst, (times, _) in PAIRED_TIMES.items():
            self.write("all", inst, [2 * t for t in times], log=highs_log)

        def race(gpu: str | None) -> dict:
            return {
                "sha256": "0" * 64,
                "binary": "race",
                "busy_threads": 10,
                "root_lp_threads": 0,
                "cuda": True,
                "gpu": gpu,
            }

        arms = {a: race("RTX 3060") for a in ("stage4", "stage4-aa")}
        arms["stage3"] = race(None)
        arms["all"] = {
            "sha256": "1" * 64,
            "mip_heuristics": "a" * 40,
            "busy_threads": 10,
            "heuristic_threads": 0,
            "cuda": True,
        }
        os.makedirs(os.path.join(self.tree, "_harness"))
        with open(os.path.join(self.tree, "_harness", "manifest.json"), "w") as f:
            json.dump({"arms": arms}, f)
        proc = self.report("--pairs", "stage4/stage3", "stage4/stage4-aa", "stage4/all")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        rows = paired_rows(proc.stdout)
        self.assertEqual(rows["stage4/stage3"][8], "better, unequal seeds, GPU/CPU")
        self.assertEqual(rows["stage4/stage4-aa (A/A)"][8], "undecided")
        self.assertEqual(rows["stage4/all"][8], "better")
        binaries = proc.stdout.split("### Binaries", 1)[1]
        self.assertRegex(
            binaries, r"(?m)^\| stage4 \| 0{12} \| race \| 10 \| RTX 3060 \|$"
        )
        self.assertRegex(binaries, r"(?m)^\| stage3 \| 0{12} \| race \| 10 \| - \|$")
        self.assertRegex(
            binaries, r"(?m)^\| all \| 1{12} \| mip-heuristics a{12} \| 10 \| \? \|$"
        )
        # Today's `all` record names the device it saw and counts its two
        # long-lived threads (#145): against a race that saw none, both
        # labels.
        arms["all"] |= {"busy_threads": 12, "gpu": "RTX 3060"}
        with open(os.path.join(self.tree, "_harness", "manifest.json"), "w") as f:
            json.dump({"arms": arms}, f)
        proc = self.report("--pairs", "stage3/all")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        verdict = paired_rows(proc.stdout)["stage3/all"][8]
        self.assertTrue(verdict.endswith(", busy threads 10/12, CPU/GPU"), verdict)
        binaries = proc.stdout.split("### Binaries", 1)[1]
        self.assertRegex(
            binaries,
            r"(?m)^\| all \| 1{12} \| mip-heuristics a{12} \| 12 \| RTX 3060 \|$",
        )

    def test_too_few_instances(self) -> None:
        only = os.path.join(self.tree, "one.txt")
        with open(only, "w") as f:
            f.write("air05\n")
        proc = self.report("--instances", only)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        rows = paired_rows(proc.stdout)
        self.assertEqual(rows["stage4/stage3"], ["1", *["-"] * 7, "too few instances"])
        self.assertNotIn("### Paired log-ratio per instance", proc.stdout)

    def test_named_pairs(self) -> None:
        proc = self.report("--pairs", "stage3/stage4")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        row = paired_rows(proc.stdout)["stage3/stage4"]
        self.assertEqual((row[6], row[8]), ("0/0/4", "worse, unequal seeds"))

    def test_refused_pairs(self) -> None:
        proc = self.report("--pairs", "stage4/all")
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("--pairs names all, not among the report's arms", proc.stderr)
        proc = self.report("--pairs", "stage4")
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("is not A/B", proc.stderr)


# ── list selection ───────────────────────────────────────────────────────────


def candidate(name: str, **fields) -> dict:
    """A row as select_instances builds it: feasible and open at 60 s in both
    arms, of no property, unless `fields` says otherwise."""
    row = {
        "name": name,
        "cols": 1000,
        "rows": 1000,
        "binaries": 1000,
        "general": 0,
        "continuous": 0,
        "group": "–",
        "t1_all": 1.0,
        "t1_van": 1.0,
        "gap10_all": 0.5,
        "gap10_van": 0.5,
        "gap60_all": 0.1,
        "gap60_van": 0.1,
        "killed": False,
        "optimal": False,
        "gnz": 0,
        "bigm": 0,
    }
    row.update(fields)
    return row


class Selection(unittest.TestCase):
    """The feature, tuning and final lists' rule (bench/select_instances.py) on
    hand-made rows; the committed lists are its output on the real data."""

    def setUp(self) -> None:
        sys.path.insert(0, HERE)
        self.addCleanup(sys.path.remove, HERE)
        import select_instances

        self.si = select_instances

    def picks(self, rows: list[dict], which: int = 0) -> list[tuple[str, str]]:
        picks, unscreened = self.si.choose(rows, which)
        self.assertEqual(unscreened, [])
        return [(r["name"], prop) for r, prop in picks]

    def test_late_first_incumbents_rank_by_time_one_per_group(self) -> None:
        rows = [
            candidate("a", t1_all=30.0, t1_van=20.0, group="g"),
            candidate("b", t1_all=40.0, t1_van=12.0, group="g"),
            candidate("c", t1_all=15.0, t1_van=11.0),
            candidate("d", t1_all=50.0, t1_van=20.0),  # beyond 45 s
            candidate("e", t1_all=30.0, t1_van=9.0),  # not late in one arm
            candidate("f", t1_all=30.0, t1_van=30.0, gap60_all=None),  # infeasible
            candidate(
                "g", t1_all=30.0, t1_van=30.0, gap60_all=0, gap60_van=0
            ),  # closed
        ]
        # b, then a is of b's group, so c; the tuning list takes two as well.
        self.assertEqual(
            self.picks(rows), [("b", "first incumbent"), ("c", "first incumbent")]
        )

    def test_properties_in_order_and_an_instance_once(self) -> None:
        rows = [
            candidate("big", cols=200000, gnz=5, general=5),
            candidate("gen", gnz=9, general=9),
            candidate("m", continuous=500, bigm=10),
            candidate("m2", continuous=50, bigm=999),  # under 10% continuous
            candidate("tt", group="timetabling", gap60_all=0.0, gap60_van=0.9),
            candidate("tt2", group="coursetimetabling", gap60_all=0.1, gap60_van=0.2),
            candidate("col", group="chromaticindex", gap60_all=0, gap60_van=0),
        ]
        self.assertEqual(
            self.picks(rows),
            [
                ("gen", "general integers"),
                ("big", "general integers"),
                ("m", "big-M"),
                ("tt", "timetabling"),
                ("col", "colouring"),
            ],
        )

    def test_held_groups_are_left_out(self) -> None:
        # The tuning list shares no group with the lists it is held out
        # from: neither colouring candidate's group is free, and the
        # timetabling one of a held group gives way to the next.
        rows = [
            candidate("c1", group="chromaticindex"),
            candidate("t1", group="coursetimetabling", gap60_van=0.9),
            candidate("t2", group="timetabling"),
        ]
        picks, _ = self.si.choose(
            rows, 1, frozenset({"chromaticindex", "coursetimetabling"})
        )
        self.assertEqual([(r["name"], p) for r, p in picks], [("t2", "timetabling")])

    def test_final_draw_in_salted_hash_order(self) -> None:
        # The SHA-256 of salt and name orders the draw; the common filter, a
        # held group and a group already drawn skip a row; group "–" is no
        # group; the draw stops at FINAL_DRAWN.
        import hashlib

        def rank(name: str) -> str:
            return hashlib.sha256(f"{self.si.FINAL_SALT} {name}".encode()).hexdigest()

        def drawn(rows: list[dict]) -> list[str]:
            return [r["name"] for r in self.si.draw(rows, frozenset({"h"}))]

        rows = [candidate(f"i{k}") for k in range(5)]
        rows += [
            candidate("killed", killed=True),
            candidate("infeasible", gap60_van=None),
            candidate("held", group="h"),
            candidate("x1", group="x"),
            candidate("x2", group="x"),
        ]
        first = min(["x1", "x2"], key=rank)
        self.assertEqual(
            drawn(rows), sorted([f"i{k}" for k in range(5)] + [first], key=rank)
        )
        self.assertEqual(self.si.FINAL_DRAWN, 30)
        many = [f"i{k}" for k in range(40)]
        self.assertEqual(
            drawn([candidate(n) for n in many]), sorted(many, key=rank)[:30]
        )

    def test_scan_reads_marker_integers_as_highs_does(self) -> None:
        # Between MARKERs, y has no bound entry: binary, as HiGHS reads it,
        # so its row with the continuous x is big-M (1000 against 1).  z is
        # named by LO 2: a general integer with a nonzero lower bound.
        mps = "\n".join(
            [
                "NAME t",
                "ROWS",
                " N obj",
                " L r1",
                " L r2",
                "COLUMNS",
                " x obj 1 r1 1",
                " M1 'MARKER' 'INTORG'",
                " y r1 -1000",
                " z r2 1",
                " M2 'MARKER' 'INTEND'",
                "RHS",
                " rhs r2 10",
                "BOUNDS",
                " LO bnd z 2",
                "ENDATA",
                "",
            ]
        )
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "t.mps.gz")
            with gzip.open(path, "wt") as f:
                f.write(mps)
            self.assertEqual(self.si.scan(path), {"gnz": 1, "bigm": 1})

    def test_bounds_entries_as_highs_reads_them(self) -> None:
        def col() -> list:
            return [True, 0.0, math.inf, True, False, False]

        # A negative UP leaves the lower bound at 0.
        c = col()
        self.si.bound(c, "UP", -3.0)
        self.assertEqual(c[1:3], [0.0, -3.0])
        # The first bound set wins: a second LO is ignored, and so is a
        # whole FX that repeats the lower bound.
        c = col()
        for kind, value in (("LO", 2.0), ("LO", 5.0), ("FX", 7.0), ("UP", 9.0)):
            self.si.bound(c, kind, value)
        self.assertEqual(c[1:3], [2.0, 9.0])
        self.assertFalse(c[3])
        # BV keeps the binary default; MI and PL set infinite bounds.
        c = col()
        self.si.bound(c, "BV", 0.0)
        self.assertEqual(c[:4], [True, 0.0, 1.0, True])
        c = col()
        self.si.bound(c, "MI", 0.0)
        self.assertEqual(c[1], -math.inf)

    def test_scan_reads_bounds_without_a_set_name(self) -> None:
        # `LO z 2` names its column second, without a bound set; y's second
        # UP is a duplicate HiGHS ignores, so y stays [0, 1], binary, and its
        # row with the continuous x is big-M.
        mps = "\n".join(
            [
                "NAME t",
                "ROWS",
                " N obj",
                " L r1",
                " L r2",
                "COLUMNS",
                " x obj 1 r1 1",
                " M1 'MARKER' 'INTORG'",
                " y r1 -1000",
                " z r2 1",
                " M2 'MARKER' 'INTEND'",
                "BOUNDS",
                " LO z 2",
                " UP bnd y 1",
                " UP bnd y 5",
                "ENDATA",
                "",
            ]
        )
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "t.mps.gz")
            with gzip.open(path, "wt") as f:
                f.write(mps)
            self.assertEqual(self.si.scan(path), {"gnz": 1, "bigm": 1})

    def test_proofs_follow_the_screen_in_rank_order(self) -> None:
        def proof(name: str, gap10: float | None) -> dict:
            return candidate(
                name,
                optimal=True,
                gap60_all=0,
                gap60_van=0,
                gap10_all=gap10,
                gap10_van=0.0,
            )

        rows = [proof("p1", None), proof("p2", 0.5), proof("p3", 0.2), proof("p4", 0.1)]
        screen = {"p1": 30.0, "p2": 10.0, "p3": None, "p4": 44.0}
        original = self.si.SCREEN
        self.si.SCREEN = screen
        self.addCleanup(setattr, self.si, "SCREEN", original)
        # p2 proves too fast and p3 not at all.
        self.assertEqual(
            self.picks(rows), [("p1", "proven <= 60 s"), ("p4", "proven <= 60 s")]
        )
        # An unscreened candidate stops the rank: nothing below it is taken.
        del screen["p3"]
        picks, unscreened = self.si.choose(rows, 0)
        self.assertEqual([r["name"] for r, _ in picks], ["p1"])
        self.assertEqual(unscreened, ["p3"])


# ── end to end ───────────────────────────────────────────────────────────────


def usable_vanilla() -> bool:
    if not os.access(VANILLA, os.X_OK):
        return False
    banner = subprocess.run([VANILLA], capture_output=True, text=True, check=False)
    return (
        f"Running HiGHS {HIGHS_VERSION}" in banner.stdout
        and "patch active" not in banner.stdout
    )


class RaceEndToEnd(StagesCase):
    """The race arms on two bundled models at a 5 s limit; no vanilla needed."""

    arms = RACE_ARMS

    def test_race_arms_on_bundled_models(self) -> None:
        out = os.path.join(self.dir, "out")
        proc = self.stages_run("--workers", "2", time_limit="5")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("0/2 instances pending", proc.stdout)
        logs = [
            os.path.join(out, arm, "seed0", f"{name}.log")
            for arm in RACE_ARMS
            for name in ("flugpl", "egout")
        ]
        for log in logs:
            with open(log) as f:
                text = f.read()
            self.assertRegex(text, r"(?m)^status      optimal ", log)
            self.assertTrue(stages_py.race_incumbents(text), log)
            self.assertNotRegex(text, r"(?m)^incumbent ", log)
            self.assertRegex(text, r"(?m)^cpu         \d+ \S+ \S+$", log)
            self.assertRegex(text, r"(?m)^racecpu     \S+$", log)
            # As a solve trace: a start, its rows and an end, proved.
            recs = trace_records(self, convert(self, text))
            found = [float(r[3]) for r in recs if r[0] == "I"]
            self.assertEqual(found, [z for _, z, _ in stages_py.race_incumbents(text)])
            self.assertEqual(recs[-1][0], "E")
            z, bound = map(float, recs[-1][3:])
            self.assertAlmostEqual(z, bound, delta=1e-4 * abs(z))
        mtimes = [os.path.getmtime(p) for p in logs]

        # A rerun launches nothing.
        proc = self.stages_run("--workers", "2")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("0/2 instances pending, arms", proc.stdout)
        self.assertEqual([os.path.getmtime(p) for p in logs], mtimes)

        proc = stages("report", "--output", out, "--reference", "stage1")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        rows = arm_rows(proc.stdout)
        self.assertEqual(list(rows), list(RACE_ARMS))
        for arm in RACE_ARMS:
            # Feasible and proven on both; neither model is a MIPFEAS
            # instance, so neither has a reference to find.
            self.assertEqual(rows[arm][1:4], ["2", "0", "2"], arm)
        with open(os.path.join(out, "runs.csv")) as f:
            runs = list(csv.DictReader(f))
        self.assertEqual(len(runs), 2 * len(RACE_ARMS))
        flugpl = [r for r in runs if r["instance"] == "flugpl"]
        # The optimum, up to rounding: the race reports the objective of the
        # winning worker's solution, recomputed in its own arithmetic, so it
        # can sit an ulp or so from 1201500 depending on which worker won.
        for r in flugpl:
            self.assertAlmostEqual(
                float(r["primal_bound"]), 1201500.0, delta=1e-9 * 1201500.0
            )
        self.assertEqual(len(flugpl), len(RACE_ARMS))
        # Each arm's binary, short hash and the commit it was built at.
        with open(os.path.join(out, "_harness", "manifest.json")) as f:
            record = json.load(f)["arms"]["stage1"]
        binaries = proc.stdout.split("### Binaries", 1)[1]
        self.assertIn(
            f"| stage1 | {record['sha256'][:12]} | "
            f"mip-concurrent {record['mip_concurrent']['commit'][:12]}",
            binaries,
        )

        # Busy threads: --workers 2 plus LocalMIP and FJ, the ablations
        # without them two fewer; measured on both instances.
        busy = proc.stdout.split("### Busy threads", 1)[1].split("###", 1)[0]
        self.assertRegex(busy, r"(?m)^\| stage1 \| 0 \| 4 \| 2 \| ")
        self.assertRegex(busy, r"(?m)^\| stage1-noheur \| 0 \| 2 \| 2 \| ")
        self.assertIn("### Hardware", proc.stdout)
        self.assertIn("- pinning: none", proc.stdout)

        # An arm the tree does not have is refused, not a traceback.
        proc = stages("report", "--output", out, "--arms", "stage1", "all")
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("no runs of all in", proc.stderr)
        self.assertNotIn("Traceback", proc.stderr)

    def test_a_race_killed_after_its_first_row_scores_it(self) -> None:
        # A model two seats find a solution of within a second and do not
        # solve in many, so the kill finds the race running.
        name = "issue-3166"
        model = os.path.join(INSTANCES, f"{name}.mps")
        out = os.path.join(self.dir, "killed")
        with open(out, "w") as f:
            race = subprocess.Popen(
                [RACE, model, "--threads", "2", "--time-limit", "60"], stdout=f
            )
        self.addCleanup(race.wait)
        self.addCleanup(race.kill)

        def printed() -> str:
            with open(out) as f:
                return f.read()

        self.assertTrue(wait_for(lambda: stages_py.race_incumbents(printed())))
        race.send_signal(signal.SIGKILL)
        self.assertEqual(race.wait(), -signal.SIGKILL)
        text = printed()
        self.assertNotRegex(text, r"(?m)^status ")

        # Recorded as the driver records a race it kills, then scored.
        tree = os.path.join(self.dir, "out")
        rb = stages_py.import_harness(os.path.join(MH_SRC, "bench"), "run_benchmark")
        log = os.path.join(tree, "stage1", "seed0", f"{name}.log")
        os.makedirs(os.path.dirname(log))
        rb.record_partial(log, f"$ {RACE} {model}\n{text}", 60)
        runs = os.path.join(tree, "runs.csv")
        proc = stages(
            *("report", "--output", tree, "--time-limit", "60"),
            *("--build-dir", BUILD, "--csv", runs),
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        with open(runs) as f:
            (row,) = csv.DictReader(f)
        self.assertEqual((row["killed"], row["feasible"]), ("True", "True"))
        # Every row it printed, read here column by column, and no end.
        rows = [
            ln.split() for ln in text.splitlines() if re.match(r"[A-Za-z*] +\d", ln)
        ]
        self.assertEqual(
            traces(tree)["stage1", name],
            [("incumbent", float(r[1]), float(r[2])) for r in rows],
        )


@unittest.skipUnless(
    usable_vanilla(), f"no unpatched HiGHS {HIGHS_VERSION} at {VANILLA}"
)
class EndToEnd(StagesCase):
    """Every arm on two bundled models at a 5 s limit, as a smoke run does."""

    arms = (*HARNESS_ARMS, *RACE_ARMS)

    def test_every_arm_on_bundled_models(self) -> None:
        out = os.path.join(self.dir, "out")
        proc = self.stages_run(
            "--jobs", "2", "--workers", "2", vanilla=VANILLA, time_limit="5"
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("0/2 instances pending", proc.stdout)
        for arm in HARNESS_ARMS:
            with open(os.path.join(out, arm, "seed0", "flugpl.log")) as f:
                # --workers 2, + 2, in HiGHS v1.16's `Thread count` line.
                self.assertIn("across 4 threads.", f.read())

        proc = stages("report", "--output", out)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        rows = arm_rows(proc.stdout)
        self.assertEqual(list(rows), ["vanilla", "all", *RACE_ARMS])
        for arm, cells in rows.items():
            self.assertEqual(cells[1], "2", arm)
        # Each searches on its 4 threads (#116), and a CUDA build's `all` that
        # sees a device two long-lived ones beside them (#145); measured on
        # both instances from their process CPU.
        with open(os.path.join(out, "_harness", "manifest.json")) as f:
            gpu = json.load(f)["arms"]["all"]["gpu"]
        busy = proc.stdout.split("### Busy threads", 1)[1].split("###", 1)[0]
        for arm, declared in (("all", "6" if gpu else "4"), ("vanilla", "4")):
            self.assertRegex(
                busy,
                rf"(?m)^\| {arm} \| 0 \| {declared} \| 2 \| [\d.]+ \| [\d.]+ \| - \|$",
            )
        with open(os.path.join(out, "runs.csv")) as f:
            self.assertEqual(
                len(list(csv.DictReader(f))), 2 * (len(HARNESS_ARMS) + len(RACE_ARMS))
            )


if __name__ == "__main__":
    unittest.main()
