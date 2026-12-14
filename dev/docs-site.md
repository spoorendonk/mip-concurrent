# The documentation site

Sphinx over `docs/`, served at https://spoorendonk.dk/mip-concurrent/. `docs/conf.py` says how it is put together; the `docs` dependency group in `pyproject.toml` holds the tools.

```bash
uv run --only-group docs sphinx-build -W -b html docs build/docs/html
```

## Gates (ctest label `docs`)

- `docs_build` builds with `-W -E` through `.venv`'s Python. A Python without the docs group fails configure under `MIP_CONCURRENT_REQUIRE_LINT`, and otherwise leaves the test unregistered with a warning. `-W` does not see a broken `{pcode}` block on the method page, so look at the rendered page.
- `options_doc` fails when `docs/options.md`'s help block differs from `mip-concurrent --help`. Refresh it with `cmake --build build --target mip_concurrent_options_doc_update`.
- `results_pages` fails when a results table differs from what `bench/results_pages.py` writes.
- `version_sync` is described in `dev/build.md`, Releases.

`pre-push` never skips a push touching `docs/`, `README.md` or `bench/README.md` as documentation-only, since these gates read them.

## Content

- The pages follow the group's README standard (`areas/spoorendonk/readme-guide.md` in the brain). `docs/index.md` includes the README from `<!-- docs:start -->`, its own light and dark figures in place of what the README has between `<!-- figure:start -->` and `<!-- figure:end -->`.
- User-facing pages only. `bench/README.md`, `dev/` and other development material stay off the site, linked by absolute GitHub URL, as is every repository file that is not a page.
- No issue numbers, commit hashes or development status on the README, a page or `--help`.
- The README's examples run in `python_smoke` (`tests/python/test_readme.py`).
- **No results number is hand-written.** `bench/results_pages.py` writes the README's and `docs/results.md`'s tables between markers from `bench/hard25/runs.csv` (`--add` appends a run; `RUN` names the run each arm shows). A prose number the table shows points at the table instead.

## Figures

All are committed, and the docs build runs neither script.

- `docs/figures/make_race.py` draws the landing figure from one race's output (its docstring has the commands; the instance must be its `INSTANCE`), and the logos and favicon. Without a race log it draws the logos and favicon alone.
- `docs/figures/make_card.py` draws the link cards from the committed light figure: `race-card.png` (the Open Graph image) and `github-card.png` (the repository's social preview, uploaded by hand in its settings).
- Redrawing the landing figure means updating its captions and alt text (`docs/index.md` and the README), redrawing the cards and uploading the GitHub one again.

## Deploying

`.github/workflows/docs.yml` runs by hand, on a `v*` tag, or on a push to main that touches its `paths` list; a new source of the site goes in that list. Its header has the repository settings it needs.
