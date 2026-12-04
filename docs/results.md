# Results

The race against stock HiGHS at equal threads, on the 25 `mipfeas` instances
with the largest primal integral of stock HiGHS in mip-heuristics' 600 s run.

- **Setup:** 600 s, seed 0, 16 threads on an AMD Ryzen 9 3950X (16 cores,
  pinned one CPU per core, turbo on); the race's first 16 portfolio entries
  (HiGHS v1.16.0 with mip-heuristics v0.1.12's heuristics and this
  repository's patch) against stock HiGHS v1.16.0 with `threads = 16`, its
  parallel tree search.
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
| Hardest `mipfeas` | 25 | 0.469 | [0.260, 0.848] | 10 / 12 / 3 | 13 / 6 | 15.8 / 3.0 |
<!-- results:end -->

A tie is an instance where neither found a solution. The list was picked for
HiGHS's poor showing, so the ratio leans towards the race and says nothing
about `mipfeas` as a whole.

<!-- per-instance:start -->
| Instance | Primal integral: race | HiGHS | First solution [s]: race | HiGHS |
|---|---|---|---|---|
| `app1-2` | 2.000 | 2.000 | - | - |
| `bnatt400` | 0.289 | 0.224 | 86.7 | 67.2 |
| `cryptanalysiskb128n5obj16` | 0.791 | 2.000 | 237.4 | - |
| `fhnw-binpack4-48` | 0.004 | 2.000 | 1.2 | - |
| `germanrr` | 0.248 | 0.190 | 72.1 | 50.6 |
| `gfd-schedulen180f7d50m30k18` | 2.000 | 2.000 | - | - |
| `momentum1` | 0.090 | 2.000 | 27.0 | - |
| `neos-1354092` | 2.000 | 2.000 | - | - |
| `neos-2746589-doon` | 0.115 | 1.235 | 34.6 | 367.6 |
| `neos-3024952-loue` | 0.136 | 0.249 | 0.1 | 74.5 |
| `neos-3656078-kumeu` | 2.000 | 2.000 | - | - |
| `neos-4532248-waihi` | 0.044 | 0.202 | 3.4 | 41.0 |
| `neos-5104907-jarama` | 2.000 | 2.000 | - | - |
| `ns1644855` | 0.536 | 2.000 | 0.2 | - |
| `ns1760995` | 0.216 | 2.000 | 1.7 | - |
| `ns1952667` | 2.000 | 2.000 | - | - |
| `peg-solitaire-a3` | 2.000 | 2.000 | - | - |
| `physiciansched3-3` | 1.215 | 0.730 | 362.1 | 213.7 |
| `radiationm40-10-02` | 2.000 | 2.000 | - | - |
| `rail01` | 2.000 | 2.000 | - | - |
| `rail02` | 2.000 | 2.000 | - | - |
| `square41` | 0.804 | 2.000 | 5.1 | - |
| `square47` | 0.746 | 2.000 | 8.2 | - |
| `supportcase19` | 2.000 | 2.000 | - | - |
| `supportcase22` | 2.000 | 2.000 | - | - |
<!-- per-instance:end -->

## Known issues

- Equal threads are not equal busy threads: HiGHS's parallel tree search kept
  far fewer of its 16 threads busy than the race (the table's last column), so
  the ratio includes the CPU each side used.
- The runs had turbo on, against the benchmark protocol's turbo off.

## Reproduce

```bash
# The hard run: both arms, 25 instances, in five chunks of five (about 1 h 40 min each).
bench/stages.py run --suite hard25 --pin --instances <chunk> --output <tree>
# Its report, which writes the per-run rows <tree>/runs.csv; the committed extract is a copy.
bench/stages.py report --suite hard25 --output <tree>
cp <tree>/runs.csv bench/hard25/runs.csv
# The tables on this page and the README, from bench/hard25/runs.csv.
bench/results_pages.py
```

The benchmark harness, its settings and the list's selection rule:
[`bench/README.md`](https://github.com/spoorendonk/mip-concurrent/blob/main/bench/README.md).
