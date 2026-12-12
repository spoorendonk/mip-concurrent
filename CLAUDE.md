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

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

Navigation: LSP → narrow Grep → sliced Read.

## Quick reference

```bash
# Lint and docs tools, once per checkout (Build & Test has why).
uv venv --python '>=3.10.12' .venv
uv pip install --python .venv/bin/python clang-format==22.1.8 clang-tidy==22.1.8 ruff==0.16.3
uv pip install --python .venv/bin/python --group docs
# Configure and build (executable, tests, wheel), then the whole local gate.
cmake -B build -DCMAKE_BUILD_TYPE=Release -DMIP_CONCURRENT_REQUIRE_LINT=ON && cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure -j"$(nproc)"
# Fast loop without the lint gates.
ctest --test-dir build -LE lint --output-on-failure -j"$(nproc)"
# A solve of a bundled model: objective 1201500.
build/mip-concurrent build/_deps/highs-src/check/instances/flugpl.mps --threads 4 --mip-rel-gap 0
# Python: the wheel the build made, a one-line smoke (ctest -L python runs the suite).
uv run --no-project --with build/python/dist/mip_concurrent-*.whl python -c 'import mip_concurrent; print(mip_concurrent.solve("build/_deps/highs-src/check/instances/flugpl.mps", threads=2).objective)'
# The docs site, warning-free (ctest -L docs also checks options.md against --help).
uv run --only-group docs sphinx-build -W -b html docs build/docs/html
# The benchmark harness's tests (dry runs); results trees go to bench/results/.
ctest --test-dir build -L bench --output-on-failure
```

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
- **mip-heuristics is pinned to a full 40-character commit SHA** (`MIP_HEURISTICS_SHA`), never a branch, and fetched shallowly through a tag on that commit (`MIP_HEURISTICS_TAG`, `GIT_SHALLOW ON`); configure fails if the fetched tree is not at the SHA (unless `FETCHCONTENT_SOURCE_DIR_MIP_HEURISTICS` points at a local checkout). A commit with no tag yet (the hub's call) is pinned with `MIP_HEURISTICS_TAG` empty and fetched by its SHA in full, which makes the first configure slower; re-pin to the tag once it exists. Every other FetchContent dependency is a shallow clone. As a subproject it registers no tests, lint gates or hooks and fetches and patches HiGHS itself. It provides `highs` / `highs::highs` (HiGHS v1.16.1 with the heuristics compiled in) and `mip_heuristics_core` (FJ, LocalMIP, `SolutionPool`, `SolutionSink` and `make_problem` over a caller-owned `HighsLp`; linking it also links `highs`). The worker adapter (`mip_concurrent_highs`), the `mip-concurrent` executable and the tests link them. `mip_concurrent` (the race, its configuration, the command line, the exchange pool and the bound pool) links `mip_heuristics_core` **privately**, for the exchange pool's `SolutionPool`, held behind a pointer: its headers include no HiGHS or mip-heuristics header and name no HiGHS type, and the original model reaches it as a HiGHS-free `OriginalModel` that the adapter builds (`to_original_model`).
- **One version**: `kVersion` in `src/version.h` is the one source the build reads. `project(VERSION)` reads it, and so do the package's version file (`SameMinorVersion` while 0.y) and the wheel (scikit-build-core's regex provider, which `mip_concurrent.__version__` reads back through `importlib.metadata`); `mip-concurrent --version` and `python -m mip_concurrent --version` print it (ctest `cli_version`, `tests/python/test_version.py`). A release also sets, by hand, `CITATION.cff`'s `version` and `date-released`, the README's `@software` BibTeX `version` and `docs/cpp.md`'s FetchContent `GIT_TAG` (`v<kVersion>`); ctest `version_sync` (label `docs`, `cmake/version_sync.cmake`) fails when the version in any of them differs from kVersion (it does not check the date).
- **Subproject mode**: not top level (`PROJECT_IS_TOP_LEVEL`), the project defines its two libraries, their install rules and the patched `highs::highs` alone; the executable, tests, lint and docs gates, bench tests, hooks and wheel go below the `return()`s. A new consumer-facing target goes above them, a development one below. The build's configure-only check (`tests/subproject`, target `mip_concurrent_subproject`) fails when the subproject defines another target or registers a test.
- **The installed package** is `mip_concurrent` (`find_package(mip_concurrent)`, `cmake/mip_concurrent-config.cmake.in`): `mip_concurrent::mip_concurrent` (the adapter, export name of `mip_concurrent_highs`), `mip_concurrent::race` beneath it (the same names as aliases in a subproject), the headers `api.h` and `highs_api.h` alone under `include/mip_concurrent`, and the patched `highs` package from the same prefix only (`find_dependency(highs ... NO_DEFAULT_PATH)`, which must carry `highs::mip_heuristics_core`). A header that `highs_api.h` or `api.h` comes to include is installed with them.
- **The C++ consumer** (`tests/consumer`, an example written to be read): the build installs this tree into `build/consumer/prefix` and builds the program against it with `find_package`, compiling each installed header from the prefix too (target `mip_concurrent_consumer`); ctest `cpp_consumer` (label `consumer`) only runs it on flugpl, checking its exit status, an optimal status and its objective within a relative 1e-9 (the winning seat decides the last printed digits); the `cpp_consumer_check_*` tests run that check on canned outputs. Neither runs under TSan. `tests/consumer` and `tests/subproject` are standalone projects the build configures, never `add_subdirectory`'d, so the single-root rule stands. The consumer's install copies every target with an install rule, so `_consumer_deps` holds each one the `mip-concurrent` executable does not already depend on: a new one goes there.
- **Bumping the pin**: have a commit on mip-heuristics' main tagged there (through the hub), set `MIP_HEURISTICS_TAG` to the tag and `MIP_HEURISTICS_SHA` to the commit's full SHA (`git ls-remote <repo> 'refs/tags/<tag>*'`: the `^{}` line for an annotated tag, else the plain one), run the clean/build/test blocks, and commit the bump alone, naming the mip-heuristics commits it takes in, with whatever the new pin makes the gate need. When the hub says not to wait for a tag, leave `MIP_HEURISTICS_TAG` empty (a full clone of the SHA) and re-pin to the tag once there is one. A changed patch there can move every benchmark here.
- **One ccache switch.** `MIP_CONCURRENT_CCACHE` sets the launcher for this project's targets and is passed down as `MIP_HEURISTICS_CCACHE` before the fetch; mip-heuristics sets the launcher for its own targets and HiGHS's from that. Pass further mip-heuristics options the same way, as normal variables set before `FetchContent_MakeAvailable`.
- Configure fails if the pin provides no `mip_heuristics_core` (a pin older than the core library), and the test target sets `LINK_LIBRARIES_ONLY_TARGETS`, so a missing target stops the build at generate time rather than after the HiGHS compile.
- HiGHS's source directory is read with `FetchContent_GetProperties(highs)`: mip-heuristics makes it available in its own directory scope, so `highs_SOURCE_DIR` is not otherwise set here.
- **This repository's HiGHS patch** is `cmake/highs_patch/apply_patch.cmake`, passed as `MIP_HEURISTICS_EXTRA_HIGHS_PATCHES` (mip-heuristics #172): mip-heuristics runs it after its own patch in the same FetchContent patch step, with the script's hash in the stamped command, so an edit re-patches. The step re-runs on every reconfigure, on an already patched tree. Follow mip-heuristics' `apply_patch.cmake` conventions: exact-string replacements anchored on upstream HiGHS text, each block keyed on the text it inserts and skipped when present, a fatal sanity check after each block. **Bump `PATCH_VERSION` whenever inserted text changes**: its marker is the banner line `mip-concurrent patch version N active` in `highsLogHeader`, a tree carrying another version fails with the clean-rebuild command, and configure fails if the fetched tree lacks the current marker (a pin without the hook). Check anchors against the patched tree under `build/_deps/highs-src`, not upstream v1.16.1.

