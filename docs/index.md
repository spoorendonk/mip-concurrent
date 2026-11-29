```{include} ../README.md
:relative-docs: docs/
:relative-images:
:end-before: <!-- docs/index.md puts the docs site's race figure here. -->
```

% Drawn by figures/make_race.py from a short race; one copy per colour mode.

```{figure} figures/race-light.svg
:figclass: only-light
:align: center
:alt: Eight step lines, one per HiGHS seat, falling from about 650 to under 300 within three seconds; 27 of their steps are marked as imports from another seat.

A race of eight HiGHS seats on `nexp-150-20-8-5` (MIPLIB 2017), its first
three and a half seconds: each seat's best objective over time. A hollow mark
is a solution the seat imported from the pool, a filled one a solution it
found; the thick line is the best any seat found.
```

```{figure} figures/race-dark.svg
:figclass: only-dark
:align: center
:alt: Eight step lines, one per HiGHS seat, falling from about 650 to under 300 within three seconds; 27 of their steps are marked as imports from another seat.

A race of eight HiGHS seats on `nexp-150-20-8-5` (MIPLIB 2017), its first
three and a half seconds: each seat's best objective over time. A hollow mark
is a solution the seat imported from the pool, a filled one a solution it
found; the thick line is the best any seat found.
```

```{include} ../README.md
:relative-docs: docs/
:relative-images:
:start-after: <!-- docs/index.md puts the docs site's race figure here. -->
```

```{toctree}
:hidden:

options
bench/README
autoapi/mip_concurrent/index
```
