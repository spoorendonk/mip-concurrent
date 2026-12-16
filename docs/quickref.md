# Quick reference

## Terminal

```bash
# macOS (arm64) first: Apple clang from the Xcode Command Line Tools, then (coreutils for nproc):
brew install cmake ccache coreutils
# Ubuntu 24.04 first, x86-64 and arm64 alike (its default GCC 13 is too old), also for the pip install:
sudo apt install g++-14 make cmake ccache git python3-dev
export CC=gcc-14 CXX=g++-14

# Build the command-line solver (fetches mip-heuristics and HiGHS; a C++23 compiler, GCC 14+ if GCC, and CMake 3.25+).
git clone https://github.com/spoorendonk/mip-concurrent && cd mip-concurrent
# GPU (Linux, NVIDIA GPU, CUDA 13 toolkit) only: export CUDA_HOME=/usr/local/cuda first,
# and configure builds mip-heuristics' GPU heuristics in, saying so ("CUDA: on");
# -DMIP_CONCURRENT_CUDA=OFF builds without them, =ON with them unchecked (no version or GPU test).
# On arm64 Linux (an NVIDIA DGX Spark, say) build with -DMIP_CONCURRENT_CUDA=OFF: the CPU build
# is the tested one there, the CUDA build is not.
cmake -B build -DCMAKE_BUILD_TYPE=Release -DMIP_CONCURRENT_BUILD_TESTS=OFF
cmake --build build -j"$(nproc)"

# Install the Python module instead (compiles HiGHS).
pip install git+https://github.com/spoorendonk/mip-concurrent

# Race a model (.mps, .lp, gzipped too) on 10 threads for at most 60 s.
./build/mip-concurrent model.mps --threads 10 --time-limit 60

# Every option and its default.
./build/mip-concurrent --help

# Write each worker's HiGHS log.
./build/mip-concurrent model.mps --log-dir logs

# Write the reported solution, and each incumbent to a file of its own.
./build/mip-concurrent model.mps --solution-file model.sol --solution-dir sols

# A portfolio of your own: [seat] sections of HiGHS options.
./build/mip-concurrent model.mps --config portfolio.txt

# The paper's ablations: no solution exchange, no bound sharing, neither.
./build/mip-concurrent model.mps --no-solution-exchange
./build/mip-concurrent model.mps --no-bound-sharing
./build/mip-concurrent model.mps --no-exchange
```

## Python

```python
import mip_concurrent

# The executable's options as keywords, its defaults when left out.
result = mip_concurrent.solve(
    "model.mps", time_limit=60, threads=10, lns_time_limit=3, no_heuristics=True
)
print(result.status, result.reason, result.objective, result.dual_bound, result.gap)
print(result.winner_seat, len(result.solution))
for row in result.workers:
    print(row.worker, row.seat, row.status, row.primal_bound, row.dual_bound)
# Each new best objective in order; on_incumbent=print hears them as they come.
for entry in result.trace:
    print(entry.time, entry.objective, entry.worker, entry.source)

# A highspy Highs object's model (pip install highspy), raced by
# mip-concurrent's own HiGHS: written to a temporary MPS file at 17
# significant digits, the object left as it was, the solution handed back.
import highspy

h = highspy.Highs()
h.readModel("model.mps")  # or build it with highspy's modelling calls
result = mip_concurrent.solve(h, time_limit=60, threads=10)
if result.solution:
    n = len(result.solution)
    h.setSolution(n, range(n), result.solution)
```

## C++

```cpp
#include "highs_api.h"  // target mip_concurrent::mip_concurrent

mip_concurrent::Options options;  // the executable's defaults
options.threads = 10;
options.time_limit_s = 60.0;
const auto result = mip_concurrent::solve(highs, options);  // a Highs or a HighsModel
if (result) {
    std::cout << mip_concurrent::to_string(result->status) << ' ' << result->objective << '\n';
}
```

The library, its CMake setup and the HiGHS it brings: [C++ reference](cpp.md).

## Output and exit codes

- stdout: while the race runs, a header and a table with a row per new best solution (its time, objective, dual bound, gap, nodes and finder) or after 10 s without one; then a line per worker, `status`, `objective`, `dual bound`, `gap`, `winner` and per-worker statistics (every line's fields: [the race's log](https://github.com/spoorendonk/mip-concurrent/blob/main/bench/README.md#the-races-log)).
- Exit status 0 when a HiGHS worker ended without an error, 1 when every one failed or the model or config could not be used, 2 for a usage error; in Python, `ValueError` and `RuntimeError`.

[Options](options.md) · [C++ reference](cpp.md) · [Python reference](autoapi/mip_concurrent/index) · [llms.txt](https://spoorendonk.dk/mip-concurrent/llms.txt) / [llms-full.txt](https://spoorendonk.dk/mip-concurrent/llms-full.txt)
