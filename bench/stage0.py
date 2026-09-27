#!/usr/bin/env python3
"""Stage 0: vanilla vs patched HiGHS, single-thread, on the MIPFEAS set.

A thin driver over mip-heuristics' benchmark harness, taken from the pinned
dependency (never copied into this repository):

    bench/stage0.py run      run both arms into a results tree (resumable)
    bench/stage0.py run --dry-run   print the harness commands, run nothing
    bench/stage0.py report   score a results tree

Before the first solve `run` checks both binaries, the MIPLIB directory and
the instance list with the harness's own probes, then stages the patched
binary and the harness at the pinned commit into `<output>/_harness/`.
`pre-push` runs `rm -rf build`, and a campaign that ran the binary and the
scripts out of `build/` would lose both mid-run; the staged copy also pins
which binary a tree was measured with, and a resume refuses a build at another
pin or another vanilla binary.

The harness runs its jobs serially.  Parallelism is one harness process per
instance, `--jobs` at a time, into one results tree: every run writes only
`<config>/seed<N>/<instance>.{log,opts}`, so processes on different instances
never touch the same file.  Both arms of an instance run back to back in the
same process, so a wall-time budget never leaves an instance half-paired.
See bench/stage0/README.md.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import contextlib
import csv
import fcntl
import hashlib
import importlib
import io
import json
import os
import platform
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import threading
import time
from datetime import datetime, timezone
from types import ModuleType

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_OUTPUT = os.path.join(REPO, "bench", "results", "stage0")
DEFAULT_VANILLA = "/usr/local/bin/highs"
DEFAULT_LOCK = "/tmp/bench.lock"
# Harness config names: `vanilla` is the unpatched binary, `all` sets no
# option on the patched one and so runs its shipped defaults.
CONFIGS = ("all", "vanilla")
# What `run` stages from the pinned mip-heuristics tree: the harness, and the
# HiGHS tag file `run_benchmark.py` checks the vanilla binary's version against.
HARNESS_PATHS = ("bench", "cmake/FetchHiGHS.cmake")
PIN_RE = re.compile(
    r"FetchContent_Declare\(\s*mip_heuristics\b[^)]*?GIT_TAG\s+([0-9a-f]{40})\b"
)


def die(msg: str) -> None:
    sys.exit(f"stage0: {msg}")


def sha256(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def pinned_sha() -> str:
    with open(os.path.join(REPO, "CMakeLists.txt")) as f:
        m = PIN_RE.search(f.read())
    if not m:
        die("no 40-character GIT_TAG for mip_heuristics in CMakeLists.txt")
    return m.group(1)


def git(*args: str) -> str:
    return subprocess.run(
        ["git", *args], check=True, capture_output=True, text=True
    ).stdout.strip()


def build_inputs(build_dir: str, pin: str) -> tuple[str, str]:
    """The fetched mip-heuristics tree and the patched binary of a configured build."""
    src = os.path.join(build_dir, "_deps", "mip_heuristics-src")
    binary = os.path.join(build_dir, "bin", "highs")
    if not os.path.isdir(build_dir):
        die(f"no configured build at {build_dir}; run: cmake -B build ...")
    if not os.path.isdir(src):
        die(
            f"no fetched mip-heuristics source at {src}; "
            "configure the build first: cmake -B build ..."
        )
    head = subprocess.run(
        ["git", "-C", src, "rev-parse", "HEAD"],
        capture_output=True,
        text=True,
        check=False,
    ).stdout.strip()
    if head != pin:
        die(
            f"mip-heuristics source at {src} is at {head or 'no commit'}, "
            f"CMakeLists.txt pins {pin}; reconfigure and rebuild"
        )
    if not os.access(binary, os.X_OK):
        die(f"no patched binary at {binary}; build first: cmake --build build")
    return src, binary


def import_harness(bench: str, module: str) -> ModuleType:
    """A module of the pinned harness, imported from where it lies."""
    sys.path.insert(0, bench)
    return importlib.import_module(module)


def machine() -> dict[str, object]:
    model = ""
    with contextlib.suppress(OSError), open("/proc/cpuinfo") as f:
        model = next(
            (ln.split(":", 1)[1].strip() for ln in f if ln.startswith("model name")), ""
        )
    return {"host": platform.node(), "cpu": model, "hw_threads": os.cpu_count()}


def manifest_path(output: str) -> str:
    return os.path.join(output, "_harness", "manifest.json")


def read_manifest(output: str) -> dict | None:
    if not os.path.exists(manifest_path(output)):
        return None
    with open(manifest_path(output)) as f:
        return json.load(f)


def write_manifest(output: str, manifest: dict) -> None:
    tmp = manifest_path(output) + ".tmp"
    with open(tmp, "w") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")
    os.replace(tmp, manifest_path(output))


def check_resume(
    manifest: dict, pin: str, patched: str, vanilla: str, time_limit: float
) -> None:
    """Refuse a resume that would mix measurements in one tree.

    What decides a run's numbers must match: the pinned harness and heuristics,
    both binaries byte for byte, and the time limit.  What only selects or
    schedules work is recorded per invocation and may change: seeds (adding
    seeds is how a campaign grows), the instance list, the MIPLIB directory,
    --jobs and the checkout state.
    """
    mismatches = [
        f"{key}: tree has {manifest[key]!r}, this run has {value!r}"
        for key, value in (
            ("mip_heuristics", pin),
            ("patched_sha256", sha256(patched)),
            ("vanilla_sha256", sha256(vanilla)),
            ("time_limit", time_limit),
        )
        if manifest[key] != value
    ]
    if mismatches:
        die(
            "refusing to resume into a tree measured differently:\n  "
            + "\n  ".join(mismatches)
        )


def checkout_state() -> dict[str, object]:
    dirty = git("-C", REPO, "status", "--porcelain", "--untracked-files=no")
    return {"commit": git("-C", REPO, "rev-parse", "HEAD"), "dirty": bool(dirty)}


def stage(harness: str, src: str, binary: str, pin: str, vanilla: str, tl: float):
    """Copy the binary and the harness at `pin` into `harness`; manifest last."""
    # `filter=` below arrived in 3.12 and was backported to 3.10.12 / 3.11.4.
    if not hasattr(tarfile, "data_filter"):
        die(f"Python {platform.python_version()} lacks tarfile filters; need 3.10.12+")
    os.makedirs(harness, exist_ok=True)
    shutil.copy2(binary, os.path.join(harness, "highs"))
    archive = subprocess.run(
        ["git", "-C", src, "archive", "--format=tar", pin, *HARNESS_PATHS],
        check=True,
        capture_output=True,
    ).stdout
    with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
        tar.extractall(os.path.join(harness, "mip-heuristics"), filter="data")
    manifest = {
        "created": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "mip_concurrent": checkout_state(),
        "mip_heuristics": pin,
        "patched_sha256": sha256(binary),
        "vanilla": vanilla,
        "vanilla_sha256": sha256(vanilla),
        "configs": list(CONFIGS),
        "time_limit": tl,
        "threads": 1,
        "machine": machine(),
        "invocations": [],
    }
    write_manifest(os.path.dirname(harness), manifest)


def load_instances(path: str) -> list[str]:
    """The harness's list format: one name per line, `#` starts a comment."""
    with open(path) as f:
        return [n for n in (ln.split("#", 1)[0].strip() for ln in f) if n]


