# mip-concurrent

Concurrent MIP solving: diversified MIP solvers race one model, exchange solutions and variable bounds through shared pools with no coordinator thread, and dedicated heuristic workers (local search, large neighbourhood search) keep improving the shared solutions.

The design follows *Race, Exchange, Improve: Finding high-quality MIP solutions quickly* (Mexi & Rehfeldt, [arXiv:2609.05954](https://arxiv.org/abs/2609.05954)). The branch-and-bound engine is [HiGHS](https://github.com/ERGO-Code/HiGHS) with the heuristics of [mip-heuristics](https://github.com/Spoorendonk/mip-heuristics) compiled in.

Status: scaffolding. The build stages are tracked as epics in the issue tracker.

## Build

Requires CMake 3.25+ and a C++23 compiler (GCC 13+ or Clang 17+).

```bash
python3 -m venv .venv
.venv/bin/pip install clang-format==22.1.8 clang-tidy==22.1.8 ruff==0.16.3
cmake -B build -DCMAKE_BUILD_TYPE=Release -DMIP_CONCURRENT_REQUIRE_LINT=ON
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```
