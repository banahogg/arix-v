# ARXP V1.5a: encoder-only improvements to frozen v1 (research)

Research only. The v1 bitstream, the decoder, the tracker, the probability
model, the public API, the goldens and every production encoder output
(v1, v1 FAST_DECODE, v2, auto) are unchanged. The levers below are
reachable only through the internal research hook `EncodeParams::v1_tuning`
(`src/pack.h`) and the research driver `arixv_arxp_v15a`. Every pack in
this note is a plain ARXP v1 pack with codec flags WARM, which the frozen
pre-v2 decoder (fa9ae12) and the current decoder both reproduce byte for
byte.

## Summary

Original ten packs at P = 1, 8 and 16, complete container bytes against
the locked v1 encoder. The primary cohort excludes Wicked. vk, bw and naga
were held out until the settings were locked.

| Bake-time policy | All 30 | Without Wicked (27) | Held-out (9) | Worst case vs V1 | Bake time vs V1 (P=1 / 8 / 16) |
|:--|--:|--:|--:|--:|--:|
| C1: one setting | −8.55% | −6.61% | −8.15% | +11.09% | 2.05× / 0.96× / 1.02× |
| **S2: smaller of C1 and C1h0** | **−8.95%** | **−7.60%** | **−8.16%** | **−1.18%** | **2.05× / 2.57× / 2.50×** |
| S3: S2 plus the locked v1 encode | −8.95% | −7.60% | −8.16% | −1.18% | 3.05× / 3.57× / 3.50× |
| V2 (provisional format) | −21.28% | −0.58% | −2.43% | | |
| auto today (V1 or V2) | −24.06% | −7.47% | −3.30% | | |
| auto with S2 as its v1 candidate | −25.71% | −11.56% | −8.31% | | |

- **Everything here is retained without a decoder change.** The output is
  frozen v1, so pre-v2 readers decode it. S2 alone (pure v1) matches
  today's v1/v2 auto without Wicked (−0.15% against auto) and beats it by
  5.03% on the held-out packs.
- **Dropped into auto, S2 saves 2.18% overall, 4.43% without Wicked and
  5.19% held-out** against today's auto. V1 is then chosen for 20 of 30
  original cases instead of 15. This needs no format or decoder change.
- **No case grows with S2.** Median per-case change is −6.99% (original)
  and −7.99% (held-out). The locked v1 encode never won as a third
  candidate, so S3 only costs time on this corpus.
- **Decode latency and memory stay close to V1.** Summed per-pack median
  decode time changes −9% to +3% per cohort and width. The worst case is
  +9.2% (sascha_slang, P = 8). Peak decode allocation rises 0.4–11.7%.
- **The gap to v2 on Wicked, 0ad and angle remains.** Copy-and-patch
  beats instruction copies with per-ID restoration on those packs by
  15–47%. Without Wicked, the warm research reference is 11.9% smaller
  than S2.

## Levers

The v1 encoder makes three choices that the decoder does not constrain:
which modules share a block, the coding order inside a block, and which
instruction runs to copy (`PlanBlock`). The research hook keeps the
production stage-1 count and size limit, the stage-2 byte target and
nearest-rounding cut, the block numbering, and the original module
indices. It changes only:

- **Literal costs** (`cost=1`). Production prices each instruction from a
  cold model of the module alone. With WARM, each structural member starts
  from the previous one's statistics. Copied instructions train the model
  exactly as coding them would (adapt mode). So the block's own model
  chain in coding order gives the coder's exact in-context literal cost,
  except for the copy flags. It replaces, rather than adds to, the
  production cost pass.
- **Copy threshold** (`bias`, millibits). A copy must beat its estimated
  net saving by this margin.
- **Candidate search** (`depth`, `pref`, `pmax`). Production tries the 8
  most recent n-gram matches. `pref` scans up to that many further index
  entries, taking up to `pmax` matches in modules the target already copied
  from, whose ID maps are warm.
