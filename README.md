# mip-concurrent

Concurrent MIP solving: diversified MIP solvers race one model, exchange solutions and variable bounds through shared pools with no coordinator thread, and dedicated heuristic workers (local search, large neighbourhood search) keep improving the shared solutions.

The design follows *Race, Exchange, Improve: Finding high-quality MIP solutions quickly* (Mexi & Rehfeldt, [arXiv:2609.05954](https://arxiv.org/abs/2609.05954)). The branch-and-bound engine is [HiGHS](https://github.com/ERGO-Code/HiGHS) with the heuristics of [mip-heuristics](https://github.com/Spoorendonk/mip-heuristics) compiled in.

Status: Stage 1 in progress. The driver races single-threaded HiGHS workers; solution exchange is not in yet. The build stages are tracked as epics in the issue tracker.

## Build

Requires CMake 3.25+ and a C++23 compiler (GCC 13+ or Clang 17+).

```bash
python3 -m venv .venv
.venv/bin/pip install clang-format==22.1.8 clang-tidy==22.1.8 ruff==0.16.3
cmake -B build -DCMAKE_BUILD_TYPE=Release -DMIP_CONCURRENT_REQUIRE_LINT=ON
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

The build fetches [mip-heuristics](https://github.com/Spoorendonk/mip-heuristics) at a pinned commit, which in turn fetches and patches HiGHS v1.15.1. The first configure clones both (plus Catch2), and the first build compiles all of HiGHS: about a minute and a half on 32 threads. Install [ccache](https://ccache.dev): the build uses it for every target, HiGHS's included, when it is on PATH (`-DMIP_CONCURRENT_CCACHE=OFF` turns it off for all of them), and a clean rebuild with a warm cache takes about 15 s. The cache hits only for the same absolute checkout path; for a second worktree or clone, set ccache's `base_dir` to a directory above both. The tests read HiGHS's bundled instances from the fetched tree.

To move to a newer mip-heuristics, replace the full commit SHA in the `GIT_TAG` of `FetchContent_Declare(mip_heuristics ...)` in `CMakeLists.txt` with a commit from its main, and rebuild from a clean tree.

## Usage

```
mip-concurrent <model> [--time-limit s] [--workers k] [--seed s] [--config file] [--log-dir dir]
```

Races `k` single-threaded HiGHS workers on the model (default: half the hardware threads), worker `i` seeded with `s + i`, until each finishes or the shared wall-clock limit passes, and prints each worker's status, primal and dual bound and run time. `--config` takes a HiGHS options file (`name = value` per line) applied to every worker; the driver sets `threads`, `parallel`, `random_seed`, `time_limit` and the logging options itself and refuses them there, as it refuses every option that makes HiGHS write a file. `--log-dir` gives each worker its own log file; without it the workers log nothing. The exit status is 0 when at least one worker ended without an error, 1 when every worker failed or the model or config could not be used, and 2 for a usage error.

## Benchmarks

`bench/stage0.py` runs and scores Stage 0's two arms, vanilla and patched HiGHS single-threaded, the way the MIPFEAS benchmark scores them. Its current use is a functionality check on eight quick MIPFEAS instances; the full 233-instance baseline is deferred to a later evaluation. It uses mip-heuristics' benchmark harness from the pinned dependency and needs Python 3.10.12 or later with nothing installed beyond the standard library. See [`bench/stage0/README.md`](bench/stage0/README.md) for the commands.
