# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

Navigation: LSP → narrow Grep → sliced Read.

# Standards

## Communication Style

Be terse. No preamble. No filler.

## Code Navigation

Prefer narrow queries over full-file reads:

1. **LSP** for symbol questions — `goToDefinition`, `hover`, `documentSymbol`, `workspaceSymbol`. Use before `Read`.
2. **Grep** with `-n` and a small `head_limit` (start at 20); raise only if inconclusive.
3. **Read** with `offset`/`limit` for a slice around the hit. Full-file `Read` is fine under ~200 lines or when structure matters.

Know the symbol → LSP. Know a string, not its location → Grep. Full-file Read is the last mile. Shelling out to `grep`/`rg` is fine when the built-in can't do the job; what matters is bounding output.

Setup: install `clangd-lsp@claude-plugins-official` plus `clangd`. `.clangd` points at `build/compile_commands.json`, produced by `CMAKE_EXPORT_COMPILE_COMMANDS ON`.

## C++

- Target C++23. Use modern features (`std::expected`, concepts, ranges, `constexpr`).
- Use `#pragma once`. Minimize header includes; forward-declare where possible.
- **Formatting** is Google, via `.clang-format`. **Naming is not Google** — `.clang-tidy` enforces:

  | Kind | Style | Example |
  |---|---|---|
  | Functions (free and member) | `lower_case` | `publish_solution`, `pull_bounds` |
  | Locals, parameters, `const` locals | `lower_case` | `best_obj`, `worker_id` |
  | Private members | **trailing** `_` | `pool_`, `seed_` |
  | File-scope / static / class / `constexpr` constants | `k` + `CamelCase` | `kPoolCapacity` |
  | Classes | `CamelCase` | `SolutionPool`, `BoundPool` |
  | Namespaces | `lower_case` | `mip_concurrent` |
  | Files | `snake_case.h` / `.cpp` | |

  `.clang-format` and `.clang-tidy` are kept identical to mip-heuristics so code moves between the two repositories without a lint diff. Change them in both or neither.

## Complexity

When a complexity warning fires, don't extract methods mechanically. Ask what the independent responsibilities are and split along those boundaries. If the function is genuinely complex because the domain is, add a comment explaining why and suppress the warning.

## CMake

- `set(CMAKE_EXPORT_COMPILE_COMMANDS ON)` for clang-tidy.
- Use FetchContent for dependencies, pinned to a tag or commit.
- A single root `CMakeLists.txt`; per-directory files would only add indirection.
- **mip-heuristics is pinned to a full 40-character commit SHA** (`GIT_TAG` of `FetchContent_Declare(mip_heuristics ...)`), never a branch. As a subproject it registers no tests, lint gates or hooks and fetches and patches HiGHS itself. It provides `highs` / `highs::highs` (HiGHS v1.15.1 with the heuristics compiled in) and `mip_heuristics_core` (FJ, LocalMIP, `SolutionPool`, `SolutionSink` and `make_problem` over a caller-owned `HighsLp`; linking it also links `highs`). The worker adapter (`mip_concurrent_highs`), the `mip-concurrent` executable and the tests link them. `mip_concurrent` (the race, its configuration, the command line, the exchange pool and the bound pool) links `mip_heuristics_core` **privately**, for the exchange pool's `SolutionPool`, held behind a pointer: its headers include no HiGHS or mip-heuristics header and name no HiGHS type, and the original model reaches it as a HiGHS-free `OriginalModel` that the adapter builds (`to_original_model`).
- **Bumping the pin**: take the full SHA of a commit on mip-heuristics' main (`git rev-parse <commit>` in a checkout), replace it in `GIT_TAG`, run the clean/build/test blocks, and commit the bump alone, naming the mip-heuristics commits it takes in. A changed patch there can move every benchmark here.
- **One ccache switch.** `MIP_CONCURRENT_CCACHE` sets the launcher for this project's targets and is passed down as `MIP_HEURISTICS_CCACHE` before the fetch; mip-heuristics sets the launcher for its own targets and HiGHS's from that. Pass further mip-heuristics options the same way, as normal variables set before `FetchContent_MakeAvailable`.
- Configure fails if the pin provides no `mip_heuristics_core` (a pin older than the core library), and the test target sets `LINK_LIBRARIES_ONLY_TARGETS`, so a missing target stops the build at generate time rather than after the HiGHS compile.
- HiGHS's source directory is read with `FetchContent_GetProperties(highs)`: mip-heuristics makes it available in its own directory scope, so `highs_SOURCE_DIR` is not otherwise set here.
- **This repository's HiGHS patch** is `cmake/highs_patch/apply_patch.cmake`, passed as `MIP_HEURISTICS_EXTRA_HIGHS_PATCHES` (mip-heuristics #172): mip-heuristics runs it after its own patch in the same FetchContent patch step, with the script's hash in the stamped command, so an edit re-patches. The step re-runs on every reconfigure, on an already patched tree. Follow mip-heuristics' `apply_patch.cmake` conventions: exact-string replacements anchored on upstream HiGHS text, each block keyed on the text it inserts and skipped when present, a fatal sanity check after each block. **Bump `PATCH_VERSION` whenever inserted text changes**: its marker is the banner line `mip-concurrent patch version N active` in `highsLogHeader`, a tree carrying another version fails with the clean-rebuild command, and configure fails if the fetched tree lacks the current marker (a pin without the hook). Check anchors against the patched tree under `build/_deps/highs-src`, not upstream v1.15.1.