- **Grouping** (`order=1`). Production builds the stage-2 forest from the
  whole-set plan, which can only copy from lower module indices. The
  corpus files are named by hash, so that order is arbitrary. `order=1`
  uses the v2 similarity forest instead (`bulk::SimilarityForest`).
- **Coding order** (`coding=1`). Production sorts each block by module
  index so the header can use the implicit order. `coding=1` keeps the
  forest DFS order and writes explicit positions, about 1–2 header bytes
  per module. At P = 1 the whole pack is one block, so this is the only
  layout change there.
- **Stage-1 hubs** (`hubs=1`). Production takes the modules most copied
  from in the whole-set plan. `hubs=1` takes those with the largest summed
  similarity edge weight to children. The count and size limit are the
  production ones. It skips the whole-set plan, which is about half of
  production v1 encode time at P > 1.
- **Per-block alternatives.** Each coded block is encoded under several
  planner knob sets and keeps the smallest payload. Stage-1 members decode
  to the same frames and roles under any plan, so blocks stay independent
  (`TestV15aResearch` checks the result never exceeds any single set).

Locked settings:

- `C1` = `order=1,coding=1,hubs=1,cost=1,bias=4000,pref=512,pmax=32`
  (depth 8).
- `C1h0` is C1 with production hubs.
- `S2` encodes both and keeps the smaller. At P = 1, or with fewer than
  four modules, there is no stage 1, so C1h0 equals C1 and is not encoded.

## Isolated levers (original 30 cases, vs V1)

From `ablation.csv` and `sweep1.csv`. These are bytes only. Times in the
parallel sweeps are not used.

| Variant | All | Without Wicked | P=1 | P=8 | P=16 | Median | Worst |
|:--|--:|--:|--:|--:|--:|--:|--:|
| cost=1 | −0.89% | −1.32% | −1.38% | −0.68% | −0.66% | −0.93% | −0.19% |
| bias=4000 | −0.25% | −0.31% | −0.28% | −0.16% | −0.32% | −0.28% | +0.02% |
| pref=512,pmax=32 | −2.98% | −1.59% | −6.04% | −1.71% | −1.58% | −1.08% | +0.11% |
| depth=32 | −2.13% | −1.43% | −4.16% | −1.38% | −1.11% | −1.23% | +0.37% |
| order=1 (grouping only) | −2.10% | −1.99% | 0.00% | −3.40% | −2.66% | −1.29% | 0.00% |
| coding=1 (production forest) | −1.56% | −0.46% | −4.83% | −0.38% | +0.10% | +0.16% | +1.32% |
| order=1,coding=1 | −5.74% | −4.28% | −9.15% | −4.96% | −3.57% | −3.58% | −0.08% |
| order=1,coding=2 (Prim order) | −5.67% | −3.31% | −8.84% | −4.78% | −3.79% | −2.63% | +2.81% |
| hubs=1 | +0.57% | −0.43% | 0.00% | −0.83% | +2.42% | 0.00% | +13.10% |
| **C1** | **−8.55%** | **−6.61%** | **−12.14%** | **−8.92%** | **−5.13%** | **−6.88%** | **+11.09%** |
| C1 without cost=1 | −8.00% | −5.61% | −11.20% | −8.46% | −4.83% | −5.73% | +11.14% |
| C1 without bias | −8.49% | −6.47% | −12.02% | −8.90% | −5.08% | −6.59% | +11.12% |
| C1 without pref | −6.98% | −6.04% | −10.28% | −7.42% | −3.73% | −6.38% | +12.33% |
| C1 without hubs (C1h0) | −7.90% | −6.15% | −12.14% | −6.78% | −5.35% | −5.91% | −0.83% |
| C1 without coding=1 | −6.44% | −5.13% | −7.10% | −7.77% | −4.60% | −5.51% | +11.75% |
| C1 without order=1 | −3.97% | −3.06% | −8.67% | −3.71% | −0.19% | −3.77% | +11.53% |
| C1max (depth=16, pref=pmax=1024) | −9.42% | −6.68% | −13.25% | −9.55% | −6.02% | −7.05% | +11.08% |

