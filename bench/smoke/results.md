# Smoke results

From the smoke benchmark (`smoke/instances.txt`, 60 s, seed 0, `--workers 8`, `--jobs 1`; see `../README.md`), every arm in one tree. This is a preliminary signal, not a significance test: 10 instances, one seed. The full suite runs once, at the last stage (#30).

Every solve runs alone and at the same thread count. A race is 8 single-thread HiGHS seats plus one LocalMIP and one FJ thread (the `-noexchange` and `-noheur` arms drop the last two), and `vanilla` and `all` run HiGHS with `threads=10`. Single-solver HiGHS and the race are compared at equal threads.

## Stages 0, 1 and 2 (2026-10-03)

Machine: Ryzen 5 5600H laptop, 6 cores / 12 threads, under the lock shared with the machine's other suites, otherwise idle. Binaries:
- `vanilla`: HiGHS 1.15.1 (04024d7).
- `all`: patched HiGHS at mip-heuristics 13439ef, with this repository's patch version 2.
- `stage1` arms: mip-concurrent at f820039 (staged hash 8ac01344ecb7, byte-identical to the 073b2be binary of the first Stage 1 run).
- `stage2`: mip-concurrent at 5952ca3, patch version 3: the pool's cutoff and imports polled at every node, and the atomic stop.

| arm | PI SGM | feasible | opt. found | opt. proven | time SGM [s] | wins vs all | losses vs all |
|---|---|---|---|---|---|---|---|
| vanilla | 0.4228 | 10 | 0 | 0 | 60.0 | 2 | 7 |
| all | 0.2108 | 10 | 0 | 0 | 60.0 | - | - |
| stage1 | 0.0936 | 10 | 2 | 0 | 60.0 | 8 | 1 |
| stage1-noexchange | 0.1465 | 10 | 1 | 0 | 60.0 | 7 | 2 |
| stage1-noheur | 0.1427 | 10 | 1 | 0 | 60.0 | 7 | 3 |
| stage2 | 0.1163 | 10 | 2 | 0 | 60.0 | 8 | 1 |

Primal integral per instance:

| instance | vanilla | all | stage1 | stage1-noexchange | stage1-noheur | stage2 |
|---|---|---|---|---|---|---|
| CMS750_4 | 0.6504 | 0.1736 | 0.0148 | 0.0140 | 0.0135 | 0.0144 |
| b1c1s1 | 0.2418 | 0.2382 | 0.1455 | 0.2011 | 0.2077 | 0.1609 |
| comp21-2idx | 0.8686 | 0.4663 | 0.5967 | 0.6074 | 0.5469 | 0.5953 |
| cvs16r128-89 | 0.9752 | 0.0683 | 0.0626 | 0.0855 | 0.0856 | 0.0627 |
| graphdraw-domain | 0.0968 | 0.0805 | 0.0121 | 0.0461 | 0.0565 | 0.0127 |
| neos-4300652-rahue | 0.7930 | 0.4961 | 0.0774 | 0.5074 | 0.3493 | 0.4305 |
| nexp-150-20-8-5 | 0.7104 | 0.2314 | 0.1511 | 0.2093 | 0.2082 | 0.1513 |
| ns1830653 | 0.3465 | 0.3819 | 0.1788 | 0.2500 | 0.1821 | 0.2156 |
| rococoB10-011000 | 0.2519 | 0.2539 | 0.1648 | 0.1757 | 0.2267 | 0.1678 |
| supportcase40 | 0.2855 | 0.1451 | 0.1403 | 0.1354 | 0.1483 | 0.1575 |

Exchange overhead of `stage2`, per race: the HiGHS workers' time applying pool cutoffs and importing pool solutions, as a share of their run time. Polls of an unchanged pool, one atomic load each, are not timed. The publish path is not counted either: each new incumbent is checked against the original model and inserted into the pool. The median over the 10 instances is **0.0070%**, the maximum **0.044%**, far below the paper's 1% target.

What drove the differences:
- **Stage 0 at equal threads.** With 10 threads, the mip-heuristics patch cuts PI SGM by half (0.423 to 0.211) and wins 7 of 10 instances on final objective. Most of that comes from finding good solutions early: CMS750_4 goes from 0.65 to 0.17, and cvs16r128-89 from 0.98 to 0.07. `all` at 10 threads scores worse than it did single-threaded in the first run (0.158). It is slower to good solutions on CMS750_4 (0.013 to 0.174), ns1830653 and graphdraw-domain, and faster on comp21-2idx; one seed cannot say whether that is noise or a cost of HiGHS's threading.
- **Stage 1 against `all`, now at equal threads.** PI SGM is 56% lower (0.211 to 0.094), with 8 wins and 1 loss. The race beats a single HiGHS given the same 10 threads on 9 of 10 instances; only comp21-2idx is worse (0.60 against 0.47).
- **The exchange and the heuristic threads.**
  - The exchange: `stage1-noexchange` against `stage1-noheur` is 0.147 against 0.143, within noise in this run. In the first run the gap was 12%, nearly all of it on neos-4300652-rahue, where `stage1-noheur` scored 0.13 then and 0.35 now.
  - LocalMIP and FJ: `stage1-noheur` against `stage1` takes PI SGM from 0.143 to 0.094 (−34%), on neos-4300652-rahue, graphdraw-domain, b1c1s1 and rococoB10-011000.
- **Stage 2 against Stage 1: no gain on the smoke set.**
  - PI SGM is 0.116 against 0.094, the same 8 wins and 1 loss against `all`, and the same counts.
  - The difference is nearly all neos-4300652-rahue (0.43 against 0.08). Stage 1's seats 0 and 1 reached 2.43 at 7 s and 2.21 at 8.5 s; Stage 2's best stayed at 3.58 from 23 s to the limit. Excluding that instance, the two stages are 0.096 against 0.101.
  - Elsewhere Stage 2 is within ±0.04 of Stage 1 per instance: better on nothing measurable, slightly worse on b1c1s1, ns1830653 and supportcase40.
  - neos-4300652-rahue swings like this from run to run: across the two runs, the Stage 1 arms range from 0.08 to 0.51 on it.
  - Read as: the cheaper, node-level exchange costs almost nothing (0.007% median), and gains nothing measurable at 60 s on these 10 instances. Whether the cutoff helps proofs or longer runs is for the full suite (#30); no arm proves optimality within 60 s here, by the set's construction.
- **No arm proves optimality within 60 s.** The set was chosen to be still open at 60 s, so proofs are not what this smoke run measures.

The first run (2026-10-02, f820039) had the HiGHS arms single-threaded and is superseded by this one.
