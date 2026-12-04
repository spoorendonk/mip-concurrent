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
:alt: Sixteen horizontal lanes, one per worker, on a log time axis from 10 to 600 seconds: a thick band passes from lane to lane through 14 orange dots, held in turn by five HiGHS seats, two LocalMIP and two LNS workers; the three largest dots fall between 30 and 32 s, a HiGHS seat's first solution and the two LNS workers' improvements on it, and the later dots are smaller, some only specks.

One race on `momentum1` (MIPLIB 2017), 16 threads for 600 s, a lane per
worker, time on a log scale. An orange dot is a new best solution for the
whole race, on the lane of the worker that found it, sized by how much it
improved on the one before; the thick band is the lead. A HiGHS seat finds
the first solution at 30 s, and within two seconds the two LNS workers,
starting from the shared best, improve it by a tenth between them; the lead
then passes between HiGHS seats, LocalMIP and LNS workers in ever smaller
steps.
```

```{figure} figures/race-dark.svg
:figclass: only-dark
:align: center
:width: 640px
:alt: Sixteen horizontal lanes, one per worker, on a log time axis from 10 to 600 seconds: a thick band passes from lane to lane through 14 orange dots, held in turn by five HiGHS seats, two LocalMIP and two LNS workers; the three largest dots fall between 30 and 32 s, a HiGHS seat's first solution and the two LNS workers' improvements on it, and the later dots are smaller, some only specks.

One race on `momentum1` (MIPLIB 2017), 16 threads for 600 s, a lane per
worker, time on a log scale. An orange dot is a new best solution for the
whole race, on the lane of the worker that found it, sized by how much it
improved on the one before; the thick band is the lead. A HiGHS seat finds
the first solution at 30 s, and within two seconds the two LNS workers,
starting from the shared best, improve it by a tenth between them; the lead
then passes between HiGHS seats, LocalMIP and LNS workers in ever smaller
steps.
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