- **Grouping and coding order are the largest lever, and they need each
  other.** Similarity grouping with index order inside the block, or
  index-forest DFS order, each gives about a third of the combined gain.
- **`hubs=1` is unstable alone.** It saves 16% on Xenia P = 8 and loses 12%
  on Xenia P = 16. It is also the main bake-time saving, which pays for
  the second candidate in S2. The two hub rules win 31 and 8 of 39 cases.
- **`cost=1` corrects the planner's prices for WARM.** Uniform scaling of
  the production literal cost does not: 500‰ +30.3%, 700‰ +3.4%, 850‰
  +0.3%, 1200‰ +1.3%, 1500‰ +4.8%.

## Negative results

- **Literal cost scaling** (above). No scale helps on its own, and
  `lit=900`/`1100` alternatives on top of C1-like settings add 0.4 points.
- **WARM off** (`warm=0`): +1.20% alone, and C1-like settings lose 1.6
  points without it. It never won a case worth a candidate.
- **Per-block alternatives.** On a depth-16, pref-1024 base (−8.61%), adding
  bias 0/12000 gives −8.74%, production cost −8.67% and lit 900/1100
  −8.98%. Every alternative re-encodes every coded block, and on Wicked the
  block encode dominates. Choosing the hub rule per pack pays more for
  one extra encode: 0.4 points over C1 overall, 1.0 point without Wicked.
- **Deeper search.** Unbounded `pref` with depth 16 (C1max) adds 0.87 points
  over C1 but takes 4.1× V1 time at P = 8, almost all on Wicked. `pmax=64`
  (1.29×) gives −9.06% at P = 8 against C1's −8.92%.
- **Similarity Prim order** (`coding=2`) instead of forest DFS: worse
  (−5.67% vs −5.74%, worst +2.81%).
- **Negative bias** (taking copies the estimate calls unprofitable)
  changes nothing: the planner only keeps lengths with a positive
  estimate.

## Results (locked settings)

Pooled bytes, `final.csv`. Each width counts each pack once. warm5 is the
review's best-of-five warm research reference (ARXW, not decodable by any
public decoder).

| Cohort | V1 | FAST | V2 | auto | warm5 | C1 | S2 | S2 vs V1 | S2 vs auto |
|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| Original, P=1 | 1,225,855 | 1,249,068 | 931,488 | 899,612 | 749,450 | 1,077,093 | 1,077,093 | −12.14% | +19.73% |
| Original, P=8 | 1,376,934 | 1,406,035 | 1,082,995 | 1,067,639 | 840,655 | 1,254,128 | 1,250,993 | −9.15% | +17.17% |
| Original, P=16 | 1,432,251 | 1,462,983 | 1,161,844 | 1,097,035 | 927,097 | 1,358,713 | 1,345,728 | −6.04% | +22.67% |
| Original, all | 4,035,040 | 4,118,086 | 3,176,327 | 3,064,286 | 2,517,202 | 3,689,934 | 3,673,814 | −8.95% | +19.89% |
| Without Wicked, P=1 | 463,769 | 471,406 | 461,831 | 429,955 | 375,812 | 424,551 | 424,551 | −8.46% | −1.26% |
| Without Wicked, P=8 | 568,685 | 580,092 | 528,401 | 513,045 | 431,763 | 521,929 | 518,794 | −8.77% | +1.12% |
| Without Wicked, P=16 | 594,978 | 607,352 | 627,706 | 562,897 | 516,478 | 573,352 | 560,367 | −5.82% | −0.45% |
| **Without Wicked, all** | 1,627,432 | 1,658,850 | 1,617,938 | 1,505,897 | 1,324,053 | 1,519,832 | **1,503,712** | **−7.60%** | **−0.15%** |
| Held-out, all | 555,171 | 566,304 | 541,653 | 536,867 | 440,994 | 509,902 | 509,865 | −8.16% | −5.03% |

