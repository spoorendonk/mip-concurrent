# Testing

How the C++ tests are written and run, and which extra runs a concurrency change needs. Read it before you add or change a test in `tests/`, chase a flaky or slow one, or change shared state or how the race stops. The Python suite is in `dev/python.md`, the benchmark harness's own tests in `dev/benchmarks.md`.

## Running the tests

While iterating, build `--target mip_concurrent_tests` and run `build/mip_concurrent_tests "[tag]"`: the default target also builds the Python wheel, a second compile of HiGHS, and the installed C++ consumer. `ctest --test-dir build -LE lint --output-on-failure -j"$(nproc)"` runs everything but the lint gates.

## Writing a test

- Catch2 v3 in `tests/`, `TEST_CASE("name", "[tag]")`. Instances come from HiGHS's `check/instances/` in the fetched tree, through `kInstancesPath`; never commit instance files.
- Heuristic tests bound work by effort and a fixed seed, never by wall clock. Check a solution against the `HighsLp` itself, never against the view the heuristic searched.
- Concurrency code is tested for its mechanism (versions, visibility, ordering of publish and pull), not wall-clock outcomes. Those tests carry `[race]` and must pass under ThreadSanitizer (below).
- A fixture that solves with its own `Highs` calls `cpu_long_lived`, or a CUDA build makes it nondeterministic.
- **No absolute path in a compile command or a generated source shared by many TUs**: the push gate's worktree would miss ccache on all of them. Put a path in one TU's `COMPILE_DEFINITIONS`.

## Timing-dependent tests and the timeout

- **`[serial]` is reserved**, and the last resort for a timing-dependent test: `CMakeLists.txt` runs those cases alone, the rest in parallel. Prefer, in order: take the clock out of the fixture; assert the mechanism with a one-sided bound; only then tag it. **Never widen a constant** to stop a flake.
- **The 120 s per-case timeout is a hang guard**, and parallel load can slow a case about 6x. Keep a case to a few seconds alone, never repeat an identical solve within one, give a heavy instance its own; never raise the timeout.

## ThreadSanitizer

Run the `[race]` tests under it after any change to shared state; the push gate does not. It needs a build directory of its own, and `setarch -R`, without which TSan's runtime aborts on recent kernels.

```bash
cmake -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DMIP_CONCURRENT_TSAN=ON
cmake --build build-tsan -j"$(nproc)" --target mip_concurrent_tests
setarch "$(uname -m)" -R build-tsan/mip_concurrent_tests "[race]"
```

## Stress runs

**Stress-run before push** a change to how the race's stop reaches HiGHS, or a new HiGHS solve path under it (an LNS sub-solve): many short races at once on a bundled model (60 parallel `egout --threads 10 --time-limit 5`, three rounds), counting hangs and crashes. A stop landing mid-root only happens under load, and TSan does not find it. Turn what it finds into a timeless test (a log-line trigger, as the termination tests do).
