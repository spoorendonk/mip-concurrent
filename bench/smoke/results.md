# Smoke results

One table per stage, from the smoke benchmark (`smoke/instances.txt`, 60 s, seed 0, `--jobs 1`, `--workers 8`; see `../README.md`). This is a preliminary signal, not a significance test: 10 instances, one seed. The full suite runs once, at the last stage (#30).

## Stage 0 and Stage 1 (2026-10-02)

Machine: Ryzen 5 5600H laptop, 6 cores / 12 threads, under the lock shared with the machine's other suites, otherwise idle. Binaries: vanilla HiGHS 1.15.1 (04024d7), patched HiGHS at mip-heuristics 13439ef, mip-concurrent 073b2be. `vanilla` and `all` are single-thread HiGHS. The `stage1` arms are races with 8 HiGHS seats, plus LocalMIP and FJ for `stage1`, so 10 threads against 1.

| arm | PI SGM | feasible | opt. found | opt. proven | time SGM [s] | wins vs all | losses vs all |
|---|---|---|---|---|---|---|---|
| vanilla | 0.4258 | 10 | 0 | 0 | 60.0 | 0 | 9 |
| all | 0.1584 | 10 | 1 | 0 | 60.0 | - | - |
| stage1 | 0.1057 | 10 | 1 | 0 | 60.0 | 7 | 1 |
| stage1-noexchange | 0.1425 | 10 | 1 | 0 | 60.0 | 5 | 1 |
| stage1-noheur | 0.1256 | 10 | 2 | 0 | 60.0 | 7 | 1 |

Primal integral per instance:

| instance | vanilla | all | stage1 | stage1-noexchange | stage1-noheur |
|---|---|---|---|---|---|
| CMS750_4 | 0.6562 | 0.0129 | 0.0143 | 0.0140 | 0.0140 |
| b1c1s1 | 0.2461 | 0.2509 | 0.1624 | 0.1962 | 0.2084 |
| comp21-2idx | 0.8713 | 0.5865 | 0.5975 | 0.6109 | 0.5514 |
| cvs16r128-89 | 0.9752 | 0.1094 | 0.0627 | 0.0856 | 0.0858 |
| graphdraw-domain | 0.0970 | 0.0348 | 0.0268 | 0.0375 | 0.0529 |
| neos-4300652-rahue | 0.8017 | 0.4913 | 0.0803 | 0.5085 | 0.1311 |
| nexp-150-20-8-5 | 0.7104 | 0.2547 | 0.1513 | 0.2082 | 0.2084 |
| ns1830653 | 0.3477 | 0.2433 | 0.2257 | 0.2238 | 0.2388 |
| rococoB10-011000 | 0.2533 | 0.2499 | 0.1844 | 0.1758 | 0.1409 |
| supportcase40 | 0.2912 | 0.1684 | 0.1378 | 0.1432 | 0.1380 |

What drove the differences:
- **Stage 0.** The mip-heuristics patch alone cuts PI SGM by 63% (0.426 to 0.158) and wins 9 of 10 instances on final objective. Most of that comes from finding good solutions early: CMS750_4 goes from 0.66 to 0.01, and cvs16r128-89 from 0.98 to 0.11.
- **Stage 1 against `all`.** PI SGM is 33% lower (0.158 to 0.106), with 7 wins and 1 loss on final objective. It lowers the primal integral on 8 of the 10 instances. On CMS750_4 (0.013 against 0.014) and comp21-2idx it is slightly worse. The race has ten times the threads, so this is the price of the parallelism as much as the design.
- **The exchange.** Compare `stage1-noexchange` with `stage1-noheur`: both have the same 8 HiGHS seats and no heuristic threads, and only the exchange differs. Exchange takes PI SGM from 0.143 to 0.126 (−12%). Nearly all of that is neos-4300652-rahue (0.51 to 0.13), where one seat's solutions carry the others. On rococoB10-011000 and comp21-2idx the exchange also helps; elsewhere the two arms are within noise.
- **The heuristic threads.** Compare `stage1-noheur` with `stage1`: LocalMIP and FJ take PI SGM from 0.126 to 0.106 (−16%), mostly on neos-4300652-rahue, b1c1s1 and nexp-150-20-8-5. They cost on rococoB10-011000 (0.141 to 0.184) and comp21-2idx (0.551 to 0.598), both noise-sized at one seed.
- **No arm proves optimality within 60 s.** The set was chosen to be still open at 60 s, so proofs are not what this smoke run measures.