Per case (S2 vs V1): median −6.99% original, −7.99% held-out; worst
−1.18% (original) and −1.10% (held-out); best −25.54% (0ad P = 1). Against
auto, S2 is smaller in 20 of 30 original cases and larger by up to 47% on
Wicked.

| Pack | P | V1 | FAST | V2 | auto | warm5 | C1 | C1h0 | S2 | S2 vs V1 | S2 vs auto |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 0ad | 1 | 59,525 | 60,060 | 31,080 | 31,080 | 27,804 | 44,322 | 44,322 | 44,322 | −25.54% | +42.61% |
| 0ad | 8 | 61,330 | 62,345 | 39,668 | 39,668 | 35,002 | 53,934 | 52,332 | 52,332 | −14.67% | +31.92% |
| 0ad | 16 | 68,518 | 69,295 | 43,233 | 43,233 | 37,776 | 59,293 | 60,641 | 59,293 | −13.46% | +37.15% |
| angle | 1 | 20,333 | 20,556 | 17,109 | 17,109 | 14,569 | 19,880 | 19,880 | 19,880 | −2.23% | +16.20% |
| angle | 8 | 26,845 | 27,535 | 19,079 | 19,079 | 16,665 | 23,223 | 25,159 | 23,223 | −13.49% | +21.72% |
| angle | 16 | 27,403 | 27,906 | 20,607 | 20,607 | 17,373 | 23,773 | 26,785 | 23,773 | −13.25% | +15.36% |
| lumos | 1 | 80,111 | 81,356 | 84,131 | 80,111 | 70,143 | 76,911 | 76,911 | 76,911 | −3.99% | −3.99% |
| lumos | 8 | 121,747 | 123,465 | 107,868 | 107,868 | 93,347 | 120,909 | 120,308 | 120,308 | −1.18% | +11.53% |
| lumos | 16 | 125,315 | 127,101 | 139,370 | 125,315 | 124,741 | 123,573 | 124,280 | 123,573 | −1.39% | −1.39% |
| quake3e | 1 | 8,744 | 8,968 | 8,442 | 8,442 | 7,029 | 8,133 | 8,133 | 8,133 | −6.99% | −3.66% |
| quake3e | 8 | 13,372 | 13,806 | 13,350 | 13,350 | 10,721 | 13,774 | 12,842 | 12,842 | −3.96% | −3.81% |
| quake3e | 16 | 13,743 | 14,227 | 15,226 | 13,743 | 11,494 | 12,783 | 13,413 | 12,783 | −6.99% | −6.99% |
| sascha_glsl | 1 | 64,487 | 65,840 | 69,705 | 64,487 | 56,363 | 60,315 | 60,315 | 60,315 | −6.47% | −6.47% |
| sascha_glsl | 8 | 72,432 | 74,290 | 74,394 | 72,432 | 60,704 | 66,358 | 67,297 | 66,358 | −8.39% | −8.39% |
| sascha_glsl | 16 | 73,617 | 75,772 | 77,294 | 73,617 | 63,732 | 69,302 | 68,087 | 68,087 | −7.51% | −7.51% |
| sascha_hlsl | 1 | 58,234 | 59,430 | 62,064 | 58,234 | 49,432 | 53,721 | 53,721 | 53,721 | −7.75% | −7.75% |
| sascha_hlsl | 8 | 63,515 | 65,271 | 68,065 | 63,515 | 53,473 | 59,218 | 60,034 | 59,218 | −6.77% | −6.77% |
| sascha_hlsl | 16 | 65,045 | 67,050 | 71,272 | 65,045 | 53,018 | 61,903 | 61,371 | 61,371 | −5.65% | −5.65% |
| sascha_slang | 1 | 67,587 | 69,031 | 65,744 | 65,744 | 53,125 | 63,700 | 63,700 | 63,700 | −5.75% | −3.11% |
| sascha_slang | 8 | 73,565 | 75,311 | 72,100 | 72,100 | 57,157 | 68,662 | 68,940 | 68,662 | −6.66% | −4.77% |
| sascha_slang | 16 | 75,067 | 77,105 | 76,150 | 75,067 | 60,098 | 71,945 | 70,931 | 70,931 | −5.51% | −5.51% |
| skia | 1 | 59,584 | 60,895 | 68,497 | 59,584 | 52,248 | 55,074 | 55,074 | 55,074 | −7.57% | −7.57% |
| skia | 8 | 62,779 | 64,536 | 71,623 | 62,779 | 54,215 | 56,843 | 58,275 | 56,843 | −9.46% | −9.46% |
| skia | 16 | 63,429 | 65,342 | 73,777 | 63,429 | 55,837 | 58,756 | 59,677 | 58,756 | −7.37% | −7.37% |
| wicked | 1 | 762,086 | 777,662 | 469,657 | 469,657 | 373,638 | 652,542 | 652,542 | 652,542 | −14.37% | +38.94% |
| wicked | 8 | 808,249 | 825,943 | 554,594 | 554,594 | 408,892 | 732,199 | 747,783 | 732,199 | −9.41% | +32.02% |
| wicked | 16 | 837,273 | 855,631 | 534,138 | 534,138 | 410,619 | 785,361 | 788,572 | 785,361 | −6.20% | +47.03% |
| xenia | 1 | 45,164 | 45,270 | 55,059 | 45,164 | 45,099 | 42,495 | 42,495 | 42,495 | −5.91% | −5.91% |
| xenia | 8 | 73,100 | 73,533 | 62,254 | 62,254 | 50,479 | 59,008 | 70,543 | 59,008 | −19.28% | −5.21% |
| xenia | 16 | 82,841 | 83,554 | 110,777 | 82,841 | 92,409 | 92,024 | 81,800 | 81,800 | −1.26% | −1.26% |
| vk | 1 | 113,810 | 116,333 | 117,572 | 113,810 | 96,384 | 106,464 | 106,464 | 106,464 | −6.45% | −6.45% |
| vk | 8 | 129,762 | 132,286 | 125,422 | 125,422 | 103,134 | 118,647 | 121,920 | 118,647 | −8.57% | −5.40% |
| vk | 16 | 135,959 | 138,734 | 133,188 | 133,188 | 112,465 | 122,251 | 128,610 | 122,251 | −10.08% | −8.21% |
| bw | 1 | 18,614 | 19,007 | 19,168 | 18,614 | 15,116 | 17,485 | 17,485 | 17,485 | −6.07% | −6.07% |
| bw | 8 | 24,685 | 25,275 | 22,674 | 22,674 | 17,822 | 21,510 | 22,821 | 21,510 | −12.86% | −5.13% |
| bw | 16 | 23,359 | 23,997 | 23,829 | 23,359 | 18,492 | 23,140 | 23,103 | 23,103 | −1.10% | −1.10% |
| naga | 1 | 34,375 | 34,565 | 31,870 | 31,870 | 24,824 | 31,630 | 31,630 | 31,630 | −7.99% | −0.75% |
| naga | 8 | 36,579 | 37,253 | 33,322 | 33,322 | 26,262 | 33,372 | 34,536 | 33,372 | −8.77% | +0.15% |
| naga | 16 | 38,028 | 38,854 | 34,608 | 34,608 | 26,495 | 35,403 | 36,266 | 35,403 | −6.90% | +2.30% |