def pending(output: str, name: str, seeds: list[int]) -> bool:
    """Whether any (arm, seed) of `name` lacks a non-empty log: the harness's resume rule."""
    logs = (
        os.path.join(output, c, f"seed{s}", f"{name}.log")
        for c in CONFIGS
        for s in seeds
    )
    return not all(os.path.exists(p) and os.path.getsize(p) > 0 for p in logs)


def preflight(
    rb: ModuleType,
    patched: str,
    vanilla: str,
    data_dir: str | None,
    instances: list[str],
) -> str:
    """Refuse bad inputs before anything is staged, with the harness's own probes.

    The harness would refuse the binaries too, but only inside each instance's
    process, and it skips instances it cannot find with a warning.  Returns
    the MIPLIB directory, resolved the way the harness resolves it.
    """
    if not os.access(vanilla, os.X_OK):
        die(f"no vanilla binary at {vanilla}; set VANILLA_HIGHS or --vanilla")
    try:
        rb.check_binary(vanilla, flag="--vanilla-binary", expect_patched=False)
        rb.check_binary(patched, flag="--binary", expect_patched=True)
    except ValueError as exc:
        die(str(exc))
    data_dir = os.path.abspath(rb.resolve_data_dir(data_dir))
    if not os.path.isdir(data_dir):
        die(
            f"no MIPLIB directory at {data_dir}; set MIPLIB_DIR or --data-dir "
            "(mip-heuristics' bench/download_miplib.sh fetches the collection)"
        )
    missing = [n for n in instances if rb.find_instance_file(n, data_dir) is None]
    if missing:
        die(
            f"{len(missing)} of {len(instances)} instances not found in {data_dir}: "
            + " ".join(missing[:5])
            + (" ..." if len(missing) > 5 else "")
        )
    return data_dir


