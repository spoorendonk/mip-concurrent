# mip-concurrent

```{include} ../README.md
:relative-docs: docs/
:relative-images:
:start-after: <!-- docs:start -->
:end-before: <!-- figure:start -->
```

% Drawn by figures/make_race.py from a short race; one copy per colour mode.

```{figure} figures/race-light.svg
:figclass: only-light
:align: center
:width: 640px
:alt: Eight step lines, one per HiGHS seat, falling from about 650 to under 300 within three seconds; 27 of their steps are marked as imports from another seat.

Eight HiGHS seats racing `nexp-150-20-8-5` (MIPLIB 2017), the first three and
a half seconds: each seat's best objective over time. A hollow mark is a
solution the seat imported from the pool, a filled one a solution it found;
the thick line is the race's best.
```

```{figure} figures/race-dark.svg
:figclass: only-dark
:align: center
:width: 640px
:alt: Eight step lines, one per HiGHS seat, falling from about 650 to under 300 within three seconds; 27 of their steps are marked as imports from another seat.

Eight HiGHS seats racing `nexp-150-20-8-5` (MIPLIB 2017), the first three and
a half seconds: each seat's best objective over time. A hollow mark is a
solution the seat imported from the pool, a filled one a solution it found;
the thick line is the race's best.
```

```{include} ../README.md
:relative-docs: docs/
:relative-images:
:start-after: <!-- figure:end -->
```

```{toctree}
:hidden:

quickref
options
results
method
Python reference <autoapi/mip_concurrent/index>
```
