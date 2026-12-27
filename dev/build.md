# Build reference

Reference for changing the build, its dependencies, the hooks or a port. The commands every session needs are in `AGENTS.md`, Build & Test; the reasons behind a setting are in the comments of `CMakeLists.txt`.

## Tools and lint configuration

GCC 14 or later: GCC 13 has no `<print>`. Both clang tools are pinned to 22.1.8 in `.venv/bin`, the exact path `cmake/Lint.cmake` searches. With `-DMIP_CONCURRENT_REQUIRE_LINT=ON`, a missing tool, another major version or no Python with the docs group fails configure; without it configure only warns and leaves the `lint` tests and `docs_build` unregistered.

`.clang-format` and `.clang-tidy` stay identical to mip-heuristics': change them in both or neither.

## The hooks and the push gate

The hooks are self-contained shell scripts tracked in `.githooks/`, so any clone is gated by them, and they are the only gate: on GitHub a push runs nothing but the docs deploy, and `arm64.yml` is a weekly check-up. `cmake -B build` points `core.hooksPath` at them when it is unset (by hand: `git config core.hooksPath .githooks`). They are unedited copies, refreshed whole: what is this repository's own goes into a tagged block of `AGENTS.md` or into `.checking-tools`, not into a hook.

- `commit-msg` refuses a subject that is no Conventional Commit and warns of one over 72 characters.
- `pre-commit` formats the staged files (clang-format; ruff, with its safe fixes), then checks all tracked C++ and Python. No tests, no clang-tidy, and no mypy, which the project does not configure. Its clang-format is the `.checking-tools` version in a directory of its own, not `.venv`'s; without it a commit is refused, with the `uv` command that installs it.
- `pre-push` checks linear history and the review receipt, then runs the `clean`, `build` and `test` blocks of `AGENTS.md`, Build & Test, in a fresh worktree at the pushed commit (`.githooks/local-ci`). It reads the blocks by tag, and the weekly arm64 workflow reads those and `tools`. It skips the build for a docs-only push, but not for one that changes `AGENTS.md` or a path the `ci-code` block matches: the sources the docs gates read.
- `git config hooks.localCiCpus <list>` pins the push gate to those CPUs.

The tool versions are named in `.checking-tools`, the `tools` block and `cmake/Lint.cmake`: change them together.

On GitHub, a ruleset refuses force pushes and merge commits on `main`. Remotes are HTTPS.

## mip-heuristics and HiGHS

mip-heuristics is fetched at `MIP_HEURISTICS_SHA`, a full 40-character commit SHA, never a branch: shallowly through `MIP_HEURISTICS_TAG` when a tag peels to that commit, else in full by the SHA with the tag empty (a slower first configure). Configure fails if the fetched tree is not at the SHA, unless `FETCHCONTENT_SOURCE_DIR_MIP_HEURISTICS` points at a local checkout, and if the pin provides no `mip_heuristics_core`. Every other dependency is a shallow clone.

As a subproject it registers no tests, lint gates or hooks, and fetches and patches HiGHS itself. It provides:

- `highs` / `highs::highs`: HiGHS v1.16.1 with the heuristics compiled in.
- `mip_heuristics_core`: FJ, LocalMIP, `SolutionPool`, `SolutionSink` and `make_problem` over a caller-owned `HighsLp`; linking it also links `highs`.

Pass it options as normal variables set before `FetchContent_MakeAvailable`, as `MIP_HEURISTICS_CCACHE` is. It makes HiGHS available in its own directory scope, so read HiGHS's source directory with `FetchContent_GetProperties(highs)`.

### Bumping the pin

1. Have a commit on mip-heuristics' main tagged there, through the hub. If the hub says not to wait for a tag, leave `MIP_HEURISTICS_TAG` empty and re-pin to the tag once there is one.
2. Set `MIP_HEURISTICS_TAG` to the tag and `MIP_HEURISTICS_SHA` to the commit's full SHA (`git ls-remote <repo> 'refs/tags/<tag>*'`: the `^{}` line for an annotated tag, else the plain one).
3. Run the clean, build and test blocks.
4. Commit the bump alone, naming the mip-heuristics commits it takes in, with whatever the new pin makes the gate need, and announce it through the hub.

A changed patch there can move every benchmark here.

### This repository's HiGHS patch

