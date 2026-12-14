<!-- wcp: CLAUDE.md base=c7223b05ddd0 type=cpp-python -->
<!-- wcp-declined: a6e5ec6d33d8 CLAUDE.md Discipline -->
<!-- wcp-declined: 1a2483f6e234 Plan Adherence -->
<!-- wcp-declined: e1a2b49b4c80 Reference Correctness -->
<!-- wcp-declined: 027569c8a6fc Common Mistakes -->
<!-- wcp-declined: e9feadcddcb5 Testing (GoogleTest) -->
<!-- wcp-declined: a87ec66c5246 Python -->
<!-- wcp-declined: cc3df5ee540d Testing (pytest) -->
<!-- wcp-declined: 004504610dd6 Dependencies -->
<!-- wcp-declined: 69dc0f786da4 nanobind Bindings -->
<!-- wcp-declined: c4fc130d1235 Ownership and Lifetime -->
<!-- wcp-declined: cf8d0fc1773f Type Conversions -->
<!-- wcp-declined: 7e7de94f1273 Testing Bindings -->
<!-- wcp-declined: 9070a09f6181 LSP -->
# Project: mip-concurrent

Concurrent MIP solving: diversified HiGHS solvers race the same model, exchange solutions and variable bounds through shared pools without a coordinator thread, and heuristic workers (local search, LNS) improve the shared solutions. The design follows *Race, Exchange, Improve* (Mexi & Rehfeldt, [arXiv:2609.05954](https://arxiv.org/abs/2609.05954)). C++23, a Python module (pybind11), HiGHS with the heuristics of [mip-heuristics](https://github.com/spoorendonk/mip-heuristics) compiled in.

| Read | When |
|---|---|
| `dev/build.md` | bumping the mip-heuristics pin, editing the HiGHS patch, adding a target or dependency, packaging, the wheel, a release, ccache, CUDA, macOS, arm64 |
| `dev/docs-site.md` | changing `docs/`, the README, a figure or a results table |
| `bench/README.md` (by section: it is long) | any benchmark: arms, suites, commands, hardware protocol, the report |
| `docs/method.md`, `docs/options.md` | how the race works; every flag |

Issues, reviews, pushing, scratch and runs follow wcp's shared and group rules. Where this file is more specific, it wins.

## Quick reference

```bash
# Setup, build and the full gate: the tagged blocks under Build & Test.
# Fast loop without the lint gates.
ctest --test-dir build -LE lint --output-on-failure -j"$(nproc)"
# A solve of a bundled model: objective 1201500.
build/mip-concurrent build/_deps/highs-src/check/instances/flugpl.mps --threads 4 --mip-rel-gap 0
# Python: the wheel the build made (ctest -L python runs the suite).
uv run --no-project --with build/python/dist/mip_concurrent-*.whl python -c 'import mip_concurrent; print(mip_concurrent.solve("build/_deps/highs-src/check/instances/flugpl.mps", threads=2).objective)'
# The docs site, warning-free (ctest -L docs has the other docs gates).
uv run --only-group docs sphinx-build -W -b html docs build/docs/html
# The benchmark harness's tests (dry runs).
ctest --test-dir build -L bench --output-on-failure
# Format (the pinned tools in .venv, never PATH's).
.venv/bin/clang-format -i <files>
```

## Communication Style

Be terse. No preamble. No filler.

## Code Navigation

LSP for symbol questions (clangd reads `build/compile_commands.json`); Grep with `-n` and a small `head_limit` for strings; `Read` with `offset`/`limit` for the slice. Bound the output, whichever tool produces it.

## Boundaries

- **The engine is a dependency, not the project.** Nothing outside the worker adapter (headers named `highs_*.h`) names a HiGHS type or includes a HiGHS header. Every other `src/*.h` is public; the build target `mip_concurrent_public_headers` fails if one reaches for a HiGHS or mip-heuristics header. The one link-time exception is mip-heuristics' `SolutionPool`, which the exchange pool holds privately behind a pointer.
- **All exchanged state lives in the original model's space** (solutions, objective values, bounds). Mapping into a worker's presolved space is the adapter's job.
- **mip-heuristics is never copied.** Consume it through its library targets at the pin. Changes it needs are issues in that repository, limited to its own heuristic and build code, and must leave it working on its own at the head of main.
- **HiGHS is changed only through `cmake/highs_patch/apply_patch.cmake`**, applied after mip-heuristics' own patch. Never edit a fetched tree by hand. Bump `PATCH_VERSION` whenever inserted text changes.
- **Entry points:** C++ is `solve` in `highs_api.h` (over a `HighsModel` or a `Highs`); options, result and callbacks live in the HiGHS-free `api.h`. `Options` is every flag but the model path, `--help` and `--version`, defined once: the parser checks syntax, `validate` the ranges and combinations.

## C++

- C++23: `std::expected`, concepts, ranges, `constexpr`. `#pragma once`; minimal includes, forward-declare where possible.
- Format is Google (`.clang-format`). **Naming is not Google** (`.clang-tidy` enforces it): functions, locals, parameters and namespaces `lower_case`; private members a trailing `_`; file-scope, static, class and `constexpr` constants `kCamelCase`; classes `CamelCase`; files `snake_case.h`/`.cpp`.
- `.clang-format` and `.clang-tidy` stay identical to mip-heuristics': change them in both or neither.
- Fix a clang-tidy finding at its cause, don't suppress it. On a complexity warning, split along real responsibilities, not mechanically; if the domain makes the function complex, say why in a comment and suppress the warning there.
- **Hot loops** use flat `std::vector` plus index arrays, no node-based containers, no allocation inside a worker's inner loop; `reserve()` known sizes; no O(n) scan where an incremental structure exists or is cheap. Pass by `const&` or `std::span`.
- **Shared state is explicit.** Every cross-thread structure documents its owner, who writes, who reads and the memory ordering; relaxed atomics only where a stale read is provably harmless.
- A refactor lowers net LoC. No abstraction with exactly one implementor. Delete dead code in the commit that orphans it.

## CMake

- One root `CMakeLists.txt`. Dependencies through FetchContent, pinned to a tag or commit. mip-heuristics is pinned to a full commit SHA and bumped in a commit of its own, announced through the hub (`dev/build.md`).
- `mip_concurrent` (the race, configuration, command line and pools) links `mip_heuristics_core` **privately** and its headers include no HiGHS header; `mip_concurrent_highs` is the adapter, and the executable and tests link both.
- Consumer-facing targets go above the `return()`s for subproject mode and the wheel, development ones below. A new target with an install rule goes into `_consumer_deps`.
- `kVersion` in `src/version.h` is the one version.

## Python Module

- `mip_concurrent.solve` runs the same race setup (`solve_race`) as the executable. `python/core.cpp` fills `Options` from one keyword table.
- **A new flag needs a keyword** in that table, setting what the parser sets, with the executable's default; the smoke fails when the keywords and `--help` differ. Refresh `docs/options.md` too: `cmake --build build --target mip_concurrent_options_doc_update`. A new result field goes in `python/core.cpp`'s dict and the dataclass together.
- **`python/mip_concurrent/_core.pyi` is generated**, and the smoke fails when it is stale. After a signature or docstring change in `python/core.cpp`: build, run `ctest --test-dir build -L python` (it installs the new wheel into `build/python/venv`, then fails on the stale stub), and then `build/python/venv/bin/python -m pybind11_stubgen mip_concurrent._core -o python`.
- `python/core.cpp` is outside the ctest lint gates (`src/` and `tests/`): only `pre-commit` checks its format, and nothing tidies it.
- `on_incumbent` runs on the caller's thread: the race's callback only queues.

## Testing

- Catch2 v3 in `tests/`, `TEST_CASE("name", "[tag]")`. Instances come from HiGHS's `check/instances/` in the fetched tree, through `kInstancesPath`; never commit instance files.
- Heuristic tests bound work by effort and a fixed seed, never by wall clock. Check a solution against the `HighsLp` itself, never against the view the heuristic searched.
- Concurrency code is tested for its mechanism (versions, visibility, ordering of publish and pull), not wall-clock outcomes. Those tests carry `[race]` and must pass under ThreadSanitizer (Build & Test).
- **`[serial]` is reserved**, and the last resort for a timing-dependent test: `CMakeLists.txt` runs those cases alone, the rest in parallel. Prefer, in order: take the clock out of the fixture; assert the mechanism with a one-sided bound; only then tag it. **Never widen a constant** to stop a flake.
- **The 120 s per-case timeout is a hang guard**, and parallel load can slow a case about 6x. Keep a case to a few seconds alone, never repeat an identical solve within one, give a heavy instance its own; never raise the timeout.
- **No absolute path in a compile command or a generated source shared by many TUs**: the push gate's worktree would miss ccache on all of them. Put a path in one TU's `COMPILE_DEFINITIONS`.
- A fixture that solves with its own `Highs` calls `cpu_long_lived`, or a CUDA build makes it nondeterministic.
- **Stress-run before push** a change to how the race's stop reaches HiGHS, or a new HiGHS solve path under it (an LNS sub-solve): many short races at once on a bundled model (60 parallel `egout --threads 10 --time-limit 5`, three rounds), counting hangs and crashes. A stop landing mid-root only happens under load, and TSan does not find it. Turn what it finds into a timeless test (a log-line trigger, as the termination tests do).

## Working Rules

- Follow the agreed plan; to change it, stop and say so. No TODOs or stubs unless asked.
- **Match references exactly.** Implementing from a paper (ReXi, Local-MIP, FJ, LNS) allows no shortcut that changes behaviour. Where it is ambiguous, take a reading and record the ambiguity in a comment beside the code.
- Don't invent APIs: verify that functions, options and callbacks exist in the pinned HiGHS.
- **Performance matters**, but profile before micro-optimising. Exchange overhead must stay far below 1% of solve time: the report's whole-exchange share, with publishes, pool reads and lock waits. The engine's adoption of an improved limit is its own share, outside that budget; watch it.
- When this file misled you, fix it in the same commit. Keep it to what a fresh session needs; reference goes to `dev/` with a pointer here. Leave the provenance lines at the top in place.

## Git and Review

Trunk-based, linear history on `main` (a GitHub ruleset refuses force pushes and merge commits). Conventional Commits (`feat`, `fix`, `refactor`, `test`, `docs`, `style`, `perf`, `chore`, `build`, `ci`), subject ≤72, saying **why**. A feature branch is optional, cut from an up-to-date `main`, landed by rebase or squash and deleted after. After a push, close each issue it resolved.

The hooks are tracked in `.githooks/`, call no wcp, and are the only gate; `cmake -B build` points `core.hooksPath` at them (by hand: `git config core.hooksPath .githooks`). `commit-msg` checks the subject, `pre-commit` the C++ format and ruff (it runs no tests and no clang-tidy), `pre-push` linear history, the review receipt, then the `clean`, `build` and `test` blocks below in a fresh worktree at the pushed commit. **Never `--no-verify`** unless explicitly asked: fix the cause.

Run the full `ctest`, lint included, and commit before review: a review reads commits. One cold reviewer per round, at most two rounds; fix each finding or say in the commit or issue why not. The fix after round two is confirmed by that reviewer, not reviewed again. A real finding left over, or out of scope, becomes its own issue if it has a concrete failure scenario or a missing acceptance criterion; fix or drop nits. Then, on a clean tree, record the receipt and push it with the commit:

```sh
git update-ref "refs/reviews/$(git rev-parse HEAD)" HEAD
git push --atomic origin HEAD "refs/reviews/$(git rev-parse HEAD)"
```

The receipt says this commit was reviewed; a later commit needs its own. A docs-only push needs no review but still a receipt.

Issues are worked one at a time: check it (when unclear, plan in a comment on it), implement, gate, commit, review, record, push, close. Write them to be picked up cold: self-contained, no local paths, stable links, code described by concept. Don't file small follow-ups; fix them inline or leave them. HTTPS remotes. A hygiene goal (`wcp hygiene`) is worked from its note: findings become issue edits or `tech-debt` issues, and nothing is fixed in the round.

## Build & Test

pre-push and the weekly arm64 workflow read the tagged blocks here by tag: keep them executable as written. Both clang tools are pinned to 22.1.8 in `.venv/bin`; another major version fails the gate, and `-DMIP_CONCURRENT_REQUIRE_LINT=ON` makes a missing one fail configure. On a shared machine, build under its lock and job limit (group rules) in place of `nproc`.

```tools
# Lint tools, once per checkout.  `.venv/bin` is the exact path cmake/Lint.cmake
# searches; without it the gates are unregistered and ctest is green having
# linted nothing.  Made by uv: pre-commit's `uv run` replaces a venv uv did
# not create, dropping the tools.  3.10.12 is bench's minimum (configure).
uv venv --python '>=3.10.12' .venv
uv pip install --python .venv/bin/python clang-format==22.1.8 clang-tidy==22.1.8 ruff==0.16.3
# The docs site's tools, for the docs_build gate (dev/docs-site.md).
uv pip install --python .venv/bin/python --group docs
```

```clean
rm -rf build
```

```build
cmake -B build -DCMAKE_BUILD_TYPE=Release -DMIP_CONCURRENT_REQUIRE_LINT=ON && cmake --build build -j"$(nproc)"
```

```test
ctest --test-dir build --output-on-failure -j"$(nproc)"
```

The first build compiles the whole HiGHS tree, so install ccache, with `base_dir` covering the push gate's worktree too (`dev/build.md`). GCC 14 or later: GCC 13 has no `<print>`.

**CUDA** is on when `CUDA_HOME` is exported and a GPU is found (`MIP_CONCURRENT_CUDA`, default `AUTO`); configure prints which. The push gate builds whichever way the pushing shell decides, so gate a change to the GPU path with `CUDA_HOME` exported.

**ThreadSanitizer:** run the `[race]` tests after any change to shared state; the push gate does not. It needs a build directory of its own, and `setarch -R`, without which TSan's runtime aborts on recent kernels.

```bash
cmake -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DMIP_CONCURRENT_TSAN=ON
cmake --build build-tsan -j"$(nproc)" --target mip_concurrent_tests
setarch "$(uname -m)" -R build-tsan/mip_concurrent_tests "[race]"
```

## Benchmarks

`bench/stages.py` runs and scores every arm; `bench/README.md` has the commands. What keeps the results valid:

- **A stage's verdict is its paired interval**: the 95% interval of the paired per-instance primal-integral ratio must exclude 1, read against the A/A control's. An aggregate difference alone decides nothing. A stage is judged only on its own pairs in `COMPARISONS`, written before its runs, on the smoke and the feature list separately.
- **Don't change a suite's instance list, limit, seeds, worker count or arms** (smoke, feature, final, hard25) without the hub: the stages must line up row for row. The hard25 list leans towards the race by construction; say so with any result.
- **Tune constants only off both lists**, on `bench/tuning/instances.txt`; the smoke and feature lists then validate the change. A reference value (the paper's, or SCIP's where the paper is silent) is taken untuned.
- **Compare at equal threads and equal load**: every solve alone (`--jobs 1`), one kind of core, at least `--workers` + 2 physical cores, `--pin`, turbo off. A pair whose arms keep different numbers of threads busy is labelled so; read its difference as including that CPU. A new arm that changes its busy threads is labelled, not padded.
- Timed runs hold an exclusive `flock` on `$BENCH_LOCK` throughout. Check first that no other session's timed run is going, and **never `git push` during one**: the gate loads every core.
- A new stage adds its arms to `STAGE_ARMS` and its pairs to `COMPARISONS`. A change to the live table's rows or the result lines changes `bench/stages.py`'s parser and `bench/solve_trace.py` together; the latter stays one standard-library file that imports nothing of this project.
- The mip-heuristics harness is used from the pinned dependency, never copied. A metric it could supply is an issue there.
- `bench/test_stages.py` stays at seconds: never solve a MIPLIB instance in a test. Scripts need Python 3.10.12 and the standard library only.
- Results trees go under the gitignored `bench/results/`; committed baselines are tables and per-run rows. No results number in the README or docs is hand-written: `bench/results_pages.py` writes them.
