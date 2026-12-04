# Results

The race against stock HiGHS at equal threads, on the 25 `mipfeas` instances
with the largest primal integral of stock HiGHS in mip-heuristics' 600 s run.

- **Setup:** 600 s, seed 0, 16 threads on an AMD Ryzen 9 3950X (16 cores,
  pinned one CPU per core, turbo on); the race's first 16 portfolio entries
  (HiGHS v1.16.0 with mip-heuristics v0.1.12's heuristics and this
  repository's patch) against stock HiGHS v1.16.0 with `threads = 16`, its
  parallel tree search.
- **Metric:** the primal integral of each run, as `mipfeas` defines it (see
  [Problem](index.md#problem)); the ratio is the race's over HiGHS's, paired by
  instance, its geometric mean with a 95% confidence interval (below 1: the race
  ahead).

<!-- results:start -->
| Instances | n | Primal-integral ratio | 95% CI | Better / tied / worse | Feasible: race / HiGHS |
|---|---|---|---|---|---|
| Hardest `mipfeas` | 25 | 0.469 | [0.260, 0.848] | 10 / 12 / 3 | 13 / 6 |
<!-- results:end -->

The 12 ties are instances where neither found a solution. The list was picked
for HiGHS's poor showing, so the ratio leans towards the race and says nothing
about `mipfeas` as a whole.

## Known issues

- The races ran on a build whose seats could return up to 323 s past the time
  limit; every run is scored cut at 600 s.

## Reproduce

```bash
# The hard run: both arms, 25 instances, in five chunks of five (about 1 h 40 min each).
bench/stages.py run --suite hard25 --pin --instances <chunk> --output <tree>
# Its report: the arms table and the paired comparison.
bench/stages.py report --suite hard25 --output <tree>
```

The benchmark harness, its settings and the list's selection rule:
[`bench/README.md`](https://github.com/spoorendonk/mip-concurrent/blob/main/bench/README.md).