## Testing (Catch2 v3)

- `TEST_CASE("name", "[tag]")` with `[tag]` filters, in `tests/`. Not GoogleTest.
- Instances come from HiGHS's own `check/instances/` in the fetched tree (path injected as the `INSTANCES_DIR` compile definition; configure fails if it is missing). Don't commit instance files.
- Heuristic tests bound work by effort and a fixed seed, never by wall clock, so their outcome is the same under any load.
- Check a heuristic's solution against the `HighsLp` itself (its `a_matrix_`, bounds, integrality), never against the view the heuristic searched.
- `ctest --progress` collapses the running list. Don't remove it.
- **`[serial]` is a reserved tag** and the *last* resort for a timing-dependent test: `CMakeLists.txt` registers `[serial]` cases with `RUN_SERIAL TRUE` and everything else (`~[serial]`) in parallel; the two specs must partition the suite exactly. Prefer, in order: take the clock out of the fixture; assert the mechanism with a one-sided bound; only then tag it. **Never widen a constant** to stop a flake.
- **ctest's 120 s per-case timeout is a hang guard**, and a case's time alone can grow about 6x under parallel load. Keep each case to a few seconds alone: never repeat an identical solve within a case, and give a heavy instance a case of its own so ctest runs it beside the rest; never raise the timeout.
- Concurrency code is tested for its mechanism (versions, visibility, ordering of publish/pull), not for wall-clock outcomes.
- Concurrency tests carry `[race]` and must pass under ThreadSanitizer (Build & Test).
- A change to how the race's stop reaches HiGHS, or a new HiGHS solve path under it (an LNS sub-solve), is also stress-run before push: many short races at once on a bundled model (e.g. 60 parallel `egout --workers 2 --time-limit 5`, three rounds), counting hangs and crashes. A stop landing mid-root only happens under load, and TSan does not find a HiGHS state machine bug; turn what it finds into a timeless test (a log-line trigger, as the termination tests do).

## Development Workflow

```
plan (non-trivial) → implement → test → /code-review → push to main
```

**Review is mandatory before every push that changes code.** Run `/code-review` on the pending diff, fix or explicitly dismiss each finding (say why in the commit message or the issue), then push. Docs-only pushes are exempt.

Nothing formats on save. `pre-commit` formats the staged C++ with the venv's clang-format, applies safe `clang-tidy` fixes, re-stages the result, and runs the fast test loop, which skips the lint gates: run the full `ctest` (lint included) before pushing, or the push gate finds a clang-tidy finding only after its clean rebuild. It re-stages each staged file whole, so a partially staged file (`git apply --cached` of some hunks) is committed with all its changes: split commits by file, not by hunk. Don't hand-tune formatting:

```
.venv/bin/clang-format -i <files>                       # normalize in place
.venv/bin/clang-format --dry-run --Werror <files>       # check only
```

**Use the venv's clang tools, not PATH.** The pinned 22.1.8 pair lives in `.venv/bin`, the exact path `cmake/Lint.cmake` searches; a different major version formats differently and fails the `clang_format` ctest gate.

The hooks are **tracked in `.githooks/`** (`commit-msg`, `pre-commit`, `pre-push`, `resolve-venv.sh`) and are this repo's local CI: there are no GitHub runners. `cmake -B build` points `core.hooksPath` at them (option `MIP_CONCURRENT_INSTALL_GIT_HOOKS`, ON); by hand: `git config core.hooksPath .githooks`. `pre-push` runs the `clean`/`build`/`test` blocks below from a clean tree, lint gates included. `.claude/` is gitignored.

**Never `git push --no-verify` or `git commit --no-verify`** unless asked; a failing hook is a signal, so fix the root cause.

**Do not `git push` while a timed benchmark is running**: `pre-push` runs `rm -rf build` and a full rebuild. `bench/stages.py` runs from copies staged outside `build/`, so the rebuild no longer deletes anything under it, but it still loads every core and distorts the timings. Commit freely; push when the machine is idle.

## Git Workflow

Trunk-based, linear history on main (enforced by a GitHub ruleset: no force push, linear history). Commit directly to main and push when local gates pass.

Feature branches are optional for larger changes: always branch from main (`git checkout main && git pull` first), never from another feature branch, keep them short-lived, and rebase or squash merge — no merge commits on main.

After a successful push:
- **Close any gh issue the work resolved**: `gh issue close <num> -c "<one-line note>"`, for every issue the push covers.
- **Delete the feature branch** if one was used: `git branch -d <branch>`, plus `git push origin --delete <branch>` if pushed.

## Commit Messages

Conventional Commits; the commit-msg hook enforces format.

- `type: description` or `type(scope): description`
- Types: `feat`, `fix`, `refactor`, `test`, `docs`, `style`, `perf`, `chore`, `build`, `ci`
- Subject ≤72 chars. Focus on **why**, not what.

## Issue Tracking

GitHub Issues, via the `gh` CLI. Work is organised as one epic per build stage with sub-issues; read the epic before starting a sub-issue.

- **Default to HTTPS** for GitHub remotes, not SSH.
- **Read an issue** with `gh issue view <num> --json title,body,labels,state,comments`.
- Don't defer work into a new issue unless it is substantial. Fix small follow-ups inline or leave them alone.

Issues get picked up cold, in fresh sessions, often by an agent with no access to this machine. Keep the body **self-contained** (problem, motivation, acceptance criteria); use **no local paths**; prefer **stable external links** (GitHub permalinks, arXiv); **describe local code by concept, not path**.

## Working Rules

- **CLAUDE.md discipline.** When Claude gets something wrong, fix CLAUDE.md in the same commit. Keep it **forward-looking**: rules and current behaviour, not a change log.
- **Follow the agreed plan.** If a plan should change, stop and discuss — don't silently diverge. Implement everything specified; no TODO placeholders or stubs unless asked.
- **Match references exactly.** When implementing from a paper (ReXi, Local-MIP, FJ, LNS literature), no shortcuts that change behaviour. Where the reference is ambiguous, take a reading, implement it, and record the ambiguity in a comment beside the code.
- **Don't invent APIs.** Verify functions, options and callbacks exist in the pinned HiGHS before using them.
- **Don't ignore type errors.** If clang-tidy flags something, fix the root cause — don't suppress.
- **Performance matters.** Profile before micro-optimizing, but don't sacrifice perf for "clean code". Exchange overhead must stay far below 1% of solve time: the report's whole-exchange share, publishes, pool reads and lock waits included.

## Code Hygiene Bar