### Bake time

Single core (`taskset -c 2`, Ryzen 5950X), under the perf lock, one variant
per process. These are encode-only wall seconds summed over packs: no file
I/O and no verification. A search counts every encode it attempts. V1 is
the locked encoder in the same binary.

| Cohort | P | V1 | C1 | C1h0 | S2 | S3 | C1 / V1 | S2 / V1 | S3 / V1 |
|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| original | 1 | 5.18 | 10.60 | (not run) | 10.60 | 15.78 | 2.05 | 2.05 | 3.05 |
| original | 8 | 9.51 | 9.14 | 15.26 | 24.40 | 33.90 | 0.96 | 2.57 | 3.57 |
| original | 16 | 9.13 | 9.32 | 13.47 | 22.79 | 31.93 | 1.02 | 2.50 | 3.50 |
| held-out | 1 | 0.33 | 0.65 | (not run) | 0.65 | 0.98 | 1.98 | 1.98 | 2.98 |
| held-out | 8 | 0.55 | 0.75 | 0.73 | 1.48 | 2.03 | 1.37 | 2.71 | 3.71 |
| held-out | 16 | 0.56 | 0.77 | 0.81 | 1.58 | 2.13 | 1.39 | 2.84 | 3.84 |

Wicked is 81–85% of every column. For scale, at P = 8 the review measured
3.70 s for the v2 encoder and 6.41 s / 33.27 s for one / five warm
candidates (different run, different binary). Today's auto runs the v1
and v2 encoders. With S2 as its v1 candidate, auto would take about
24.4 + 3.7 s at P = 8 instead of 9.5 + 3.7 s.

