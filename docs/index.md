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
:alt: Sixteen horizontal lanes, one per worker, over 600 seconds: from 30 s on, a thick band passes from lane to lane through 14 orange dots, held in turn by five HiGHS seats, two LocalMIP and two LNS workers; after each change of lead, a column of rings shows the HiGHS seats importing the new best.

One race on `momentum1` (MIPLIB 2017), 16 threads for 600 s, a lane per
worker. An orange dot is a new best solution for the whole race, on the lane
of the worker that found it, and the thick band is the lead, passing between
HiGHS seats, LocalMIP and LNS workers; a grey dot is a solution a HiGHS seat
found that did not lead, a ring one it imported from the pool.
```

```{figure} figures/race-dark.svg
:figclass: only-dark
:align: center
:width: 640px
:alt: Sixteen horizontal lanes, one per worker, over 600 seconds: from 30 s on, a thick band passes from lane to lane through 14 orange dots, held in turn by five HiGHS seats, two LocalMIP and two LNS workers; after each change of lead, a column of rings shows the HiGHS seats importing the new best.

One race on `momentum1` (MIPLIB 2017), 16 threads for 600 s, a lane per
worker. An orange dot is a new best solution for the whole race, on the lane
of the worker that found it, and the thick band is the lead, passing between
HiGHS seats, LocalMIP and LNS workers; a grey dot is a solution a HiGHS seat
found that did not lead, a ring one it imported from the pool.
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
