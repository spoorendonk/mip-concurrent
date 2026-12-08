# Results

The race against stock HiGHS at equal threads, on the 25 `mipfeas` instances
with the largest primal integral of stock HiGHS in mip-heuristics' 600 s run.

- **Setup:** 600 s, seed 0, 16 threads on an AMD Ryzen 9 3950X (16 cores,
  pinned one CPU per core, turbo on) with an NVIDIA GeForce RTX 5070 Ti; the
  race's first 16 portfolio entries (HiGHS v1.16.1 with mip-heuristics'
  heuristics and this repository's patch, built with CUDA, so its first seat
  also ran mip-heuristics' GPU feasibility-jump race) against stock HiGHS
  v1.16.1 with `threads = 16`, its parallel tree search, which uses no GPU.
- **Metric:** the primal integral of each run over its first 600 s, as
  `mipfeas` defines it (see [Problem](index.md#problem)); the ratio is the
  race's over HiGHS's, paired by instance: the geometric mean of the
  per-instance ratios, each integral shifted by 0.001, with a 95% confidence
  interval (below 1: the race ahead).
- **Busy threads:** each run's CPU time over its wall time, the median over
  the instances.

<!-- results:start -->
| Instances | n | Primal-integral ratio | 95% CI | Better / tied / worse | Feasible: race / HiGHS | Busy threads: race / HiGHS |
|---|---|---|---|---|---|---|
| Hardest `mipfeas` | 25 | 0.316 | [0.168, 0.596] | 15 / 8 / 2 | 16 / 6 | 15.8 / 2.9 |
<!-- results:end -->

A tie is an instance where neither found a solution. The list was picked for
HiGHS's poor showing, so the ratio leans towards the race and says nothing
about `mipfeas` as a whole.

<!-- per-instance:start -->
| Instance | Primal integral: race | HiGHS | First solution [s]: race | HiGHS |
|---|---|---|---|---|
| `app1-2` | 0.920 | 2.000 | 164.3 | - |
| `bnatt400` | 0.400 | 0.232 | 119.9 | 69.5 |
| `cryptanalysiskb128n5obj16` | 0.853 | 2.000 | 255.9 | - |
| `fhnw-binpack4-48` | 0.007 | 2.000 | 2.0 | - |
| `germanrr` | 0.036 | 0.194 | 5.2 | 55.2 |
| `gfd-schedulen180f7d50m30k18` | 2.000 | 2.000 | - | - |
| `momentum1` | 0.050 | 2.000 | 14.8 | - |
| `neos-1354092` | 2.000 | 2.000 | - | - |
| `neos-2746589-doon` | 0.054 | 1.178 | 15.5 | 350.6 |
| `neos-3024952-loue` | 0.073 | 0.252 | 0.1 | 75.3 |
| `neos-3656078-kumeu` | 0.031 | 2.000 | 2.5 | - |
| `neos-4532248-waihi` | 0.109 | 0.206 | 2.4 | 42.4 |
| `neos-5104907-jarama` | 2.000 | 2.000 | - | - |
| `ns1644855` | 0.651 | 2.000 | 0.2 | - |
| `ns1760995` | 0.166 | 2.000 | 1.7 | - |
| `ns1952667` | 2.000 | 2.000 | - | - |
| `peg-solitaire-a3` | 2.000 | 2.000 | - | - |
| `physiciansched3-3` | 1.350 | 2.000 | 403.9 | - |
| `radiationm40-10-02` | 0.378 | 2.000 | 2.9 | - |
| `rail01` | 2.000 | 1.976 | - | 592.7 |
| `rail02` | 2.000 | 2.000 | - | - |
| `square41` | 0.642 | 2.000 | 5.1 | - |
| `square47` | 0.745 | 2.000 | 7.9 | - |
| `supportcase19` | 2.000 | 2.000 | - | - |
| `supportcase22` | 2.000 | 2.000 | - | - |
<!-- per-instance:end -->

## Known issues

- Equal threads are not equal busy threads: HiGHS's parallel tree search kept
  far fewer of its 16 threads busy than the race (the table's last column), so
  the ratio includes the CPU each side used.
- The race had a GPU and HiGHS did not, so the ratio includes the GPU too.
- The runs had turbo on, against the benchmark protocol's turbo off.
- HiGHS's runs were made a day or two before the race's, not interleaved with
  them; two of them, rerun after the race's, took about as long as the first
  time.

## Reproduce

```bash
# The hard run: both arms, 25 instances, in five chunks of five (about 1 h 40 min each).
bench/stages.py run --suite hard25 --pin --instances <chunk> --output <tree>
# Its report, which writes the per-run rows <tree>/runs.csv.
bench/stages.py report --suite hard25 --output <tree>
# Append them to the committed extract under a name of their own (it keeps earlier runs).
bench/results_pages.py --add <tree>/runs.csv --run <name>
# The tables on this page and the README, from the run results_pages.py's RUN names.
bench/results_pages.py
```

The benchmark harness, its settings and the list's selection rule:
[`bench/README.md`](https://github.com/spoorendonk/mip-concurrent/blob/main/bench/README.md).