Planner frontier at P = 8 (original ten, same timing method):

| Setting | Bytes vs V1 | Time vs V1 |
|:--|--:|--:|
| order=1,coding=1 | −4.96% | 1.02× |
| + cost=1, bias=4000 | −5.39% | 1.04× |
| + hubs=1 | −7.42% | 0.51× |
| + depth=32 (production hubs) | −6.61% | 1.57× |
| + hubs=1, pref=512, pmax=32 (**C1**) | −8.92% | 0.96× |
| + hubs=1, pref=1024, pmax=64 | −9.06% | 1.29× |
| + hubs=1, depth=16, pref=1024, pmax=64 | −9.15% | 1.38× |
| + hubs=1, depth=16, pref=pmax=1024 (C1max) | −9.55% | 4.14× |

### Decode latency and memory

Review harness `compare.cpp`, production `arixv_pack_*` path, Ryzen cores
0–15, workers min(P, 16), 13 timed runs after one warm-up, rotation order.
Every run is checked byte for byte. Sums of per-pack medians in ms. Peak
is additional live bytes through global `new` in a separate 3-run pass.

| Cohort | P | V1 | FAST | V2 | warm5 | S2 pick | S2 / V1 sum | Median S2 / V1 | Worst S2 / V1 | Peak KiB V1 → S2 |
|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| original | 1 | 525.0 | 453.3 | 97.8 | 150.6 | 507.3 | 0.966 | 0.969 | 1.007 | 40,392 → 42,423 |
| original | 8 | 87.6 | 76.8 | 35.1 | 47.4 | 89.2 | 1.019 | 1.015 | 1.092 | 27,347 → 29,346 |
| original | 16 | 63.9 | 53.4 | 30.4 | 40.0 | 57.9 | 0.906 | 1.010 | 1.043 | 36,235 → 39,519 |
| held-out | 1 | 53.6 | 48.4 | 16.3 | 28.1 | 50.0 | 0.934 | 0.969 | 0.991 | 3,471 → 3,485 |
| held-out | 8 | 9.1 | 8.5 | 4.6 | 6.9 | 9.2 | 1.009 | 0.988 | 1.027 | 2,815 → 3,006 |
| held-out | 16 | 5.2 | 4.9 | 3.6 | 5.2 | 5.3 | 1.027 | 1.013 | 1.039 | 4,088 → 4,565 |

Copies decode at about the speed of the literal instructions they
replace (train-through runs the model), so latency follows the layout.
The original P = 16 sum falls 9%, mostly from Wicked (41.4 → 35.8 ms).

### Parallelism

The grouping keeps the production stage-1 count, stage-1 size limit,
stage-2 byte target and cut rule. Only which modules sit together changes.
For the S2 pick against V1:
- stage-2 block counts differ by −1 to +2;
- the modelled critical path (largest stage-1 block plus a largest-first
  schedule of stage-2 bytes on P workers) has a median ratio of 1.00
  (P = 8) and 1.02 (P = 16), ranging 0.84–1.16;
- the largest block grows by up to 26%;
- stage-1 bytes fall (median 0.94 original P = 8, 0.70–0.79 held-out).