@contextlib.contextmanager
def bench_lock(path: str | None):
    """Hold an exclusive flock for the whole run, so timed runs do not overlap.

    Yields the locked descriptor, which every harness process inherits: a
    flock belongs to the open file, so it stays held until the driver *and*
    every harness process it started have exited.  A driver killed with
    SIGKILL therefore cannot free the lock under running solves, and a rerun
    waits for the orphans instead of starting a second process on their
    instances.
    """
    if not path:
        yield None
        return
    with open(path, "a") as f:
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            print(
                f"stage0: waiting for {path} (another timed run holds it)", flush=True
            )
            fcntl.flock(f, fcntl.LOCK_EX)
        yield f.fileno()


def resolve_time_limit(args: argparse.Namespace, output: str) -> None:
    """An explicit --time-limit, else the tree's own, else the benchmark's 600 s."""
    if args.time_limit is None:
        manifest = read_manifest(output)
        args.time_limit = manifest["time_limit"] if manifest else 600.0


def cmd_run(args: argparse.Namespace, lock_fd: int | None = None) -> None:
    output = os.path.abspath(args.output)
    resolve_time_limit(args, output)
    harness = os.path.join(output, "_harness")
    staged_bench = os.path.join(harness, "mip-heuristics", "bench")
    staged_binary = os.path.join(harness, "highs")
    vanilla = os.path.abspath(args.vanilla)
    pin = pinned_sha()
    manifest = read_manifest(output)
    if manifest is not None:
        # A resume runs from the staged copies and needs no build.
        check_resume(manifest, pin, staged_binary, vanilla, args.time_limit)
        src, binary, bench = None, staged_binary, staged_bench
    else:
        src, binary = build_inputs(args.build_dir, pin)
        bench = os.path.join(src, "bench")
    instances = load_instances(
        args.instances or os.path.join(bench, "instances_mipfeas.txt")
    )
    rb = import_harness(bench, "run_benchmark")
    data_dir = preflight(rb, binary, vanilla, args.data_dir, instances)

    todo = [n for n in instances if pending(output, n, args.seeds)]
    runner_dir = os.path.join(harness, "runner")
    common = [
        sys.executable,
        os.path.join(staged_bench, "run_benchmark.py"),
        "--binary",
        staged_binary,
        "--vanilla-binary",
        vanilla,
        "--data-dir",
        data_dir,
        "--time-limit",
        f"{args.time_limit:g}",
        "--output",
        output,
        "--configs",
        *CONFIGS,
        "--seeds",
        *map(str, args.seeds),
        "--threads",
        "1",
        "--skip-existing",
        "--interleave",
    ]

    def command(name: str) -> list[str]:
        return [*common, "--instances", os.path.join(runner_dir, f"{name}.txt")]

    if args.dry_run:
        print("stage0 dry run: nothing is staged or solved")
        if manifest is None:
            print(f"stage  {binary} -> {staged_binary}")
            print(
                f"stage  mip-heuristics {pin} {' '.join(HARNESS_PATHS)} -> {harness}/mip-heuristics"
            )
        else:
            print(f"staged {harness} (mip-heuristics {manifest['mip_heuristics']})")
        print(f"jobs   {args.jobs} (one harness process per pending instance)")
        print(f"pending {len(todo)}/{len(instances)}")
        for name in todo:
            print("$ " + shlex.join(command(name)))
        return

    if manifest is None:
        stage(harness, src, binary, pin, vanilla, args.time_limit)
    manifest = read_manifest(output)
    instance_list = os.path.abspath(
        args.instances or os.path.join(staged_bench, "instances_mipfeas.txt")
    )
    manifest["invocations"].append(
        {
            "started": datetime.now(timezone.utc).isoformat(timespec="seconds"),
            "jobs": args.jobs,
            "seeds": args.seeds,
            "instances": {"path": instance_list, "sha256": sha256(instance_list)},
            "data_dir": data_dir,
            "mip_concurrent": checkout_state(),
        }
    )
    write_manifest(output, manifest)
    print(
        f"stage0: {len(todo)}/{len(instances)} instances pending, seeds {args.seeds}, "
        f"{args.time_limit:g} s, {args.jobs} jobs -> {output}",
        flush=True,
    )
    os.makedirs(runner_dir, exist_ok=True)
    deadline = (
        None if args.wall_time_budget is None else time.time() + args.wall_time_budget
    )
    progress = {"done": 0, "failed": 0}
    lock = threading.Lock()
    stop = threading.Event()

    def one(name: str) -> None:
        # The budget stops launching, as the harness's own does; an instance
        # already launched runs both arms to the end.
        if stop.is_set() or (deadline is not None and time.time() >= deadline):
            return
        cmd = command(name)
        with open(cmd[-1], "w") as lst:
            lst.write(name + "\n")
        with open(os.path.join(runner_dir, f"{name}.out"), "w") as out:
            rc = subprocess.run(
                cmd,
                stdout=out,
                stderr=subprocess.STDOUT,
                check=False,
                pass_fds=() if lock_fd is None else (lock_fd,),
            ).returncode
        with lock:
            progress["done"] += 1
            ok = rc == 0 and not pending(output, name, args.seeds)
            progress["failed"] += not ok
            print(
                f"[{progress['done']}/{len(todo)}] {name}: {'ok' if ok else 'FAILED'}"
                + ("" if ok else f" (see {runner_dir}/{name}.out and any .log.err)"),
                flush=True,
            )

    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        try:
            list(pool.map(one, todo))
        except KeyboardInterrupt:
            # The running solves got the SIGINT too; launch nothing more.
            stop.set()
            raise
    left = sum(pending(output, n, args.seeds) for n in instances)
    print(
        f"stage0: {left}/{len(instances)} instances pending"
        + ("; rerun the same command to resume" if left else "")
    )
    if progress["failed"]:
        sys.exit(1)


