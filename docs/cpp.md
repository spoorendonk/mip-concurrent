# C++ reference

The race is also a C++ library: `mip_concurrent::solve` races a HiGHS model
and returns what the race found. It runs the race the command line runs, with
the same options and defaults, so the [options page](options.md) describes
each one in full.

- **Header:** `#include "highs_api.h"`, which includes `api.h` (the options,
  the result and the callbacks, which name no HiGHS type).
- **Target:** `mip_concurrent::mip_concurrent`. It brings HiGHS
  (`highs::highs`) and C++23 with it.
- **Namespace:** `mip_concurrent`.

## Example

The program below reads a model file with HiGHS, races it on four threads,
prints each new incumbent as the race finds it, then prints the result.
mip-concurrent's own tests build it against the installed package and run it
on one of HiGHS's bundled models.

```{literalinclude} ../tests/consumer/solve_model.cpp
:language: cpp
```

Its `CMakeLists.txt`, for a mip-concurrent installed under a prefix on
`CMAKE_PREFIX_PATH`:

```cmake
cmake_minimum_required(VERSION 3.25)
project(solve_model LANGUAGES CXX)

find_package(mip_concurrent REQUIRED)

add_executable(solve_model solve_model.cpp)
target_link_libraries(solve_model PRIVATE mip_concurrent::mip_concurrent)
```

## Building against it

With a C++23 compiler (GCC 14 or later, if GCC) and CMake 3.25 or later, in
one of two ways.

**As an installed package.** Build and install mip-concurrent from a clone,
then point the program's configure at the prefix:

```bash
cmake -S mip-concurrent -B mip-concurrent/build -DCMAKE_BUILD_TYPE=Release \
      -DMIP_CONCURRENT_BUILD_TESTS=OFF -DMIP_CONCURRENT_INSTALL_GIT_HOOKS=OFF
cmake --build mip-concurrent/build -j"$(nproc)"
cmake --install mip-concurrent/build --prefix "$HOME/opt/mip-concurrent"
cmake -S my-program -B my-program/build -DCMAKE_PREFIX_PATH="$HOME/opt/mip-concurrent"
```