The measured decode times above are the check: no per-case regression
above 9.2%.

## Verification

- **Production unchanged.** The default CLI's v1, v1 `--fast-decode`, v2
  and auto outputs are byte-identical to the review's packs for all 39
  cases. Goldens and `ctest` pass at every preset (below).
  `TestV15aResearch` checks that default `V1Tuning` reproduces the locked
  encoder.
- **Deterministic.** Every research pack was encoded twice (`--det`) with
  identical bytes. Bake-time runs in separate processes reproduced the same
  sizes.
- **Decodable by the frozen and current decoders.** The driver decodes each
  pack with the current `arixv_pack_decode`. All 117 research packs (C1,
  C1h0 and S3 × 39) unpack byte-exact with the fa9ae12 CLI.
- **Tests.** `pack_test` has `TestV15aResearch`. It covers every lever and
  per-block alternatives at P = 1/2/4/8, warm and cold, on golden-derived
  and synthetic sets (duplicates, swapped modules). It checks round trips
  through both decode paths, version and codec bytes, the implicit-order
  flag, unchanged stage-1 counts, and that alternatives never lose to a
  single knob set. `arxp_v15a_test_p{1,8}` run the driver (with `--det`) on
  golden packs in the research build.

- **Presets and fuzzing.** `ctest` passes at default, release, asan, tsan
  and decoder-only, with `-DARIXV_BUILD_PACK=OFF` (exports only the 1.0
  symbols) and in the research build (28 tests). Coverage-guided fuzz-smoke
  is clean at 120 s × 32 jobs per harness. Those harnesses drive the
  production encoder, not the research hook.
- **Reproducible.** A second run of the `sweep` step reproduced all 1,050
  byte results of the first.

## Limitations

- **This does not close the v1–v2 gap on the packs where v2 wins.** These
  are Wicked, 0ad, angle, and lumos/xenia at P = 8. v1 copies restore every
  ID with a map/delta/explicit choice. The bulk format's remapped spans are
  much cheaper there.
- **P = 1 bake time doubles.** The warm cost pass, similarity forest and
  `pref` scan run on top of what v1 did. At P > 1, `hubs=1` removes the
  whole-set plan and C1 costs about what V1 does.
- **`hubs=1` needs the second candidate.** Without it, two original cases
  grow (Xenia P = 16 +11.1%, quake3e P = 8 +3.0%).
- **Tuned on the original ten packs.** Settings were picked on them; the
  held-out cohort agrees (−8.16%), but three packs is a small check.
- **FAST_DECODE not studied.** `cost=1` is exact only in adapt mode.
- **One machine.** Timings are descriptive, from one quiet run.
  Background load and boost vary. Review figures quoted for v2 and warm
  bake times come from a different run.

## Reproduce

From the repository root, with the corpus and review evidence of the main
checkout (`ARIXV_DATA`, `ARIXV_REVIEW`), the pinned grammar for `ctest`,
and the review's `compare.cpp`:

```bash
scripts/bench/arxp_v15a.sh build      # build/rel (Release, research) + fa9ae12 CLI
scripts/bench/arxp_v15a.sh sweep      # lever sweeps and ablation (bytes)
scripts/bench/arxp_v15a.sh final      # locked settings, --det, writes build/v15a/out
scripts/bench/arxp_v15a.sh frozen     # fa9ae12 decodes every research pack
scripts/bench/arxp_v15a.sh bake       # pinned single-core encode timings
scripts/bench/arxp_v15a.sh decode     # decode latency + peak memory
scripts/bench/arxp_v15a.sh report     # build/v15a/report.md
```

`JOBS` sets the parallel jobs of `sweep` and `final` (byte results do not
depend on it). Single runs: `build/rel/arixv_arxp_v15a run --det --best S2 --variant
C1:order=1,coding=1,hubs=1,cost=1,bias=4000,pref=512,pmax=32 --variant
C1h0:order=1,coding=1,cost=1,bias=4000,pref=512,pmax=32 8 @LIST`.