def harness_bench(output: str, build_dir: str) -> str:
    staged = os.path.join(output, "_harness", "mip-heuristics", "bench")
    if os.path.isdir(staged):
        return staged
    return os.path.join(build_inputs(build_dir, pinned_sha())[0], "bench")


def cmd_report(args: argparse.Namespace) -> None:
    """The harness's own summary, then the Stage 0 table and a per-run CSV."""
    output = os.path.abspath(args.output)
    resolve_time_limit(args, output)
    bench = harness_bench(output, args.build_dir)
    selection = ["--instances", args.instances] if args.instances else []
    subprocess.run(
        [
            sys.executable,
            os.path.join(bench, "analyze_results.py"),
            output,
            "--configs",
            *CONFIGS,
            "--time-limit",
            f"{args.time_limit:g}",
            "--summary",
            *selection,
        ],
        check=True,
    )
    # The pinned harness's parser, reference objectives, seed aggregation and
    # win count, so these columns cannot drift from its own.
    ar = import_harness(bench, "analyze_results")
    grace = import_harness(bench, "parse_highs_log").MIPFEAS_LIMIT_GRACE_S

    tl = args.time_limit
    configs = list(CONFIGS)
    results = ar.load_results(output, configs)
    if args.instances:
        results, _ = ar.filter_results(
            results, ar.read_instance_list(args.instances), None
        )
    instances = ar.get_common_instances(results, configs)
    z = ar.parse_mipfeas_z(os.path.join(bench, "mipfeas_optimal_objective.csv"))
    agg = ar.aggregate_results(results, configs)
    wins = ar.count_wins(agg, configs, instances)

    def metrics(r, ref: float | None) -> dict[str, object]:
        # Counted at `tl`, so a tree run at a longer limit scores as if cut
        # there.  "opt. found" is the paper's "reference objective reached":
        # zero benchmark penalty at the limit, i.e. z* within the script's
        # six-decimal rounding.  "opt. proven" is HiGHS closing its gap.
        t1 = r.time_to_first_feasible
        # A run without a clean finish counts at the limit: a killed run has
        # no Solving report, so the parser leaves its solve_time at 0.
        finished = r.status not in ("", "Time limit reached") and not r.killed
        return {
            "feasible": t1 is not None and t1 < tl + grace,
            "t_first": t1,
            "primal_bound": r.primal_bound,
            "reference": ref,
            "primal_integral": round(r.mipfeas_integral(tl, ref), 6),
            "opt_found": r.mipfeas_gap_at(tl, ref) == 0.0,
            "opt_proven": r.status == "Optimal" and r.solve_time <= tl,
            "solve_time": min(r.solve_time, tl) if finished else tl,
            "status": r.status,
            "killed": r.killed,
        }

    print(f"\n## Stage 0 ({len(instances)} instances, {tl:g} s, seed-median run)\n")
    print(
        "| arm | PI SGM | feasible | opt. found | opt. proven | time SGM [s] | wins |"
    )
    print("|---|---|---|---|---|---|---|")
    for c in configs:
        ms = [metrics(agg[c][i], z.get(i)) for i in instances]
        pi = ar.shifted_geomean([m["primal_integral"] for m in ms], ar.MIPFEAS_SHIFT)
        t = ar.shifted_geomean([m["solve_time"] for m in ms], 1.0)
        counts = [
            sum(bool(m[k]) for m in ms) for k in ("feasible", "opt_found", "opt_proven")
        ]
        print(
            f"| {c} | {pi:.4f} | {' | '.join(map(str, counts))} | {t:.1f} | {wins[c]} |"
        )
    print(
        "\nPI SGM shift 0.001, time SGM shift 1 s; wins: strictly better final objective."
    )

    # The machine-readable per-run table lands in the tree only when the tree
    # is one `run` made; any other tree (e.g. mip-heuristics' own) needs --csv.
    csv_path = args.csv
    if csv_path is None and read_manifest(output) is not None:
        csv_path = os.path.join(output, "stage0_runs.csv")
    if csv_path is None:
        print("per-run table: not written (not a stage0 tree; pass --csv PATH)")
        return
    with open(csv_path, "w", newline="") as f:
        w = None
        for c in configs:
            for seed, runs in sorted(results.get(c, {}).items()):
                for i in instances:
                    if i not in runs:
                        continue
                    row = {"config": c, "seed": seed, "instance": i}
                    row |= metrics(runs[i], z.get(i))
                    if w is None:
                        w = csv.DictWriter(f, fieldnames=list(row))
                        w.writeheader()
                    w.writerow(row)
    print(f"per-run table: {csv_path}")