`cmake/highs_patch/apply_patch.cmake` is passed as `MIP_HEURISTICS_EXTRA_HIGHS_PATCHES`. mip-heuristics runs it after its own patch in the same FetchContent patch step, with the script's hash in the stamped command, so an edit re-patches. The step re-runs on every reconfigure, on an already patched tree, so it must be idempotent:

- Follow mip-heuristics' `apply_patch.cmake` conventions: exact-string replacements anchored on upstream HiGHS text, each block keyed on the text it inserts and skipped when present, a fatal sanity check after each block.
- Check anchors against the patched tree under `build/_deps/highs-src`, not upstream v1.16.1.
- Bump `PATCH_VERSION` whenever inserted text changes. Its marker is the banner line `mip-concurrent patch version N active` in `highsLogHeader`: a tree carrying another version fails with the clean-rebuild command, and configure fails if the fetched tree lacks the current marker.

## Targets and packaging

- One root `CMakeLists.txt` defines every target and test (the lint tests in `cmake/Lint.cmake`), and a new source joins its target's explicit list there. Dependencies come through FetchContent, pinned to a tag or commit.
- `mip_concurrent` (the race, configuration, command line and pools) links `mip_heuristics_core` **privately** and its headers include no HiGHS header; `mip_concurrent_highs` is the adapter, and the executable and tests link both. The one link-time exception to keeping the engine inside the adapter is mip-heuristics' `SolutionPool`, which the exchange pool holds privately behind a pointer.
- **Subproject mode** (not `PROJECT_IS_TOP_LEVEL`): the project defines its two libraries, their install rules and the patched `highs::highs` alone. A consumer-facing target goes above the `return()`s in `CMakeLists.txt`, a development one below. `tests/subproject` (target `mip_concurrent_subproject`) fails when the subproject defines another target or registers a test.
- **The installed package** is `mip_concurrent` (`cmake/mip_concurrent-config.cmake.in`): `mip_concurrent::mip_concurrent` (the adapter, `mip_concurrent_highs`), `mip_concurrent::race` beneath it, the headers `api.h` and `highs_api.h` alone under `include/mip_concurrent`, and the patched `highs` package from the same prefix only. A header that either of those comes to include is installed with them.
- **The C++ consumer** (`tests/consumer`, an example written to be read): the build installs this tree into `build/consumer/prefix` and builds the program against it with `find_package`, compiling each installed header from the prefix too (target `mip_concurrent_consumer`). ctest `cpp_consumer` only runs it on flugpl, and `cpp_consumer_check_*` run its output check on canned outputs. Its install copies every target with an install rule, so `_consumer_deps` must hold each one the `mip-concurrent` executable does not already depend on.
- `tests/consumer` and `tests/subproject` are standalone projects the build configures, never `add_subdirectory`'d.
- A test target sets `LINK_LIBRARIES_ONLY_TARGETS`, so a missing target stops the build at generate time rather than after the HiGHS compile.

## The wheel