`MIP_CONCURRENT_INSTALL_GIT_HOOKS=OFF` leaves the clone's git hooks alone
(on, configure points them at the project's own). With `CUDA_HOME` exported
and a GPU present, configure builds mip-heuristics' GPU heuristics in: the
package then needs the CUDA toolkit wherever a program configures against it,
and your own `Highs` solves on a machine with a GPU default to its GPU
heuristics, which are not deterministic. `-DMIP_CONCURRENT_CUDA=OFF` builds a
CPU-only library. The prefix holds the two
libraries, the headers under `include/mip_concurrent`, the `mip_concurrent`
package, the HiGHS it was built with and the `mip-concurrent` executable; `find_package(mip_concurrent)` takes HiGHS from that prefix
alone, never from another HiGHS on the system.

**As a subproject.** The program's own build fetches and compiles
mip-concurrent at a release tag, which fetches its HiGHS itself, and defines
only its two library targets besides that HiGHS (no executable, tests or git
hooks):

```cmake
include(FetchContent)
FetchContent_Declare(mip_concurrent
    GIT_REPOSITORY https://github.com/spoorendonk/mip-concurrent.git
    GIT_TAG v0.1.0
    GIT_SHALLOW ON)
FetchContent_MakeAvailable(mip_concurrent)

target_link_libraries(solve_model PRIVATE mip_concurrent::mip_concurrent)
```

`-DFETCHCONTENT_SOURCE_DIR_MIP_CONCURRENT=/path/to/mip-concurrent` builds a
local clone instead of the tag, and
`add_subdirectory(/path/to/mip-concurrent mip_concurrent)` does the same
without FetchContent.

## The HiGHS that comes with it

The library is built on its own HiGHS: HiGHS with
[mip-heuristics](https://github.com/spoorendonk/mip-heuristics)' heuristics
and mip-concurrent's patch compiled in, which lets HiGHS read and write the
race's pools during its search. The target brings it as `highs::highs`.

- **Take HiGHS from mip-concurrent.** Declare no HiGHS of your own before
  it (no `find_package(highs)`, no HiGHS subproject): the program links one
  HiGHS, mip-concurrent's.
- **Your own `Highs` solves run that HiGHS too.** Its log banner names
  mip-concurrent's patch; a model solved with `Highs::run` outside the race is
  solved by the patched HiGHS.
- **The library stays quiet.** It writes nothing to standard output or
  error (the setup's warnings go to `Callbacks::on_log`, the HiGHS workers'
  logs only to `Options::log_dir`), installs no signal handler and pins no
  CPU. The race runs on threads of its own, `Options::threads` of them (two
  more while the side root LP race runs), and `solve` returns once every one
  has joined.

## Entry points

Both are declared in `highs_api.h`.

```cpp
std::expected<Result, std::string> solve(const HighsModel& model,
                                         const Options& options = {},
                                         std::stop_token stop = {},
                                         const Callbacks& callbacks = {});

std::expected<Result, std::string> solve(const Highs& highs,
                                         const Options& options = {},
                                         std::stop_token stop = {},
                                         const Callbacks& callbacks = {});
```

`solve` races the model until a worker proves it optimal, infeasible or
unbounded, the race's gaps are met, its time limit passes, or `stop` is
requested.

- **`solve(const HighsModel&)`** races that model.
- **`solve(const Highs&)`** races the object's current model
  (`Highs::getModel`) and leaves the object as it was: no option, model,
  solution or log of it changes, and the race's workers are HiGHS instances
  of their own. They read the model in place while the race runs, so do not
  change or run the object from another thread until `solve` returns.
- **The error** means nothing ran. It is one of: options the command line
  would refuse, the message naming the flag (`Options::bound_import_any`
  without bound sharing names `--bound-import-any`); a model HiGHS
  refuses, or one with a quadratic objective or no integer variables; an
  unusable `config_path` or `log_dir`; no HiGHS seat among the threads; a stop
  requested before the race started.
- **A race whose every HiGHS worker failed** is a result, with
  `RaceStatus::kError`, not an error.

### The stop token

`stop` is a `std::stop_token`, from a `std::stop_source` the caller keeps.
`request_stop()` on it, from any thread, ends the race: the workers stop at
their next check, `solve` returns the best solution found so far, and the
status is `kInterrupted`, unless a proof, the time limit or every MIP
worker's error came first.

```cpp
std::stop_source source;  // kept where another thread can reach it
// ... which calls source.request_stop() to end the race early.
auto result = mip_concurrent::solve(highs, options, source.get_token());
```

### Callbacks

`Callbacks` holds two `std::function`s; either may be left empty. The
`Callbacks` object must outlive the call.

| Member | Called with | On which thread |
|---|---|---|
| `on_incumbent` | `const Incumbent&`, each entry of the incumbent trace as it is recorded, so in the trace's order and exactly its entries | The thread that found it: a worker's, or for the last entry the caller's |
| `on_log` | `std::string_view`, each warning of the race's setup (threads the memory guard drops, more threads than physical cores, a flag that changes nothing), one line without its newline | The caller's |

`on_incumbent` runs under the race's locks, so:

- keep it quick: a worker that improves on the race's best waits for it;
- make it thread-safe: calls come from several threads, never two at once,
  but whatever it touches outside the race may be in use elsewhere;
- do not throw: an exception ends the process through `std::terminate`.

Left empty, `on_log` drops the warnings: the race writes nothing.

## `Options`

A default-constructed `Options` runs the race `mip-concurrent <model>` runs.
Each field matches one flag; the [options page](options.md) says what each
does.

| Field | Flag | Default |
|---|---|---|
| `time_limit_s` | `--time-limit` | infinity (none) |
| `threads` | `--threads` | 0 (the physical cores) |
| `seat_threads` | `--seat-threads` | 1 |
| `memory_limit_mb` | `--memory-limit` | unset (the memory available at the start) |
| `seed` | `--seed` | 0 |
| `config_path` | `--config` | empty (the built-in portfolio) |
| `log_dir` | `--log-dir` | empty (no logs) |
| `gaps.relative` | `--mip-rel-gap` | 1e-4 |
| `gaps.absolute` | `--mip-abs-gap` | 1e-6 |
| `no_heuristics` | `--no-heuristics` | false |
| `early_fj` | `--early-fj` | false |
| `solution_exchange` | `--no-solution-exchange` sets false | true |
| `bound_sharing` | `--no-bound-sharing` sets `kOff`, `--integer-bounds-only` `kIntegers` | `BoundSharing::kAll` |
| `dual_confinement` | `--confine-dual-reductions` sets `kAll` | `DualConfinement::kStrong` |
| `dual_worker_exports` | `--dual-worker-import-only` sets false | true |
| `bound_import_any` | `--bound-import-any` | false |
| `import_tries` | `--import-tries` | 0 (every pooled solution that beats the incumbent) |
| `permute_rows` | `--no-permute-rows` sets false | true |
| `repair_imports` | `--repair-imports` | false |
| `seat_local_search` | `--no-seat-local-search` sets false | true |
| `local_mip_violation_patience` | `--no-local-mip-violation-patience` sets false | true |
| `dfs_seats` | `--dfs-seats` | false |

`--no-exchange` is `solution_exchange = false` with
`bound_sharing = BoundSharing::kOff`.

`Options::heuristics` is a `HeuristicSettings`, the LNS, LocalMIP and FJ
workers' tunables and the side root LP race:

| Field | Flag | Default |
|---|---|---|
| `root_lp_race` | `--root-lp-race` (`off`, `on`, `auto`) | `RootLpRace::kOff` |
| `root_lp_race_min_nonzeros` | `--root-lp-race-min-nonzeros` | 1e5 |
| `lns_time_limit_s` | `--lns-time-limit` | 5 (infinity: the node limit alone) |
| `lns_min_improve` | `--lns-min-improve` | 0.01 |
| `lns_live_cutoff` | `--lns-live-cutoff` | false |
| `lns_pool_bounds` | `--no-lns-pool-bounds` sets false | true |
| `lns_extended_operators` | `--lns-extended-operators` | false |
| `local_search_presolve` | `--no-heuristic-presolve` sets false | true |
| `crossover_restarts` | `--crossover-restarts` | false |
| `lns_least_violated_start` | `--no-lns-least-violated-start` sets false | true |
| `local_mip_restart` | `--local-mip-restart` (`default`, `best`, `hybrid`) | `HeuristicRestart::kDefault` |
| `local_mip_restart_weights` | `--local-mip-restart-weights` | false |
| `fj_effort` | `--fj-effort` | 0.3317 |
| `fj_patience` | `--fj-patience` | 0 (never restarts) |
| `local_mip_effort` | `--local-mip-effort` | 3.2865 |
| `local_mip_patience` | `--local-mip-patience` | 3.1943 |

`solve` checks the options as the command line does: a value out of range or
a combination it refuses is the error, nothing run.

## `Result`

Objectives and bounds are in the model's sense, its offset included; a
missing bound is the infinity of its side.

| Field | Type | Meaning |
|---|---|---|
| `status` | `RaceStatus` | What the result means |
| `reason` | `StopReason` | Why the race stopped |
| `objective` | `double` | The best solution's objective; +inf for a minimisation without one |
| `dual_bound` | `double` | The best dual bound any worker proved |
| `gap` | `double` | HiGHS's relative gap; +inf without a solution |
| `solution` | `std::vector<double>` | One value per column, re-checked against the model; empty without a solution |
| `winner` | `std::optional<std::size_t>` | The worker whose solution is reported; unset without one |
| `winner_seat` | `std::optional<std::string>` | That worker's seat |
| `run_time_s` | `double` | Wall-clock seconds from the race's start to its result |
| `workers` | `std::vector<WorkerRow>` | Worker `i`'s row at index `i` |
| `trace` | `std::vector<Incumbent>` | Every improvement of the race's best objective, in order; empty without a solution |

The trace's last entry is the reported objective, up to a relative 1e-9.

`Incumbent` is one entry of the trace: `time_s` (seconds since the race
started), `objective`, `worker` (the worker that found it) and `source`
(what found it, the letter of the command line's table: `L` an LNS worker, `M`
a LocalMIP worker, `J` an FJ worker, or the letter HiGHS's own log gives a
HiGHS seat's solution; `*` when unknown).

`WorkerRow` is one worker's line of the command line's table: `seat`,
`status` (a `WorkerStatus`), `primal_bound`, `dual_bound`, `run_time_s`, the
solutions it `published` to the pool, `imported` from it and `rejected`, and
`detail`, its error when its status is `kError`.

### Statuses

`to_string` names each value as the command line prints it.

| `RaceStatus` | Meaning |
|---|---|
| `kOptimal` | Proven optimal within the gaps |
| `kInfeasible`, `kUnbounded`, `kUnboundedOrInfeasible` | Proven so |
| `kTimeLimit` | The time limit ended the race |
| `kInterrupted` | Stopped without a proof or the time limit: a stop requested from outside, every MIP worker ending on a limit of its own, or a proof that does not stand for the solution reported |
| `kError` | Every MIP worker ended in an error |

| `StopReason` | Meaning |
|---|---|
| `kNone` | No reason recorded |
| `kOptimal` | A MIP worker proved its incumbent optimal within the gap, or ended infeasible after importing a cutoff from the pool |
| `kGapLimit` | The pool's best objective and the best proven dual bound met the gap |
| `kInfeasible`, `kUnbounded`, `kUnboundedOrInfeasible` | A MIP worker proved so without having imported anything or applied the pool's cutoff |
| `kWorkersDone` | Every MIP worker returned without a proof |

| `WorkerStatus` | Meaning |
|---|---|
| `kOptimal`, `kInfeasible`, `kUnbounded`, `kUnboundedOrInfeasible` | The worker's own proof |
| `kStopped` | The race's stop or its time limit ended the worker |
| `kOtherLimit` | A limit among the worker's own options (nodes, solutions, iterations, objective bound or target, memory) |
| `kError` | The worker failed; `WorkerRow::detail` says how |