def main() -> None:
    # No bytecode, here or in the harness processes: the harness lies in the
    # staged tree or the fetched build tree, and a `__pycache__` there would
    # be a file that a resume or a report changed.
    sys.dont_write_bytecode = True
    os.environ["PYTHONDONTWRITEBYTECODE"] = "1"
    p = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    sub = p.add_subparsers(dest="cmd", required=True)
    for name in ("run", "report"):
        s = sub.add_parser(name)
        s.add_argument(
            "--output",
            default=DEFAULT_OUTPUT,
            help="results tree (default: %(default)s)",
        )
        s.add_argument(
            "--time-limit",
            type=float,
            help="seconds per solve (default: the tree's, else 600)",
        )
        s.add_argument(
            "--instances",
            help="instance list (default: the harness's instances_mipfeas.txt)",
        )
        s.add_argument(
            "--build-dir",
            default=os.path.join(REPO, "build"),
            help="configured build (default: %(default)s)",
        )
    run, report = sub.choices["run"], sub.choices["report"]
    run.add_argument("--seeds", type=int, nargs="+", default=[0], help="default: 0")
    run.add_argument(
        "--jobs",
        type=int,
        default=max(1, (os.cpu_count() or 4) // 4),
        help="instances in parallel, one thread each (default: a quarter of the hardware threads, %(default)s)",
    )
    run.add_argument(
        "--wall-time-budget",
        type=float,
        metavar="SECONDS",
        help="stop launching new instances after this",
    )
    run.add_argument(
        "--lock",
        default=os.environ.get("BENCH_LOCK", DEFAULT_LOCK),
        help="flock held for the whole run; '' for none (default: $BENCH_LOCK or %(default)s)",
    )
    run.add_argument(
        "--vanilla",
        default=os.environ.get("VANILLA_HIGHS", DEFAULT_VANILLA),
        help="unpatched HiGHS of the pinned tag (default: $VANILLA_HIGHS or %(default)s)",
    )
    run.add_argument(
        "--data-dir",
        help="MIPLIB directory (default: the harness's search: $MIPLIB_DIR, ~/data/miplib, /tmp/miplib)",
    )
    run.add_argument(
        "--dry-run",
        action="store_true",
        help="check the inputs and print the harness commands; stage and solve nothing",
    )
    report.add_argument(
        "--csv",
        help="per-run CSV (default: <output>/stage0_runs.csv for a stage0 tree)",
    )
    args = p.parse_args()
    if args.cmd == "run":
        # Taken before anything is read from the tree, so a run that waited
        # sees what the previous holder finished.
        with bench_lock(None if args.dry_run else args.lock) as lock_fd:
            cmd_run(args, lock_fd)
    else:
        cmd_report(args)


if __name__ == "__main__":
    main()
