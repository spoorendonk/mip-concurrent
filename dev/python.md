# The entry points: C++ API, flags and Python module

Where the C++ API and the options are defined, how the Python module mirrors the executable, and what a new flag, result field or signature must update. Read it before you add or change a flag, an option, a result field or the C++ API, or touch `python/`. How the wheel is built is in `dev/build.md`, The wheel.

```bash
# The wheel the build made (ctest -L python runs its suite in a clean venv).
uv run --no-project --with build/python/dist/mip_concurrent-*.whl python -c 'import mip_concurrent; print(mip_concurrent.solve("build/_deps/highs-src/check/instances/flugpl.mps", threads=2).objective)'
```

- **Entry points:** C++ is `solve` in `highs_api.h` (over a `HighsModel` or a `Highs`); options, result and callbacks live in the HiGHS-free `api.h`. `Options` is every flag but the model path, `--help` and `--version`, defined once: the parser checks syntax, `validate` the ranges and combinations.
- `mip_concurrent.solve` runs the same race setup (`solve_race`) as the executable. `python/core.cpp` fills `Options` from one keyword table.
- **A new flag needs a keyword** in that table, setting what the parser sets, with the executable's default; the smoke fails when the keywords and `--help` differ. Refresh `docs/options.md` too: `cmake --build build --target mip_concurrent_options_doc_update`. Help text, like the README and the docs pages, carries no issue number, commit hash or development status.
- A new result field goes in `python/core.cpp`'s dict and the dataclass together.
- **`python/mip_concurrent/_core.pyi` is generated**, and the smoke fails when it is stale. After a signature or docstring change in `python/core.cpp`: build, run `ctest --test-dir build -L python` (it installs the new wheel into `build/python/venv`, then fails on the stale stub), and then `build/python/venv/bin/python -m pybind11_stubgen mip_concurrent._core -o python`.
- `python/core.cpp` is outside the ctest lint gates (`src/` and `tests/`): only `pre-commit` checks its format, and nothing tidies it.
- `on_incumbent` runs on the caller's thread: the race's callback only queues.