- **Net LoC must go down** on a refactor.
- **No new abstraction with exactly one implementor.**
- **No O(n) scan** where an incremental structure already exists or is cheap to maintain.
- **Hot loops use flat `std::vector` plus index arrays.** No node-based containers on a per-node or per-step path.
- **`reserve()` known sizes.** No allocation inside a worker's inner loop.
- **Pass by `const&` or `std::span`.**
- **Delete dead code in the commit that orphans it.**
- **Shared state is explicit.** Every cross-thread structure documents its owner, who writes, who reads, and the memory ordering; relaxed atomics only where a stale read is provably harmless.

# Project: mip-concurrent

## Project Overview

Concurrent MIP solving: several diversified MIP solvers race the same model, exchange solutions and variable bounds through shared pools without a coordinator thread, and dedicated heuristic workers (local search, LNS) improve the shared solutions continuously. The design follows *Race, Exchange, Improve* (Mexi & Rehfeldt, [arXiv:2609.05954](https://arxiv.org/abs/2609.05954)).

The branch-and-bound engine is HiGHS, built with the heuristics of [mip-heuristics](https://github.com/Spoorendonk/mip-heuristics) compiled in. The engine is a dependency, not the project: nothing outside the worker adapter may name a HiGHS type or include a HiGHS header, so the engine can be replaced. The one link-time exception is mip-heuristics' `SolutionPool`, which the exchange pool holds privately behind a pointer (see CMake); the `mip_concurrent_public_headers` build target fails if a `mip_concurrent` header reaches for a HiGHS or mip-heuristics header. Worker-adapter headers are named `highs_*.h`; every other `src/*.h` is public and that target compiles it.

## Boundaries

- **mip-heuristics is a dependency, never copied.** Code needed from it is consumed through its library targets, pinned to a commit. Changes it needs are filed as issues in that repository, limited to its own heuristic and build code, and must leave mip-heuristics working on its own at the head of main.
- **HiGHS is changed only through this repository's patch scripts**, applied after mip-heuristics' own patch. Never edit a fetched tree by hand.
- **All exchanged state lives in the original model's space** (solutions, objective values, bounds). Mapping into a worker's presolved space is the worker adapter's job.

## Build & Test

**`.githooks/pre-push` parses these three fenced blocks by tag** (`clean`, `build`, `test`) and runs them as the push gate — keep them executable as written and keep the tags.

```bash
# Lint tools, once per checkout.  `.venv/bin` is the exact path cmake/Lint.cmake
# searches; without it the gates are unregistered and ctest is green having
# linted nothing.
python3 -m venv .venv
.venv/bin/pip install clang-format==22.1.8 clang-tidy==22.1.8 ruff==0.16.3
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

The first configure clones mip-heuristics, HiGHS (depth 1) and Catch2, and the first build compiles the whole HiGHS tree: about 85 s configure plus build on 32 threads (Ryzen 3950X, under other load) with no cache, about 15 s for a clean rebuild with a warm ccache, most of it the clones. Install ccache: the push gate rebuilds from a clean tree every time, and `MIP_CONCURRENT_CCACHE` (ON) routes every target, HiGHS's included, through it when it is on PATH. ccache hashes the absolute include paths, so it only hits for the same checkout path: a second worktree or clone starts cold unless ccache's `base_dir` is set to a directory above both.

Fast inner loop without the two lint gates: `ctest --test-dir build -LE lint --output-on-failure`. `MIP_CONCURRENT_REQUIRE_LINT=ON` turns a missing or wrong-version clang tool into a configure failure instead of a warning; always set it.

ThreadSanitizer: `MIP_CONCURRENT_TSAN=ON` instruments every target, HiGHS included, so it needs a build directory of its own. Run the `[race]` tests there after any change to shared state; the push gate does not.

```bash
cmake -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DMIP_CONCURRENT_TSAN=ON
cmake --build build-tsan -j"$(nproc)" --target mip_concurrent_tests
setarch "$(uname -m)" -R build-tsan/mip_concurrent_tests "[race]"
```

`setarch -R` turns off address-space randomisation, without which TSan's runtime aborts with "unexpected memory mapping" on recent kernels; the TSan build's test discovery runs the binary the same way.

## Benchmarks

- **Every stage is measured on the smoke benchmark**: the 10 MIPFEAS instances of `bench/smoke/instances.txt` at 60 s, seeds 0 to 4 (the default), `--workers 8`, every arm in one results tree (`bench/results/smoke`): Stage 0's `vanilla` and `all`, then each stage's race arms, plus the newest stage's A/A control (`<stage>-aa`: its main arm from the same binary under a second label, at seed + 1000 so its noise includes what a seed changes), all interleaved per instance and seed in one session. **A stage's verdict is its paired interval**: `report`'s 95% interval (the harness's `paired`) of the paired per-instance primal-integral ratio must exclude 1 (no change), read against the A/A control's interval; an aggregate SGM difference alone decides nothing. **A stage is judged only on its own named pairs**, its entries in `COMPARISONS`, written before its runs. **The full suite (233 instances, 600 s, several seeds) runs once, at the last stage.** Don't change the smoke list, limit, seeds or worker count between stages, and keep seed 0 among the seeds: the stages must line up row for row. The HiGHS arms run at the race's thread count (`--workers` + 2 = 10 threads), so a single HiGHS and the race compare at equal threads; every solve runs alone (`--jobs 1`, the default), so don't raise `--jobs` for a run whose arms are compared. Equal threads are not equal busy threads (a HiGHS arm searches with one worker, `all` adds its heuristics on all its threads in bursts, an ablation without heuristics keeps two fewer threads busy): the manifest records each arm's `busy_threads`, `run` measures every solve's CPU time, and `report` labels a pair whose arms differ; read such a pair's difference as including the CPU each arm had, and give a new arm that changes its busy threads the same label rather than padding it. **Hardware protocol** for a timed campaign: a host with at least `--workers` + 2 physical cores, `--pin` (one CPU per physical core, one solve at a time), turbo off, one kind of core (no hybrid parts); the manifest records cores, pinning and the frequency policy, and a tree keeps its pinning.
- **The feature list** (`bench/feature/instances.txt`, `--suite feature`, into `bench/results/feature`) is measured with the smoke run's settings: 10 MIPFEAS instances chosen per feature (late first incumbent, general integers with nonzero lower bounds, big-M, symmetry, >10⁵ columns, proofs within 60 s), none on the smoke list, drawn by the executable rule of `bench/select_instances.py`. A stage is judged on both lists, each on its own named pairs; don't change either list or its settings between stages.
- **Tune constants only off both lists.** The LNS time limit and the LocalMIP and FJ efforts and patiences are `mip-concurrent` options (`HeuristicSettings`); their defaults change only on the held-out tuning list (`bench/tuning/instances.txt`, MIPFEAS instances on neither list, by the same rule; recipe in `bench/README.md`), never on the smoke or feature list, which then validate the change.
- `bench/stages.py` runs and scores every arm. The HiGHS arms go through mip-heuristics' harness from the pinned dependency (`build/_deps/mip_heuristics-src/bench`), never copied into this repository; the race arms run `mip-concurrent`, whose incumbent trace (`incumbent <s> <objective> <worker>` lines) the report turns into the harness's `SolveResult`. A new stage adds its arms to `STAGE_ARMS` there (which gives its main arm an A/A twin) and the pairs it is judged on to `COMPARISONS`, and runs them into the same tree. `bench/README.md` has the commands, the functionality check, the parallelism and the full suite's campaign time.
- The harness and `bench/stages.py` need Python 3.10.12 or later and the standard library only. The venv holds only the lint tools; `pyproject.toml` stays tool config.
- `bench/test_stages.py` runs in ctest (label `bench`, `ctest --test-dir build -L bench`). Keep it to seconds: dry runs, refusals, hand-made logs, and at most HiGHS's bundled models at a few seconds' limit. Never solve a MIPLIB instance in a test.
- Results trees go under the gitignored `bench/results/`. Committed baselines are tables, not trees.
- Timed runs hold an exclusive `flock` on `$BENCH_LOCK` for their whole duration. Before starting one, check that no other session's timed benchmark is running.
- Metrics a harness change could supply belong in mip-heuristics' `analyze_results.py`, filed there as an issue. `bench/stages.py` computes only what that script does not yet report, and only with functions imported from the staged harness.
