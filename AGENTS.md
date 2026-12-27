<!-- managed-file: AGENTS.md base=c7223b05ddd0 type=cpp-python -->
# Project: mip-concurrent

Concurrent MIP solving: diversified HiGHS solvers race the same model, exchange solutions and variable bounds through shared pools without a coordinator thread, and heuristic workers (local search, LNS) improve the shared solutions. The design follows *Race, Exchange, Improve* (Mexi & Rehfeldt, [arXiv:2609.05954](https://arxiv.org/abs/2609.05954)). C++23, a Python module (pybind11), and HiGHS with the heuristics of [mip-heuristics](https://github.com/spoorendonk/mip-heuristics) compiled in.

**Read the page before you do the work:**

| Before you | Read |
|---|---|
| add or change a test, chase a flaky or slow one, or change shared state, how the race stops or where HiGHS solves (an LNS sub-solve) | `dev/testing.md` |
| run, judge or change a benchmark, tune a constant, or change the live table or the result lines | `dev/benchmarks.md`, then `bench/README.md` by section |
| add or change a flag, an option, a result field or the C++ API, or touch `python/` | `dev/python.md` |
| bump the mip-heuristics pin, edit the HiGHS patch, add a target or dependency, or touch the hooks, the lint configuration, packaging, the wheel, a release, ccache, CUDA, macOS or arm64 | `dev/build.md` |
| change `docs/`, the README, a figure or a results table | `dev/docs-site.md` |
| need to know how the race works, or what a flag does | `docs/method.md`, `docs/options.md` |

Where your session has rules of its own for issues, reviews, pushing, scratch and runs, this file wins where it is more specific. "The hub" is the session that coordinates the others; without one, ask the maintainer.

## Quick reference

You need GCC 14 or later (macOS: Apple clang), CMake 3.25 or later, uv, ccache and Python 3.10.12 or later with its headers (Ubuntu 24.04: `g++-14` and `python3-dev`, with `CC=gcc-14 CXX=g++-14` exported). Once per checkout, run the `tools` block under Build & Test: it puts the pinned lint and docs tools into `.venv`. `pre-commit` wants its own copy of clang-format, once per user: without it a commit is refused with the `uv` command to run.

```bash
# After the build block: the fast loop without the lint gates.
ctest --test-dir build -LE lint --output-on-failure -j"$(nproc)"
# A solve of a bundled model: objective 1201500.
build/mip-concurrent build/_deps/highs-src/check/instances/flugpl.mps --threads 4 --mip-rel-gap 0
# Format with the pinned tool in .venv, never PATH's.
.venv/bin/clang-format -i <files>
```

## Working Rules

- **Be terse.** No preamble. No filler.
- **Linux first.** A macOS-only failure gets a small portable fix that changes nothing on Linux. There is no Windows work.
- Follow the agreed plan; to change it, stop and say so. No TODOs or stubs unless asked.
- **Match references exactly.** Implementing from a paper (ReXi, Local-MIP, FJ, LNS) allows no shortcut that changes behaviour. Where it is ambiguous, take a reading and record the ambiguity in a comment beside the code.
- Don't invent APIs: verify that functions, options and callbacks exist in the pinned HiGHS.
- **Performance matters**, but profile before micro-optimising. Exchange overhead must stay far below 1% of solve time.
- `bench/stages.py`, `bench/README.md`, `.githooks/` and `CMakeLists.txt` are large: search them and read by section. Bound every command's output. clangd reads `build/compile_commands.json`.

## Boundaries

- **The engine is a dependency, not the project.** Nothing outside the worker adapter (headers named `highs_*.h`) names a HiGHS type or includes a HiGHS header. Every other `src/*.h` is public; the build target `mip_concurrent_public_headers` fails if one reaches for a HiGHS or mip-heuristics header.
- **All exchanged state lives in the original model's space** (solutions, objective values, bounds). Mapping into a worker's presolved space is the adapter's job.
- **mip-heuristics is never copied.** Consume it through its library targets at the pin. Changes it needs are issues in that repository, limited to its own heuristic and build code, and must leave it working on its own at the head of main.
- **HiGHS is changed only through `cmake/highs_patch/apply_patch.cmake`**. Never edit a fetched tree by hand. Bump `PATCH_VERSION` whenever inserted text changes.
- **Benchmarks:** never change a suite's instances, limit, seeds, worker count or arms without the hub. Never `git push` during a timed run, any session's: the gate loads every core. A timed run holds a `flock` on `$BENCH_LOCK` (default `/tmp/bench.lock`), so check that first.

## C++

- C++23: `std::expected`, concepts, ranges, `constexpr`. `#pragma once`; minimal includes, forward-declare where possible.
- Format is Google (`.clang-format`). **Naming is not Google** (`.clang-tidy` enforces it): functions, locals, parameters and namespaces `lower_case`; private members a trailing `_`; file-scope, static, class and `constexpr` constants `kCamelCase`; classes `CamelCase`; files `snake_case.h`/`.cpp`.
- Fix a clang-tidy finding at its cause, don't suppress it. On a complexity warning, split along real responsibilities, not mechanically; if the domain makes the function complex, say why in a comment and suppress the warning there.
- **Hot loops** use flat `std::vector` plus index arrays, no node-based containers, no allocation inside a worker's inner loop; `reserve()` known sizes; no O(n) scan where an incremental structure exists or is cheap. Pass by `const&` or `std::span`.
- **Shared state is explicit.** Every cross-thread structure documents its owner, who writes, who reads and the memory ordering; relaxed atomics only where a stale read is provably harmless.
- A refactor lowers net LoC. No abstraction with exactly one implementor. Delete dead code in the commit that orphans it.

## CMake

A new source joins its target's explicit list in the root `CMakeLists.txt`. `mip_concurrent` links `mip_heuristics_core` privately and its headers include no HiGHS header; `mip_concurrent_highs` is the adapter. The rest is in `dev/build.md`.

## Testing

Catch2 v3 in `tests/`. Bound heuristic tests by effort and a fixed seed, never by wall clock. Never widen a constant or raise the timeout to stop a flake; `[serial]` is reserved for the last resort. `dev/testing.md` has the rest.

## Build & Test

The hooks read the blocks here by tag: keep them executable as written. On a shared machine, build, test and push under its lock and job limit in place of `nproc`.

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

A docs-only push skips the gate, unless a path matches a line here (what the docs tests read):

```ci-code
^docs/
^README\.md$
^bench/README\.md$
```

While iterating, build only `--target mip_concurrent_tests` and run `build/mip_concurrent_tests "[tag]"`.

The gate does not run ThreadSanitizer: after any change to shared state, run the `[race]` tests under it (`dev/testing.md`). It covers the GPU path only when the pushing shell exports `CUDA_HOME`.

## Git and Review

Trunk-based, linear history on `main`. Conventional Commits (`commit-msg` lists the types), subject at most 72 characters, saying **why**. A feature branch is optional, cut from an up-to-date `main`, landed by rebase or squash and deleted after.

Work one issue at a time: check it (when unclear, plan in a comment on it), implement, gate, commit, review, record, push, close. Write an issue to be picked up cold: self-contained, no local paths, stable links, code described by concept. Fix small follow-ups inline or leave them; don't file them.

The hooks in `.githooks/` are the only gate (`dev/build.md`). `pre-commit` formats what is staged and checks format and ruff, not tests or clang-tidy. `pre-push` checks linear history and the review receipt, then runs the `clean`, `build` and `test` blocks in a fresh worktree at the pushed commit. **Never `--no-verify`** unless explicitly asked: fix the cause.

Run the full `ctest`, lint included, and commit before review: a review reads commits. One cold reviewer per round, at most two rounds; fix each finding or say in the commit or issue why not. That reviewer confirms the fix after round two. A real finding left over, or out of scope, becomes an issue if it has a concrete failure scenario or a missing acceptance criterion; fix or drop nits. Then, on a clean tree, record the receipt and push it with the commit:

```sh
git update-ref "refs/reviews/$(git rev-parse HEAD)" HEAD
git push --atomic origin HEAD "refs/reviews/$(git rev-parse HEAD)"
```

A later commit needs its own receipt, and a docs-only push needs one too, though no review.

## AGENTS.md Discipline

When this file misled you, fix it in the same commit. Keep it to what every session needs and at most 10,000 bytes; the rest goes to a page in `dev/` with a line in the table above. Keep the comment line at the top, the `# Project:` heading and the tagged blocks, which the hooks read, and the names of the sections Boundaries, CMake, Testing and Build & Test, which comments in the code cite. `CLAUDE.md` is a symlink to this file, for Claude Code.