scikit-build-core over this `CMakeLists.txt` with `MIP_CONCURRENT_PYTHON` on (position-independent code for every target, HiGHS's included) and `MIP_CONCURRENT_BUILD_TESTS` off, installing component `python` alone. `[tool.uv] package = false` stays: without it a plain `uv run` in the checkout would build the whole project into the lint venv.

The test build builds the wheel (target `mip_concurrent_wheel`, into `build/python`, from the sources the main tree fetched and patched), so its compile runs in the build step and not under a ctest timeout. `python_smoke` (label `python`) installs it into a clean venv, `build/python/venv`, with pytest and runs `tests/python`. Neither the wheel nor the consumer runs under TSan.

The Python side turns a highspy `Highs` argument into a temporary MPS file, since highspy's object belongs to its own HiGHS. It is duck-typed (no highspy dependency; the smoke pins one to test it), written by a silent copy so the caller's object and its names stay as they were, and read back to check each column's integrality, which HiGHS's MPS writer before v1.16.1 can flip for an empty column.

## Releases

`kVersion` in `src/version.h` is the one version the build reads (CMake, the package's version file, the wheel, `--version`). A release also sets, by hand, `CITATION.cff`'s `version` and `date-released`, the README's BibTeX `version` and `docs/cpp.md`'s FetchContent `GIT_TAG` (`v<kVersion>`). ctest `version_sync` fails when a version differs; it does not check the date.

## ccache

Install ccache: the push gate rebuilds from a clean tree every time, and `MIP_CONCURRENT_CCACHE` (ON) routes every target through it, mip-heuristics' and HiGHS's included. ccache hashes absolute include paths, so another checkout, or the push gate's worktree outside this one, starts cold unless `base_dir` covers both: `ccache --set-config base_dir=$HOME`. `base_dir` does not rewrite a `-D` value or an `#include` string, hence the rule against absolute paths in compile commands.

## CUDA

`MIP_CONCURRENT_CUDA` (`AUTO`, the default; `ON`; `OFF`) builds the fetched mip-heuristics with `MIP_HEURISTICS_CUDA`.

- `AUTO` turns it on when `CUDA_HOME` is exported, its `bin/nvcc` is CUDA 13 or later (13.0 fails on glibc 2.42), `nvidia-smi -L` lists a GPU (skipped for a `MIP_HEURISTICS_CUDA_ARCHITECTURES` other than `native`) and CMake's CUDA compiler check passes. It is off otherwise, for the wheel and under TSan.
- `ON` skips those checks and fails at configure only in mip-heuristics' own, and at once with the wheel or TSan.
- The compiler is always `CUDA_HOME`'s nvcc. A cached `MIP_HEURISTICS_CUDA` that disagrees fails configure (`-UMIP_HEURISTICS_CUDA`).
- Configure prints `CUDA: on (…)` or `CUDA: off (why)`, and caches the outcome as `MIP_CONCURRENT_CUDA_BUILD` for the bench manifest.
- The push gate builds whichever way the pushing shell decides, so gate a change to the GPU path with `CUDA_HOME` exported.

A CUDA build's HiGHS defaults to mip-heuristics' long-lived GPU arm (a GPU FJ race and two CPU threads) where a device is found, so its runs are not deterministic. The adapter therefore starts every HiGHS run from the CPU defaults (`cpu_long_lived`) and gives the GPU race back to the first MIP seat alone, without the CPU threads (`confine_gpu_arm`). `CUDA_VISIBLE_DEVICES=` gives a whole process the CPU defaults but breaks the cuPDLP-C tests.

## macOS

arm64, Apple clang, libc++. It builds and gates with the same blocks, given an `nproc` on PATH (coreutils', or the group's shim) and a Python 3.10.12 or later: `.venv/bin` first on PATH supplies one, as the push gate has it. Linux stays the reference, and nothing macOS needs may change Linux behaviour. `docs/quickref.md` has a user's steps; keep it in step.

- `physical_cores()` and `available_memory_mb()` read `sysctl`/Mach there. The clang-tidy gate sets `SDKROOT` from `xcrun`, the only way the pinned clang-tidy finds libc++'s headers.
- An analyzer finding that only libc++ produces (its `std::expected` and `std::function` are misread) gets a site `NOLINT` naming that, never a check turned off.
- A test whose premise is HiGHS's Linux search path checks the premise and, under `__APPLE__` only, skips when it fails.
- Benchmarks, pinning and TSan are Linux-only.

## arm64 Linux

`.github/workflows/arm64.yml` runs the `tools`, `clean`, `build` and `test` blocks on main weekly and by hand (`gh workflow run arm64.yml`), CPU only. Nothing waits on it and a red run opens no issue: whoever sees it files or fixes. Never give it a push or pull_request trigger.

By hand the same blocks gate in an Ubuntu 24.04 container: on an Apple silicon Mac through [Lima](https://lima-vm.io/) (`brew install lima`), on an arm64 Linux host with any container runtime, from the `run` step on. 2 GB without swap is enough at 2 jobs, which `nproc` gives in a 2-CPU VM; give a VM with more CPUs more memory. Two bench cases skip there as they would anywhere: `DryRun` with fewer than 4 physical cores, `EndToEnd` without an unpatched HiGHS. The container gates commits, not the working tree, and keeps its ccache between runs. Its apt packages and the workflow's change together.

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
#   then AGENTS.md's tools block.
# Each time: `limactl start mipc`, `nerdctl start gate`, `nerdctl exec` as above, then in the container
cd /root/mip-concurrent && git fetch && git checkout --detach origin/main   # the checkout's main, not GitHub's
export CC=gcc-14 CXX=g++-14 PATH="$PWD/.venv/bin:$PATH"
#   the clean, build and test blocks; and, back on the host,
limactl stop mipc
```

Ubuntu 24.04's default GCC 13 has no `<print>`, so configure refuses it. `sysfs_cores` (`src/cli.h`) reads the core count from a sysfs tree, so a topology no gate machine has is tested on a canned one (`tests/test_cli.cpp`).