## Python Module

- **`mip_concurrent.solve` is the C++ entry point, called from Python.** `python/core.cpp` fills `Options` from the keywords through one table (a keyword per flag, the flag's name with underscores, typed: no string round trip, no flag parser), reads the model with HiGHS and calls `solve(const Highs&)` from `highs_api.h`, the same race setup (`solve_race`) the executable's `solve_cli` runs; the Python side turns the result into dataclasses, and a highspy `Highs` model argument into a temporary MPS file (highspy's object belongs to its own HiGHS, which this module cannot take; duck-typed, written by a silent copy so the caller's object and its names stay as they were, and read back to check each column's integrality, which HiGHS's MPS writer before v1.16.1 can flip for an empty column; no highspy dependency, the smoke pins one to test it). **A new flag needs a keyword** in that table, setting what the parser sets: the smoke fails when `_core.keywords` and the flags of `--help` differ. A new result field goes in `python/core.cpp`'s dict and the dataclass together. Keep its parameter defaults the executable's (the smoke test checks the gaps). `on_incumbent` runs on the caller's thread: the race's callback only queues, and the waiting thread hands the queue over each poll.
- **The wheel** is scikit-build-core over this `CMakeLists.txt` with `MIP_CONCURRENT_PYTHON` on (pybind11 from the build requirements, position-independent code for every target, HiGHS's included) and `MIP_CONCURRENT_BUILD_TESTS` off (no Catch2, tests, lint or hooks), installing component `python` alone. `[tool.uv] package = false` stays: without it the hooks' `uv run ruff` would build the whole project into the lint venv.
- **The test build builds the wheel** (target `mip_concurrent_wheel`, `uv build` into `build/python`, from the sources the main tree fetched and patched, last), so its compile runs in the build step, not under a ctest timeout; `python_smoke` (label `python`) installs it into a clean venv with pytest and runs `tests/python`. Not under TSan.
- **`python/mip_concurrent/_core.pyi` is generated** by `pybind11-stubgen mip_concurrent._core` at the pinned pybind11 and stubgen versions, and the smoke fails when it is stale: regenerate it in `build/python/venv` (`build/python/venv/bin/python -m pybind11_stubgen mip_concurrent._core -o python`) whenever `python/core.cpp` changes a signature or docstring.
- `python/core.cpp` lies outside the tidy gate's `src/`, since only the wheel compiles it; format it with the venv's clang-format by hand.

## Documentation Site

- **Sphinx over `docs/`** (MyST, Furo with its defaults, sphinx-autoapi, sphinx-llms-txt, sphinxext-opengraph, and sphinxcontrib-pseudocode for the method page's `{pcode}` blocks, pseudocode.js and MathJax 3 vendored under `docs/_static`; `-W` does not see a broken block, so look at the rendered page), on cptp's template; `docs/conf.py` says how. The `docs` dependency group holds the tools: `uv run --only-group docs sphinx-build -W -b html docs build/docs/html`. It serves at https://spoorendonk.dk/mip-concurrent/.
- **Warning-free is gated**: ctest `docs_build` (label `docs`) runs the build with `-W -E` through `.venv`'s Python, and a Python without the group fails configure under `MIP_CONCURRENT_REQUIRE_LINT` (a warning otherwise, the test unregistered). `pre-push` never skips a push touching `docs/` or `README.md` as documentation-only, since they are the site's sources and `docs_build`, `results_pages` and `python_smoke` read them. `options_doc` (label `docs`) fails when `docs/options.md`'s help block differs from `mip-concurrent --help`; a new or changed flag refreshes it with `cmake --build build --target mip_concurrent_options_doc_update`.
- **The pages follow the group's README standard** (brain `areas/spoorendonk/readme-guide.md`): `docs/index.md` is the README from `<!-- docs:start -->`, its own light and dark figures put between the `<!-- figure:start -->`/`<!-- figure:end -->` markers; then `quickref`, `options`, `results`, `method` and the Python reference (autoapi over `python/mip_concurrent`'s public `__init__.py`, the private `_core` and its `.pyi` left out), in that sidebar order. User-facing pages only: `bench/README.md` and development material stay off the site, linked by absolute GitHub URL, as is every repository file that is not a page. No issue numbers, commit hashes or development status on the README, a page or `--help`. The README's examples run in `python_smoke` (`tests/python/test_readme.py`). **No results number is hand-written**: `bench/results_pages.py` writes the README's and `docs/results.md`'s tables between markers from the committed per-run rows (`bench/hard25/runs.csv`: each kept run's tree `runs.csv`, as `stages.py report` writes it, behind a leading `run` column, appended by `results_pages.py --add`; the pages show the run its `RUN` names) with the pinned harness's statistics, and ctest `results_pages` (label `docs`) fails when a page differs; a prose number the table shows points at the table instead.
- **The landing figure** is drawn by `docs/figures/make_race.py` from one race's output, its incumbent trace (its docstring has the commands: `mip-concurrent` on a downloaded MIPLIB instance, 16 threads, 600 s, and the instance's name, which must be its `INSTANCE`), the logos and favicon by the same script from fixed lanes and rungs (racers passing on what they find), its run without a race log drawing those alone; **the link cards** by `docs/figures/make_card.py` from the committed light figure (Inter, cairosvg through `uvx`): `race-card.png` (1200×627, the site's Open Graph image) and `github-card.png` (1280×640, the repository's social preview, uploaded by hand in its settings; redraw means re-upload). All committed; the docs build runs neither script. Redrawing changes the figure, so update the captions and alt text with it (`docs/index.md`'s and the README's) and redraw the cards.
- **Deploying**: `.github/workflows/docs.yml` runs by hand, on a `v*` tag, or on a push to main that touches what the site is built from (its `paths` list; a new source of the site goes there too), and both jobs are skipped while the repository is private, since a Pages site is public whatever the repository is. A tag deploys only once the `github-pages` environment allows `v*` tags (a repository setting, made when it goes public; the workflow's header says how).

## Testing (Catch2 v3)

- `TEST_CASE("name", "[tag]")` with `[tag]` filters, in `tests/`. Not GoogleTest.
- Instances come from HiGHS's own `check/instances/` in the fetched tree (path injected as the `INSTANCES_DIR` compile definition on `tests/instances.cpp` alone, read through `kInstancesPath`; configure fails if it is missing). Don't commit instance files.
- **No absolute path in a compile command or a generated source shared by many TUs**: `base_dir` does not rewrite a `-D` value or an `#include` string, so each fresh push-gate worktree would miss ccache on all of them. Put a path in one TU's `COMPILE_DEFINITIONS`; a generated source includes headers by name.
- Heuristic tests bound work by effort and a fixed seed, never by wall clock, so their outcome is the same under any load.
- Check a heuristic's solution against the `HighsLp` itself (its `a_matrix_`, bounds, integrality), never against the view the heuristic searched.
- `ctest --progress` collapses the running list. Don't remove it.
- **`[serial]` is a reserved tag** and the *last* resort for a timing-dependent test: `CMakeLists.txt` registers `[serial]` cases with `RUN_SERIAL TRUE` and everything else (`~[serial]`) in parallel; the two specs must partition the suite exactly. Prefer, in order: take the clock out of the fixture; assert the mechanism with a one-sided bound; only then tag it. **Never widen a constant** to stop a flake.
- **ctest's 120 s per-case timeout is a hang guard**, and a case's time alone can grow about 6x under parallel load. Keep each case to a few seconds alone: never repeat an identical solve within a case, and give a heavy instance a case of its own so ctest runs it beside the rest; never raise the timeout.
- Concurrency code is tested for its mechanism (versions, visibility, ordering of publish/pull), not for wall-clock outcomes.
- Concurrency tests carry `[race]` and must pass under ThreadSanitizer (Build & Test).
- A change to how the race's stop reaches HiGHS, or a new HiGHS solve path under it (an LNS sub-solve), is also stress-run before push: many short races at once on a bundled model (e.g. 60 parallel `egout --threads 10 --time-limit 5`, three rounds), counting hangs and crashes. A stop landing mid-root only happens under load, and TSan does not find a HiGHS state machine bug; turn what it finds into a timeless test (a log-line trigger, as the termination tests do).

## Development Workflow

```
plan (non-trivial) → implement → test → /code-review → push to main
```

**Review is mandatory before every push that changes code.** Run `/code-review` on the pending diff, fix or explicitly dismiss each finding (say why in the commit message or the issue), then push. Docs-only pushes are exempt from the review, not from its receipt: `pre-push` refuses a commit without one (Self-Review).

Nothing formats on save, and no hook formats for you. `pre-commit` *checks*: the format of every tracked C++ file with clang-format (`.venv/bin` first on PATH), and `ruff format --check` and `ruff check` over the tree (through `uv run`, which uses `.venv`); it fixes nothing, runs no tests and no clang-tidy. Run the fast test loop yourself before committing, and the full `ctest` (lint included) before pushing, or the push gate finds a clang-tidy finding only after its clean rebuild. Format with the venv's tools; don't hand-tune formatting:

```
.venv/bin/clang-format -i <files>                       # normalize in place
.venv/bin/clang-format --dry-run --Werror <files>       # check only
```

**Use the venv's clang tools, not PATH.** The pinned 22.1.8 pair lives in `.venv/bin`, the exact path `cmake/Lint.cmake` searches; a different major version formats differently and fails the `clang_format` ctest gate.

The hooks are **tracked in `.githooks/`** (`commit-msg`, `pre-commit`, `pre-push`, wcp's; see Hooks Are Files In This Repository) and are this repo's local CI: no GitHub runner gates anything (the docs workflow only deploys the site, Documentation Site; the weekly arm64 workflow is a check-up, Build & Test). `cmake -B build` points `core.hooksPath` at them (option `MIP_CONCURRENT_INSTALL_GIT_HOOKS`, ON), as does `wcp init`; by hand: `git config core.hooksPath .githooks`. `pre-push` checks linear history and the review receipt (Self-Review), then runs the `clean`/`build`/`test` blocks below in a fresh worktree outside the checkout, lint gates included. Of `.claude/`, only `settings.json` and `statusline.sh` are tracked.

**Do not `git push` while a timed benchmark is running**: `pre-push` runs a full rebuild from a clean tree (in its own worktree, so this checkout's `build/` is untouched), which loads every core and distorts the timings; `git config hooks.localCiCpus <list>` pins it to some CPUs. Commit freely; push when the machine is idle.

## Git Workflow

Trunk-based, linear history on main (enforced by a GitHub ruleset: no force push, linear history). Commit directly to main and push when local gates pass.

Feature branches are optional for larger changes: always branch from main (`git checkout main && git pull` first), never from another feature branch, keep them short-lived, and rebase or squash merge — no merge commits on main.

After a successful push:
- **Close any gh issue the work resolved**: `gh issue close <num> -c "<one-line note>"`, for every issue the push covers.
- **Delete the feature branch** if one was used: `git branch -d <branch>`, plus `git push origin --delete <branch>` if pushed.

## Hooks Are Files In This Repository

The git hooks live in `.githooks/` as ordinary shell scripts, committed like any other file. `wcp init` copies them there and points `core.hooksPath` at them; wcp installs no Claude Code hooks at all. The gate is those files and nothing else, so a clone without wcp installed is still gated — including the review receipt, which is a line of plain git the Self-Review section documents rather than anything wcp runs.

- **They are yours to read, and yours to edit.** Each hook carries a `# wcp:` line recording the digest of the bytes wcp wrote. That is what lets `wcp doctor` tell an edit you made from a version wcp has moved past: an untouched hook is refreshed silently, an edited one is left alone, and one that moved on both sides is reported rather than overwritten. Edit them when the project needs something different — and say so upstream if the default was wrong for everyone.
- **A clone is not gated until someone runs `wcp init` in it.** git clones neither a hooks directory nor local config, so the files arriving with the clone is not the same as git running them. `wcp doctor` reports an unset `core.hooksPath` as an error for exactly this reason.
- **They call no wcp.** A hook that shelled out to a missing tool would exit 127, which git reads as a refusal — so a machine without wcp could not commit, and could not commit the fix either. What the hooks do call is the project's own toolchain, and there they fail open and say so on stderr.
- **Never use `git push --no-verify` or `git commit --no-verify`** unless explicitly asked. A failing hook is a signal — fix the root cause, or change the hook deliberately and commit that.

## This Document Carries A Provenance Line

The comment at the top of this file is wcp's record of the bytes it wrote, in the same scheme the hooks use. `wcp doctor` reads it to tell an edit you made from a version wcp has moved past, and it is where this project's type is recorded — there is no `.wcp/` directory and no config file beside it.

**The prose is yours.** wcp writes this document once and never rewrites it unasked; edit it freely. When wcp adds or changes a section you have not edited, `wcp doctor` names it and `wcp init --interactive` offers it, one section at a time; answering `n` declines that version for good. Leave the top line in place, and the tooling stays able to tell your changes from its own.

## Running wcp

wcp is a command-line tool installed once per machine, outside any repository. The hooks never call it, so a machine without it is still gated.

```sh
uv tool install git+https://github.com/spoorendonk/wcp   # once per machine; @vX.Y.Z for a release
uv tool upgrade wcp                                       # to update an install without a tag
uv tool install --force git+https://github.com/spoorendonk/wcp@vX.Y.Z   # to move a tagged one
wcp --help                                                # the commands; `wcp <command> --help` for each one
```

- **Run `wcp doctor`** after pulling, after updating wcp, and before editing the hooks or this file. It changes nothing, and every finding names the command that fixes it. It exits 1 only when the gate does not work, e.g. `core.hooksPath` is unset, which is how every fresh clone starts until someone runs `wcp init` in it.
- **Files wcp wrote carry a `wcp:` provenance line**: `# wcp:` in each hook, and the comment at the top of this file. Edit the files when the project needs to, but leave that line in place. It is how `wcp doctor` tells your edits apart from a newer wcp version.
- **If `wcp` is not on PATH**, say so rather than installing it unasked. Installing it is a machine-wide change.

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

## Working Through Issues

A session's goal is often a list of issues (`wcp goal`). Work through them in the order given, one at a time:

1. **Issue check.** Read the issue and what it links. If it is clear and implementable, say so in one line and go on; this should be fast. If not, write a plan as a comment on the issue (plans go on issues, never in git) and work from it. If a later issue's plan changes an earlier one, re-plan then.
2. **Implement.**
3. **Gate and commit.** Run the project's gate (`## Build & Test`) and commit: a review reads commits, never uncommitted changes (`## Self-Review`).
4. **Review by one cold reviewer**: a fresh teammate or subagent running `/code-review` on the commits not yet pushed, never several reviewers in parallel. On findings, fix, gate, commit, and review again with a fresh reviewer. **At most two rounds**; the fix after the second is confirmed, not reviewed again (`## Self-Review`). Anything real left after that, or found out of scope, becomes its own issue. The bar for filing is a concrete failure scenario or a missing acceptance criterion; nits are fixed within the round or dropped.
5. **Record, push, close.** Record the review on a clean tree, push it with the commit (`## Self-Review`), and close the issue.

Without agent teams, implement in the session itself and review with a fresh subagent; the caps and the bar are the same.

**A hygiene goal** (`/goal Hygiene round …`, set by `wcp hygiene`) is a task, not a list of issues: work it from its note. Its findings are edits to existing issues or new issues labelled `tech-debt`; nothing is fixed inside the round, one cold reviewer checks the findings (at most two rounds), and the task ends with the summary comment its note specifies, whose first line is the marker wcp looks for.

## Self-Review

**Code you produced gets reviewed before it lands on main.** Run `/code-review`
on your own changes and act on what it finds; the review is not a formality you
report having done. The pre-push hook is the backstop, not the review.

**Then record the review, and push it with the commit**, or `pre-push` will
refuse the push:

```sh
git update-ref "refs/reviews/$(git rev-parse HEAD)" HEAD
git push --atomic origin HEAD "refs/reviews/$(git rev-parse HEAD)"
```

The receipt is a ref named by the reviewed commit, `refs/reviews/<sha>`, and it
travels with the push, so a CI step can check every commit that reaches the
trunk — including one pushed with `--no-verify`, or from a clone whose hooks
never ran. wcp's README has the step to paste into the project's CI.
`--atomic` lands the branch and its receipt together or not at all.

Plain git, on purpose. No wcp, no harness, nothing installed — so a reviewer on
any machine can write it, and a clone that has never heard of wcp is still able
to record a review and push. Every worktree of a clone sees the same receipts,
and each names one commit, so a review counts for that commit wherever it is
checked out and for nothing else.

**What it means, and what it does not.** It records that a review happened at
this commit — not what was reviewed. It carries exactly the trust of whoever ran
it, and it is a line anybody can write by hand; what it buys is that nobody can
push work no one has looked at *without noticing they are doing it*.

A later commit has no receipt, and the next push is refused again. That is
deliberate: a new commit is work nobody reviewed, including the commit that
fixes what the review found.

**The fix after the last round.** Reviews stop after two rounds, so the commit
that fixes the second round's findings gets no third review. That round's
reviewer reads the fix commit alone (`git show <sha>`) against its own
findings, and the receipt is recorded for the fix once it confirms they are
addressed. It looks for nothing new. What it does not confirm is taken out of
the fix, which makes a new commit: the same reviewer confirms that one before
its receipt is recorded, and what was taken out becomes its own issue.

**Record it only when the tree is clean.** With nothing new committed, a review
falls back to reading uncommitted changes — so a record written then names a
commit that does not contain what was read, and the push it clears is of work
nobody reviewed. Commit first, then review, then record. Untracked scratch files
do not matter; staged and unstaged changes to tracked files do.

## Working Rules

- **CLAUDE.md discipline.** When Claude gets something wrong, fix CLAUDE.md in the same commit. Keep it **forward-looking**: rules and current behaviour, not a change log.
- **Follow the agreed plan.** If a plan should change, stop and discuss — don't silently diverge. Implement everything specified; no TODO placeholders or stubs unless asked.
- **Match references exactly.** When implementing from a paper (ReXi, Local-MIP, FJ, LNS literature), no shortcuts that change behaviour. Where the reference is ambiguous, take a reading, implement it, and record the ambiguity in a comment beside the code.
- **Don't invent APIs.** Verify functions, options and callbacks exist in the pinned HiGHS before using them.
- **Don't ignore type errors.** If clang-tidy flags something, fix the root cause — don't suppress.
- **Performance matters.** Profile before micro-optimizing, but don't sacrifice perf for "clean code". Exchange overhead must stay far below 1% of solve time: the report's whole-exchange share, publishes, pool reads and lock waits included. The engine's adoption of a limit an import or cutoff improved (HiGHS's propagation, objective cliques and node pruning, the same work as after its own incumbents) is its own adoption share, outside that budget; watch it, but it is not exchange overhead.

## Code Hygiene Bar

- **Net LoC must go down** on a refactor.
- **No new abstraction with exactly one implementor.**
- **No O(n) scan** where an incremental structure already exists or is cheap to maintain.
- **Hot loops use flat `std::vector` plus index arrays.** No node-based containers on a per-node or per-step path.
- **`reserve()` known sizes.** No allocation inside a worker's inner loop.
- **Pass by `const&` or `std::span`.**
- **Delete dead code in the commit that orphans it.**
- **Shared state is explicit.** Every cross-thread structure documents its owner, who writes, who reads, and the memory ordering; relaxed atomics only where a stale read is provably harmless.

# Project

## Project Overview

Concurrent MIP solving: several diversified MIP solvers race the same model, exchange solutions and variable bounds through shared pools without a coordinator thread, and dedicated heuristic workers (local search, LNS) improve the shared solutions continuously. The design follows *Race, Exchange, Improve* (Mexi & Rehfeldt, [arXiv:2609.05954](https://arxiv.org/abs/2609.05954)).

The branch-and-bound engine is HiGHS, built with the heuristics of [mip-heuristics](https://github.com/Spoorendonk/mip-heuristics) compiled in. The engine is a dependency, not the project: nothing outside the worker adapter may name a HiGHS type or include a HiGHS header, so the engine can be replaced. The one link-time exception is mip-heuristics' `SolutionPool`, which the exchange pool holds privately behind a pointer (see CMake); the `mip_concurrent_public_headers` build target fails if a `mip_concurrent` header reaches for a HiGHS or mip-heuristics header. Worker-adapter headers are named `highs_*.h`; every other `src/*.h` is public and that target compiles it. **The C++ entry points** are `solve` in `highs_api.h`, over a `HighsModel` or a `Highs`, the one adapter header meant for callers; its options, result and callbacks live in the HiGHS-free `api.h`, which the race's own headers include. `Options` is every flag but the model path, `--help` and `--version`, defined once: the command line's `CliArgs` is an `Options` plus those three, the parser checks syntax and `validate` the ranges and combinations, so a flag and its option cannot drift.

## Boundaries

- **mip-heuristics is a dependency, never copied.** Code needed from it is consumed through its library targets, pinned to a commit. Changes it needs are filed as issues in that repository, limited to its own heuristic and build code, and must leave mip-heuristics working on its own at the head of main.
- **HiGHS is changed only through this repository's patch scripts**, applied after mip-heuristics' own patch. Never edit a fetched tree by hand.
- **All exchanged state lives in the original model's space** (solutions, objective values, bounds). Mapping into a worker's presolved space is the worker adapter's job.

## Build & Test

**`.githooks/pre-push` parses these three fenced blocks by tag** (`clean`, `build`, `test`) and runs them as the push gate, in a worktree at the tip of the pushed branch, with `.venv/bin` on PATH; it skips them for a push that changes only documentation. The weekly arm64 workflow (below) runs the same three after the `tools` block, all four read by tag too. Keep them executable as written and keep the tags.

```tools
# Lint tools, once per checkout.  `.venv/bin` is the exact path cmake/Lint.cmake
# searches; without it the gates are unregistered and ctest is green having
# linted nothing.  Made by uv: pre-commit's `uv run` replaces a venv uv did
# not create, dropping the tools.  3.10.12 is bench's minimum (configure).
uv venv --python '>=3.10.12' .venv
uv pip install --python .venv/bin/python clang-format==22.1.8 clang-tidy==22.1.8 ruff==0.16.3
# The docs site's tools, for the docs_build gate (Documentation Site).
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

The first configure clones mip-heuristics, HiGHS and Catch2 (all depth 1), and the first build compiles the whole HiGHS tree: about 85 s configure plus build on 32 threads (Ryzen 3950X, under other load) with no cache, about 15 s for a clean rebuild with a warm ccache, most of it the clones. Install ccache: the push gate rebuilds from a clean tree every time, and `MIP_CONCURRENT_CCACHE` (ON) routes every target, HiGHS's included, through it when it is on PATH. ccache hashes the absolute include paths, so it only hits for the same checkout path: a second worktree or clone starts cold unless ccache's `base_dir` is set to a directory above both. The push gate builds in a new worktree outside the checkout every time, so it starts cold too unless `base_dir` covers both (e.g. `ccache --set-config base_dir=$HOME`).

Fast inner loop without the two lint gates: `ctest --test-dir build -LE lint --output-on-failure`. `MIP_CONCURRENT_REQUIRE_LINT=ON` turns a missing or wrong-version clang tool into a configure failure instead of a warning; always set it.

**macOS** (arm64, Apple clang, libc++) builds and gates too, given an `nproc` on PATH for the blocks above (coreutils', or the group's shim) and a Python 3.10.12 or later for configure to find (`bench`'s minimum; configure fails without one, and `/usr/bin/python3` is 3.9): `.venv/bin` first on PATH supplies one, as the push gate has it. `docs/quickref.md` has a user's steps (Homebrew packages); keep it in step. Linux stays the reference, and nothing macOS needs may change Linux behaviour. `physical_cores()` and `available_memory_mb()` read `sysctl`/Mach there; the clang-tidy gate sets `SDKROOT` from `xcrun` (the pinned clang-tidy finds libc++'s headers only through it); an analyzer finding that only libc++ produces (its `std::expected` and `std::function` are misread) gets a site `NOLINT` naming that, never a check turned off; a test whose premise is HiGHS's Linux search path checks the premise and, under `__APPLE__` only, skips when it fails. Benchmarks, pinning and TSan are Linux-only.

**arm64 Linux** gates with the same three blocks, in an Ubuntu 24.04 container: on an Apple silicon Mac through [Lima](https://lima-vm.io/) (`brew install lima`), whose VM caps the cores, memory and disk; on an arm64 Linux host with any container runtime, from the `run` step on. 2 GB without swap is enough at 2 jobs, which the blocks' `nproc` gives in a 2-CPU VM, with about 300 MB to spare: give a VM with more CPUs more memory. Two bench cases skip there as they would anywhere: `DryRun` with fewer than 4 physical cores, `EndToEnd` without an unpatched HiGHS. The container gates commits, not the working tree (the checkout is mounted read-only and cloned), and keeps its ccache between runs:

```bash
# Once, from the checkout: the VM, and a container in it that outlives the VM's stops.
limactl create -y --name=mipc --cpus=2 --memory=2 --disk=30 --containerd=user --mount-only="$PWD" template:ubuntu-24.04
limactl start mipc
limactl shell --workdir / mipc nerdctl run -d --name gate -v "$PWD:/src:ro" ubuntu:24.04 sleep infinity
limactl shell --workdir / mipc nerdctl exec -it gate bash
# Once, in the container.
apt-get update && apt-get install -y g++-14 make cmake ccache git python3-dev pipx
PIPX_BIN_DIR=/usr/local/bin pipx install uv
git config --global --add safe.directory '*'
git clone /src /root/mip-concurrent && cd /root/mip-concurrent
#   then the tools block above.
# Each time: `limactl start mipc`, `nerdctl start gate`, `nerdctl exec` as above, then in the container
cd /root/mip-concurrent && git fetch && git checkout --detach origin/main   # the checkout's main, not GitHub's
export CC=gcc-14 CXX=g++-14 PATH="$PWD/.venv/bin:$PATH"
#   the clean, build and test blocks; and, back on the host,
limactl stop mipc
```

`.github/workflows/arm64.yml` checks this port weekly and by hand (`gh workflow run arm64.yml`): the `tools`, `clean`, `build` and `test` blocks above on main, CPU only, on GitHub's hosted `ubuntu-24.04-arm` runner. Nothing waits on it and a red run opens no issue: whoever sees it files or fixes. Never give it a push or pull_request trigger. It installs the container's apt packages above, less those the hosted image has: change the two together.

Ubuntu 24.04's default GCC 13 has no `<print>`, so configure refuses it. `docs/quickref.md` has a user's steps; keep it in step. `sysfs_cores` (`src/cli.h`) reads the core count from a sysfs tree, so a topology no gate machine has is tested on a canned one (`tests/test_cli.cpp`): a hybrid part's efficiency cores count like its performance cores.

**CUDA**: `MIP_CONCURRENT_CUDA` (`AUTO`, the default; `ON`; `OFF`) builds the fetched mip-heuristics with `MIP_HEURISTICS_CUDA`. `AUTO` turns it on when `CUDA_HOME` is exported, its `bin/nvcc` is CUDA 13 or later (what mip-heuristics' README is tested on; 13.0 fails on glibc 2.42), `nvidia-smi -L` lists a GPU (mip-heuristics builds for arch `native`; a `MIP_HEURISTICS_CUDA_ARCHITECTURES` other than `native` skips this) and CMake's CUDA compiler check passes on that nvcc; off otherwise, for the wheel (CPU-only) and under TSan. `ON` skips those checks and fails at configure only in mip-heuristics' own (`CUDA_HOME`, its `bin/nvcc`, a CUDA compiler; no version, no GPU), and at once with the wheel or TSan. Either way the compiler is `CUDA_HOME`'s nvcc (configure fails on another, given or cached), and a cached `MIP_HEURISTICS_CUDA` that disagrees fails configure (`-UMIP_HEURISTICS_CUDA`). Configure prints `CUDA: on (…)` or `CUDA: off (why)`, and caches the outcome as `MIP_CONCURRENT_CUDA_BUILD` for the bench manifest. A CUDA build's HiGHS defaults to mip-heuristics' long-lived GPU arm (a GPU FJ race and two CPU threads) where CUDA finds a device when its options are made, so its runs are not deterministic: the adapter starts every HiGHS run, LNS sub-solves and test fixtures included, from the CPU defaults (`cpu_long_lived`), and gives the GPU race back to the first MIP seat alone, without the CPU threads (`confine_gpu_arm`). A test fixture that solves with its own `Highs` calls `cpu_long_lived` too; `CUDA_VISIBLE_DEVICES=` gives a whole process the CPU defaults but breaks the cuPDLP-C tests. The push gate builds whichever way the pushing shell's `CUDA_HOME` decides, so gate a change to the GPU path with it exported.

ThreadSanitizer: `MIP_CONCURRENT_TSAN=ON` instruments every target, HiGHS included, so it needs a build directory of its own. Run the `[race]` tests there after any change to shared state; the push gate does not.

```bash
cmake -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DMIP_CONCURRENT_TSAN=ON
cmake --build build-tsan -j"$(nproc)" --target mip_concurrent_tests
setarch "$(uname -m)" -R build-tsan/mip_concurrent_tests "[race]"
```

`setarch -R` turns off address-space randomisation, without which TSan's runtime aborts with "unexpected memory mapping" on recent kernels; the TSan build's test discovery runs the binary the same way.

## Benchmarks

- **Every stage is measured on the smoke benchmark**: the 10 MIPFEAS instances of `bench/smoke/instances.txt` at 60 s, seeds 0 to 4 (the default), `--workers 8`, every arm in one results tree (`bench/results/smoke`): Stage 0's `vanilla` and `all`, then each stage's race arms, plus the newest stage's A/A control (`<stage>-aa`: its main arm from the same binary under a second label, at seed + 1000 so its noise includes what a seed changes), all interleaved per instance and seed in one session. **A stage's verdict is its paired interval**: `report`'s 95% interval (the harness's `paired`) of the paired per-instance primal-integral ratio must exclude 1 (no change), read against the A/A control's interval; an aggregate SGM difference alone decides nothing. **A stage is judged only on its own named pairs**, its entries in `COMPARISONS`, written before its runs. **The final run (`--suite final`: the 50 instances of `bench/final/instances.txt`, the smoke and feature lists plus 30 drawn, at the smoke settings but seeds 0 to 2, the ten arms `SUITES["final"]` lists: each stage's main arm, Stage 1's ablations, Stage 4's bound-sharing ablation and A/A twin, each earlier stage from its own build) runs once, at the last stage.** Don't change its list, arms or seeds without the hub; Stage 4's no-exchange ablations (`stage4-nosolx`, `stage4-noexchange`) are not in it: the design cites ReXi's Table 2 for them. Don't change the smoke list, limit, seeds or worker count between stages, and keep seed 0 among the seeds: the stages must line up row for row. The HiGHS arms run at the race's thread count (`stages.py --workers` + 2 = 10 threads, the race's `--threads`), so a single HiGHS and the race compare at equal threads; every solve runs alone (`--jobs 1`, the default), so don't raise `--jobs` for a run whose arms are compared. The HiGHS arms run HiGHS's defaults (#116: on v1.16 its parallel tree search on all its threads, `all`'s heuristics on the same pool); the race's seats stay single-threaded (`threads` 1, `parallel` off). Equal threads are not always equal busy threads (an ablation without heuristics keeps two fewer threads busy; a CUDA build's `all` that sees a device two more, mip-heuristics' long-lived CPU threads): the manifest records each arm's `busy_threads`, `run` measures every solve's CPU time, and `report` labels a pair whose arms differ; read such a pair's difference as including the CPU each arm had, and give a new arm that changes its busy threads the same label rather than padding it. **Hardware protocol** for a timed campaign: a host with at least `--workers` + 2 physical cores, `--pin` (one CPU per physical core, one solve at a time), turbo off, one kind of core (no hybrid parts); the manifest records cores, pinning and the frequency policy, and a tree keeps its pinning.
- **The hard run** (`--suite hard25`, #124) asks one question in the final run's place: `vanilla` against `stage4` at 16 threads (`--workers 14`), 600 s, seed 0, on the 25 MIPFEAS instances with the largest vanilla primal integral in mip-heuristics' headline run (`bench/select_instances.py hard25`, from that run's logs). The list leans towards the race by construction; say so with any result. Don't change its list, arms or settings without the hub.
- **The feature list** (`bench/feature/instances.txt`, `--suite feature`, into `bench/results/feature`) is measured with the smoke run's settings: 10 MIPFEAS instances chosen per feature (late first incumbent, general integers with nonzero lower bounds, big-M, symmetry, >10⁵ columns, proofs within 60 s), none on the smoke list, drawn by the executable rule of `bench/select_instances.py`. A stage is judged on both lists, each on its own named pairs; don't change either list or its settings between stages.
- **Tune constants only off both lists.** The LNS time limit and the LocalMIP and FJ efforts and patiences are `mip-concurrent` options (`HeuristicSettings`); their defaults change only on the held-out tuning list (`bench/tuning/instances.txt`, MIPFEAS instances on neither list, by the same rule; recipe in `bench/README.md`), never on the smoke or feature list, which then validate the change. A reference value (the paper's, or SCIP's where the paper is silent, such as ALNS's `minimprove` 0.01) is taken as the default untuned; the lists only check it.
- `bench/stages.py` runs and scores every arm. The HiGHS arms go through mip-heuristics' harness from the pinned dependency (`build/_deps/mip_heuristics-src/bench`), never copied into this repository; the race arms run `mip-concurrent`, whose incumbent trace (its live table's lettered rows, `<letter> <s> <objective> <dual bound> <gap> <nodes> <worker> <seat>`, or an older build's `incumbent <s> <objective> <worker>` lines) the report turns into the harness's `SolveResult`. A new stage adds its arms to `STAGE_ARMS` there (which gives its main arm an A/A twin) and the pairs it is judged on to `COMPARISONS`, and runs them into the same tree. `bench/README.md` has the commands, the functionality check, the parallelism and the final run's campaign time.
- **`bench/solve_trace.py` turns a race's log into the GAMS solve trace** the mipfeas benchmark scores. The benchmark carries a copy, so it stays one standard-library file that imports nothing of this project; a change to the live table's rows or the result lines changes it and `bench/stages.py`'s parser together. `bench/check_scorer.py` checks it, by hand, against the benchmark's own scorer, which is downloaded and never committed (`bench/README.md`, The benchmark's solve trace).
- The harness and `bench/stages.py` need Python 3.10.12 or later and the standard library only. The venv holds only the lint tools; `pyproject.toml` holds the wheel's build config (Python Module) and the tool config, nothing a script imports.
- `bench/test_stages.py` runs in ctest (label `bench`, `ctest --test-dir build -L bench`). Keep it to seconds: dry runs, refusals, hand-made logs, and at most HiGHS's bundled models at a few seconds' limit. Never solve a MIPLIB instance in a test.
- Results trees go under the gitignored `bench/results/`. Committed baselines are tables, not trees.
- Timed runs hold an exclusive `flock` on `$BENCH_LOCK` for their whole duration. Before starting one, check that no other session's timed benchmark is running.
- Metrics a harness change could supply belong in mip-heuristics' `analyze_results.py`, filed there as an issue. `bench/stages.py` computes only what that script does not yet report, and only with functions imported from the staged harness.
