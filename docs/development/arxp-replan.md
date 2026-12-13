# Replanning ARXP v2 decisions for rich-local (research)

Research only. The production encoder, decoder, public API and v2 format
are unchanged. Every pack in this note is a complete container produced
by the [rich-local prototype](arxp-joint.md) and decoded independently.
Skia and Sascha HLSL were held out: every price set and search set below
was picked on the other eight packs.

## Summary

The rich-local packs in [arxp-joint.md](arxp-joint.md) recode the
decisions of the v2 planner. Those decisions were priced for v2. Under
rich-local, the residual costs 0.79× its v2 bytes and patches cost 0.68×
(pooled over the training packs). The planner still uses v2 prices. It
cuts patched copies into literals and keeps members as standalone ARX2
roots more often than rich-local needs.

Replanning changes only the planner's prices, then bakes rich-local from
the resulting v2 decisions. Savings are complete container bytes against
frozen rich-local, summed over ten packs at each width:

| Bake-time policy | All 30 | Training | Held-out | Bake time | Decode time |
|:--|--:|--:|--:|--:|--:|
| Fixed prices | 4.31% | 4.41% | 3.63% | 0.98× | — |
| Smallest of 3 price sets per pack | 5.37% | 5.20% | 6.47% | 3.0× | — |
| **Smallest of 5 price sets per pack** | **5.92%** | **5.69%** | **7.41%** | **5.1×** | **−4.1% to +0.3%** |
| Smallest of 5 sets per coded block | 6.37% | 6.15% | 7.81% | 18.3× | −0.3% to +0.9% |
| Smallest of both of the above | 6.41% | 6.20% | 7.81% | 23.3× | — |

- **Recommendation: per-pack choice among five price sets.** One of the
  sets is the production plan, so no pack grows. All 30 cases shrank.
  This saves 18.5% against v2, against 13.4% for frozen rich-local. The
  ratio rises from 32.67× to 34.72×.
- **Per-block choice adds 0.45 percentage points for 3.6× more bake
  time.** Its scorer bakes the stage-1 blocks again for every trial. A
  cheaper scorer could change that tradeoff.
- **Decode time does not change measurably.** Summed per-pack medians
  stay within ±1% at every width in five of six comparisons. Frozen
  packs timed against themselves varied by −4% to +9% per case.
- **Most of the gain moves standalone roots into deltas.** Across 30
  cases, ARX2 roots fall from 786 to 307. Residual literal words rise 58%.
- **Layout scoring, remap prices and framing prices are not worth it.**
  Each changes the total by 0.2% or less.

Bake time is single-core encode plus bake. The production plan takes
16.8 s for all 30 cases. Decode time sums per-pack median wall time
(`Decode` from `arxp_live.cpp`, 1, 8 and 16 workers).

## Method

The planner (`src/pack_bulk_encode.cpp`) makes four decisions with integer
milli-byte estimates:

- **Match gain.** `Matcher::Plan` scores candidate copies by the residual
  bytes they avoid (`bpw` per word, the target's standalone ARX2 cost).
- **Span refinement.** `ExtendCopySpanEdges`, `BridgeAndCoalesceSpans` and
  `CutDensePatchSpans` trade patch records (`PatchCost`) against residual
  words (`res_word_cost`) and span framing.
- **Remap or patches.** `BuildRemap` compares table bytes with the patches
  the table saves.
- **Member kind.** `EncodeBlock` compares delta commands plus residual
  words with a standalone ARX2 stream.

The bounded layout search then compares up to four layouts by container
bytes.

The research hook is `pack::EncodeParams::tuning`, a pointer to
`PlanTuning` (`src/pack.h`). Null, the default, keeps the planner exact.
`PlanPrices` scales each estimate in permille:

| Key | Scales |
|:--|:--|
| `slit` | residual word cost in span refinement |
| `mlit` | residual word gain in match scoring |
| `klit` | residual estimate in the member-kind decision |
| `lit` | all three |
| `ppos`, `pval`, `pat` | patch position, value, both (refinement, match scoring, remap decision) |
| `remap` | remap table bytes in `BuildRemap` |
| `cmd` | delta command estimate in the member-kind decision |
| `frame` | literal, copy and split framing in span refinement |

`PlanTuning::score` ranks the layout search by another codec's bytes.
`PlanTuning::block_score` with `alternatives` plans each coded block under
every price set and keeps the set with the smallest scored payload. Ties
keep the earlier set. Stage-2 blocks see the stage-1 blocks already chosen.
Neither hook is reachable from the public API.

`arixv_arxp_replan run` (`tools/research/arxp_replan.cpp`) encodes the
modules with the internal encoder and the given prices. It parses the v2
pack, refits overrides and bakes rich-local exactly as `arixv_arxp_live`
does. It then encodes and bakes again and requires identical bytes. It
decodes the rich-local bytes with the benchmark decoder and compares every
module with the input. The block scorer writes a container of the stage-1
blocks and the trial block, bakes it and reads the trial block's length.

With no tuning, the driver reproduces all 30 frozen v2 packs from
`build/budget-71039d5` byte for byte. It also reproduces the 30 rich-local
sizes and FNV-1a hashes in `build/live/confirm.csv`. The optimized and
RelWithDebInfo builds produced the same hash for every measured pack.

## Calibration

`arixv_arxp_replan calibrate` bakes each refitted frozen trace four ways.
The variants drop the remap tables, use a null patch stream, or keep the
v2 residual. Byte differences price each part under rich-local. The v2
prices are the trace's model bits.

| Group | Residual rich/v2 | Patches rich/v2 | v2 B/patch | Rich B/patch | Remap rich/v2 |
|:--|--:|--:|--:|--:|--:|
| Training | 0.788 | 0.678 | 0.86 | 0.58 | 0.973 |
| Held-out | 0.671 | 0.854 | 1.26 | 1.08 | 0.970 |
| 0 A.D. | 0.640 | 0.878 | 1.57 | 1.38 | 0.979 |
| ANGLE | 0.684 | 0.888 | 1.52 | 1.35 | 0.863 |
| Lumos | 0.775 | 0.857 | 1.49 | 1.27 | 0.991 |
| Quake3e | 0.684 | 0.878 | 1.44 | 1.26 | 0.980 |
| Sascha GLSL | 0.743 | 0.891 | 1.49 | 1.33 | 0.981 |
| Sascha HLSL | 0.707 | 0.905 | 1.36 | 1.24 | 0.954 |
| Sascha Slang | 0.759 | 0.869 | 1.27 | 1.10 | 0.940 |
| Skia | 0.644 | 0.808 | 1.19 | 0.96 | 0.984 |
| Wicked | 0.798 | 0.622 | 0.76 | 0.47 | 0.991 |
| Xenia | 0.823 | 0.748 | 1.30 | 0.98 | 0.832 |

The planner's own residual estimate is accurate for v2. It predicted
895,550 bytes for the training residuals, which cost 882,928. Wicked
dominates the pooled training ratios. Its patches are cheap and
history-predictable, so its patch price falls the most. On the other
packs the residual falls more than the patches. Remap tables change
little.

These are average ratios, not the marginal costs the planner needs. The
sweeps below measure the marginal response directly.

## One price at a time

Each row scales one group of estimates by 0.7 (or the stated value) and
leaves the rest at production prices. Wins and losses count the 30 cases
against frozen rich-local.

| Variant | All | Training | Training excl. Wicked | Held-out | Wins/losses |
|:--|--:|--:|--:|--:|--:|
| `slit=700` | −0.23% | −0.54% | 0.61% | 1.77% | 24/6 |
| `mlit=700` | −2.28% | −2.82% | 0.39% | 1.22% | 14/16 |
| `klit=700` | 1.21% | 0.80% | 1.45% | 3.93% | 27/1 |
| `slit=700,klit=700` (`sk70`) | 1.43% | 0.68% | 2.76% | 6.34% | 26/4 |
| `lit=700` | −1.06% | −2.22% | 2.99% | 6.55% | 22/8 |
| `lit=1100` | −1.52% | −1.28% | −2.81% | −3.10% | 1/29 |
| `ppos=600` | 1.14% | 1.50% | −0.78% | −1.17% | 4/26 |
| `pval=600` | −0.80% | −0.28% | −3.88% | −4.17% | 3/27 |
| `pat=750` | 0.06% | 0.49% | −2.90% | −2.82% | 3/27 |
| `lit=750,pat=750` | 2.65% | 2.31% | 2.74% | 4.86% | 28/2 |
| `cmd=800` | 1.01% | 0.84% | 0.78% | 2.09% | 25/1 |
| `remap=800` | −0.03% | −0.03% | −0.06% | −0.04% | 9/19 |
| `remap=1250` | 0.07% | 0.06% | 0.07% | 0.10% | 23/4 |
| `frame=800` | −0.08% | −0.08% | −0.01% | −0.09% | 5/25 |
| `frame=1250` | 0.15% | 0.14% | 0.12% | 0.21% | 26/4 |
| layout scored by rich-local | 0.00% | 0.00% | 0.01% | 0.00% | 2/0 |

- **The member-kind price is the safest single change.** A cheaper residual
  makes more members deltas. It wins 27 of 30 cases.
- **Span refinement and match scoring need the patch price to move too.**
  Cheaper literals alone cut Wicked's well-predicted patches into
  literals. Cheaper match gain alone drops useful copies.
- **The prices interact.** `lit=750,pat=750` saves 2.65%, more than
  either half.
- **Remap and framing prices hardly matter.** The best choices save at
  most 0.21%.
- **Layout scoring is negligible.** It changed the chosen layout in two
  of the 20 cases that run the search, saving 69 bytes in total, and
  doubles bake time.

## Literal and patch price grid

Savings against frozen rich-local for `lit=L,pat=P`, permille. Training
packs on the left and held-out packs on the right.

| L \ P | 300 | 400 | 500 | 600 | 750 | 900 | 1000 |
|--:|--:|--:|--:|--:|--:|--:|--:|
| 400 | 3.69 / 0.78 | 2.42 / 1.91 | −0.70 / 2.02 | −3.74 / 1.86 | −11.06 / 0.94 | | −30.10 / −0.29 |
| 500 | 2.36 / −0.94 | **3.97** / 2.99 | 3.04 / 3.73 | 0.63 / 4.41 | −3.21 / 3.89 | | −18.99 / 3.18 |
| 600 | −1.67 / −8.07 | 3.17 / 1.08 | **3.96** / 3.57 | 3.06 / 4.48 | 0.10 / 5.48 | −3.13 / 5.83 | −6.01 / 5.24 |
| 700 | −6.34 / −17.47 | 0.13 / −4.05 | 3.39 / 1.98 | 3.71 / 3.78 | 1.31 / 5.58 | −0.50 / 6.09 | −2.22 / 6.55 |
| 800 | | | 0.66 / −2.73 | 3.09 / 1.26 | 2.45 / 4.46 | 0.76 / 5.80 | −0.47 / **6.60** |
| 900 | | | −2.01 / −6.18 | 0.59 / −2.70 | 2.46 / 0.27 | 1.02 / 2.57 | −0.22 / 3.68 |
| 1000 | | | −5.22 / −11.66 | −2.07 / −5.93 | 0.49 / −2.82 | 0.16 / −1.04 | 0.00 / 0.00 |

The optimum follows the calibration. Wicked wants both prices far down,
with patches cheaper than literals. The other packs want literals down
and patches near their v2 price. No single price set suits both. The best
training sets lose 3.0–3.6 percentage points on the held-out packs
against the best held-out sets.

Adding `cmd=700` to `lit=600,pat=500` brings training to 4.41% and
held-out to 3.63% (`fixed` below). Wicked accounts for most of the
command gain.

## Bounded search at bake time

A bake can afford a few complete encodes. `arxp_replan_select.py` adds
price sets greedily on training bytes, each pack keeping its smallest
candidate. The production plan is always a candidate, so no pack can grow.

| Step | Added set | Training | Held-out | All 30 |
|--:|:--|--:|--:|--:|
| 0 | production prices | 0.00% | 0.00% | 0.00% |
| 1 | `lit=600,pat=500,cmd=700` | 4.51% | 3.63% | 4.39% |
| 2 | `slit=700,klit=700` | 5.20% | 6.47% | 5.37% |
| 3 | `lit=800,pat=600` | 5.47% | 6.47% | 5.60% |
| 4 | `lit=600,pat=900` | 5.69% | 7.41% | 5.92% |
| 5 | `lit=400,pat=300` | 5.90% | 7.41% | 6.10% |
| Oracle | all 85 swept sets | 6.03% | 7.80% | 6.26% |

The first four steps form the recommended five-set search. The fifth set
helps only Wicked. Per-block choice uses the same sets inside each pack:

| Policy | All | Training | Held-out | P=1 | P=8 | P=16 |
|:--|--:|--:|--:|--:|--:|--:|
| Frozen rich-local bytes | 2,750,616 | 2,386,183 | 364,433 | 811,523 | 924,168 | 1,014,925 |
| Fixed prices | 4.31% | 4.41% | 3.63% | 5.12% | 4.61% | 3.39% |
| Per pack, 3 sets | 5.37% | 5.20% | 6.47% | 5.30% | 5.88% | 4.95% |
| Per pack, 5 sets | 5.92% | 5.69% | 7.41% | 6.40% | 5.94% | 5.51% |
| Per block, 3 sets | 5.48% | 5.33% | 6.45% | 5.30% | 6.10% | 5.06% |
| Per block, 5 sets | 6.37% | 6.15% | 7.81% | 6.40% | 6.74% | 6.02% |
| Both | 6.41% | 6.20% | 7.81% | 6.40% | 6.74% | 6.12% |

At P=1 each pack is one block, so both choices agree. Per-block choice is
greedy. A stage-1 choice changes what stage 2 can copy, and the layout
search compares layouts built from different choices. It lost to the
per-pack choice on Quake3e P=16 (5.21% against 10.39%) and Sascha Slang
P=16.

### Per pack

| Pack | P | v2 | Frozen rich-local | Fixed prices | Per-pack choice | Per-block choice |
|:--|--:|--:|--:|--:|--:|--:|
| 0 A.D. | 1 | 31,080 | 28,595 | 28,492 (0.36%) | 28,175 (1.47%, `sk70`) | 28,175 (1.47%) |
| 0 A.D. | 8 | 39,668 | 36,477 | 36,913 (−1.20%) | 36,179 (0.82%, `sk70`) | 36,091 (1.06%) |
| 0 A.D. | 16 | 43,233 | 39,680 | 40,393 (−1.80%) | 39,390 (0.73%, `sk70`) | 39,322 (0.90%) |
| ANGLE | 1 | 17,109 | 15,745 | 15,456 (1.84%) | 15,223 (3.32%, `sk70`) | 15,223 (3.32%) |
| ANGLE | 8 | 19,079 | 17,769 | 17,728 (0.23%) | 17,472 (1.67%, `l800p600`) | 17,412 (2.01%) |
| ANGLE | 16 | 20,607 | 19,020 | 19,038 (−0.09%) | 18,597 (2.22%, `sk70`) | 18,453 (2.98%) |
| Lumos | 1 | 84,131 | 79,657 | 73,659 (7.53%) | 72,882 (8.51%, `l600p900`) | 72,882 (8.51%) |
| Lumos | 8 | 107,868 | 104,477 | 98,058 (6.14%) | 98,058 (6.14%, fixed) | 97,715 (6.47%) |
| Lumos | 16 | 139,370 | 136,754 | 128,713 (5.88%) | 128,713 (5.88%, fixed) | 127,689 (6.63%) |
| Quake3e | 1 | 8,442 | 7,792 | 7,811 (−0.24%) | 7,413 (4.86%, `sk70`) | 7,413 (4.86%) |
| Quake3e | 8 | 13,350 | 12,532 | 12,175 (2.85%) | 11,526 (8.03%, `sk70`) | 11,486 (8.35%) |
| Quake3e | 16 | 15,226 | 13,690 | 13,871 (−1.32%) | 12,268 (10.39%, `sk70`) | 12,977 (5.21%) |
| Sascha GLSL | 1 | 69,705 | 64,482 | 60,332 (6.44%) | 57,480 (10.86%, `l600p900`) | 57,480 (10.86%) |
| Sascha GLSL | 8 | 74,394 | 69,021 | 68,800 (0.32%) | 66,074 (4.27%, `sk70`) | 65,323 (5.36%) |
| Sascha GLSL | 16 | 77,294 | 70,998 | 71,956 (−1.35%) | 67,613 (4.77%, `sk70`) | 67,141 (5.43%) |
| Sascha HLSL | 1 | 62,064 | 56,128 | 52,552 (6.37%) | 51,122 (8.92%, `l600p900`) | 51,122 (8.92%) |
| Sascha HLSL | 8 | 68,065 | 61,229 | 60,642 (0.96%) | 56,983 (6.93%, `sk70`) | 56,547 (7.65%) |
| Sascha HLSL | 16 | 71,272 | 64,265 | 63,891 (0.58%) | 60,611 (5.69%, `sk70`) | 60,404 (6.01%) |
| Sascha Slang | 1 | 65,744 | 58,617 | 55,948 (4.55%) | 54,084 (7.73%, `l600p900`) | 54,084 (7.73%) |
| Sascha Slang | 8 | 72,100 | 64,558 | 64,110 (0.69%) | 61,650 (4.50%, `sk70`) | 61,057 (5.42%) |
| Sascha Slang | 16 | 76,150 | 68,239 | 67,908 (0.49%) | 64,499 (5.48%, `sk70`) | 64,831 (4.99%) |
| Skia | 1 | 68,497 | 59,285 | 54,869 (7.45%) | 52,755 (11.01%, `l600p900`) | 52,755 (11.01%) |
| Skia | 8 | 71,623 | 60,969 | 58,445 (4.14%) | 56,937 (6.61%, `l600p900`) | 56,599 (7.17%) |
| Skia | 16 | 73,777 | 62,557 | 60,803 (2.80%) | 59,024 (5.65%, `sk70`) | 58,530 (6.44%) |
| Wicked | 1 | 469,657 | 395,285 | 375,289 (5.06%) | 375,289 (5.06%, fixed) | 375,289 (5.06%) |
| Wicked | 8 | 554,594 | 445,702 | 413,586 (7.21%) | 413,586 (7.21%, fixed) | 409,656 (8.09%) |
| Wicked | 16 | 534,138 | 440,700 | 415,664 (5.68%) | 415,664 (5.68%, fixed) | 412,436 (6.41%) |
| Xenia | 1 | 55,059 | 45,937 | 45,580 (0.78%) | 45,140 (1.73%, `l800p600`) | 45,140 (1.73%) |
| Xenia | 8 | 62,254 | 51,434 | 51,076 (0.70%) | 50,797 (1.24%, `l800p600`) | 50,021 (2.75%) |
| Xenia | 16 | 110,777 | 99,022 | 98,331 (0.70%) | 92,582 (6.50%, `l800p600`) | 92,055 (7.04%) |

The v2 column is the production pack. The production prices never won
a pack, so every case took a replanned set.

### What changes in the packs

Totals over all 30 cases, from `calibrate` on the replanned v2 packs:

| Plan | Delta members | ARX2 roots | Residual words | Copied words | Patches | Rich residual B | Rich patch B |
|:--|--:|--:|--:|--:|--:|--:|--:|
| Frozen | 6,212 | 786 | 1,518,556 | 18,153,712 | 569,919 | 776,041 | 352,693 |
| Per-pack choice | 6,690 | 307 | 2,398,615 | 18,358,250 | 583,477 | 1,167,000 | 338,328 |
| Per-block choice | 6,679 | 319 | 2,416,051 | 18,306,773 | 564,740 | 1,168,754 | 323,272 |

Most of the saving comes from roots that become deltas. Their literal
words join the shared residual, where rich-local codes them with copied
context. Coded bytes fall by 162,785 while the rich residual grows by
390,959 and patches and tables change by less than 15,000, so roots
account for most of the saving. Wicked converts fewer roots (82 to 50),
and its residual grows only 5%.

## Cost

### Bake time

One process on one core of a Ryzen 9 5950X (`taskset -c 0`), under the
shared perf lock while other experiments ran elsewhere on the host.
Optimized build from `scripts/bench/build_arxp_replan.sh`. Times are
summed over the 30 cases and include the internal encode, the trace
parse, the refit and the rich-local bake, but not the determinism and
decode checks.

| Policy | Seconds | Relative |
|:--|--:|--:|
| Production plan, pass 1 | 16.8 | 1.00× |
| Production plan, pass 2 | 16.8 | 1.00× (+0.05%) |
| Fixed prices | 16.5 | 0.98× |
| Per pack, 3 sets | 50.4 | 3.0× |
| Per pack, 5 sets | 85.1 | 5.1× |
| Per block, 5 sets | 306.4 | 18.3× |
| Both | 391.5 | 23.3× |

Encoding takes 9.2 s of the production plan's time and the refit and bake
take 7.6 s. Per-block choice is dominated by its scorer. Wicked P=16 takes
115 s instead of 2.7 s. The scorer bakes and verifies the stage-1 blocks
again for every trial block and price set. The bounded layout search
multiplies this by up to four layouts.

### Decode time

Rich-local decode of the frozen and replanned packs with the benchmark
decoder, 1, 8 and 16 workers on CPUs 0–15. Each pair alternated for 11
timed runs after one warm-up. The second pass reversed the order within
each pair. Entries sum per-pack medians in milliseconds.

| Policy | P | Pass 1 frozen | Pass 1 replanned | Change | Pass 2 change |
|:--|--:|--:|--:|--:|--:|
| Per pack | 1 | 257.15 | 246.49 | −4.14% | −0.10% |
| Per pack | 8 | 67.49 | 67.69 | +0.29% | +0.24% |
| Per pack | 16 | 53.90 | 53.92 | +0.03% | −0.83% |
| Per block | 1 | 241.65 | 241.78 | +0.05% | −0.30% |
| Per block | 8 | 67.44 | 68.03 | +0.88% | +0.69% |
| Per block | 16 | 55.42 | 55.47 | +0.08% | +0.36% |

Wicked dominates these sums. Across the 30 cases the median per-pack ratio
was 1.01–1.03. The largest was 1.165 for Quake3e P=16, a 0.7 ms pack.
Frozen-against-frozen pairs varied from 0.958 to 1.087 per case. The same
frozen Wicked P=1 pack measured 133–151 ms in different pairs. Small
slowdowns on small packs are plausible because more words go through the
residual model, but they are within that noise. Decode measurements in
[arxp-joint.md](arxp-joint.md) came from a different sweep and are not
comparable.

## Negative and neutral results

- **Production v2 prices never win.** Every case improved with some
  replanned set.
- **No single price set is good everywhere.** The best training set
  (`lit=600,pat=500`, 3.96%) gives 3.57% on the held-out packs, against
  6.60% for the best held-out set.
- **Cheaper literals alone hurt Wicked.** `lit=700` loses 4.9–8.9% on
  Wicked and up to 1.5% on Xenia while gaining elsewhere.
- **Raising any literal price hurts.** `lit=1100` loses on 29 of 30
  cases.
- **Remap, framing and layout scoring are neutral.** Their best values save
  0.10%, 0.21% and 0.00% respectively.
- **Per-block choice can lose to per-pack choice.** It is greedy across
  stages, as Quake3e P=16 shows.

## Caveats

- **The planner still uses v2 cost models.** This note only scales their
  milli-byte estimates. It does not change the planner's search, kMaxBases
  or the match thresholds. The refit after planning still uses v2 prices.
- **The latency budget is unchanged.** The layout search still limits
  decode work with the v2 work model (`kResWordWork`) and only at the
  default budget. Rich-local decode work per residual word is higher. Time
  weights (`latency_budget_pct` < 150) were not measured with these prices.
- **Search sets were chosen on training packs only.** Held-out numbers
  were printed during the sweeps but did not influence any choice.
- **Calibration ratios are averages.** The sweeps, not the ratios, picked
  the prices.
- **The block scorer is unoptimized.** Its bake-time cost is an upper
  bound.
- **Phase-1 timing came from one shared host.** The warm-root section
  adds a Jetson run. Decode timings carry several percent of per-case
  noise.
- **The research hooks live in production sources.** They are inert by
  default: the 30 frozen v2 packs and the golden files reproduce byte for
  byte, and `ctest` passes. `fuzz-smoke` (all four harnesses, 120 s × 32
  jobs) and the ASan/UBSan and TSan presets passed before the hooks landed
  on main as `77172d1`.

## Warm roots on replanned packs

Research only. This combines replanning (landed on main as `77172d1`)
with the warm-root prototype in [arxp-warm-root.md](arxp-warm-root.md)
(`24816dd`). It is on branch `t3/arxp-v2-replan-experiment`, not main.
`arixv_arxp_replan_warm` bakes each warm policy on the v2 decisions that
every price set produces. It checks that a second bake gives identical
bytes and that the `ARXW` pack decodes to the input modules. All 600 rows
passed both checks.

The question was how much warm roots still save once replanning has cut
ARX2 roots from 786 to 307. The configurations, each over 10 packs ×
P=1/8/16:

- **frozen:** rich-local on the production plan.
- **warm-only:** a warm policy on the production plan.
- **replan:** rich-local, smallest pack of the search set.
- **warm-winner:** the warm policy applied to the plan that won under
  rich-local.
- **warm-select:** the warm policy baked on every set of the search,
  keeping the smallest warmed pack.

The search sets are single (`fixed`), best of 3 (`v2`, `fixed`, `sk70`)
and best of 5 (adds `l800p600`, `l600p900`), as in
[Bounded search at bake time](#bounded-search-at-bake-time). Bytes are
whole containers.

### Results

Savings against frozen rich-local (2,750,616 B over all 30 cases;
v2 is 3,176,327 B). Bake time is relative to the frozen pipeline (16.8 s,
single core). Roots are ARX2 members in the chosen plan:

| Configuration | Bytes | All 30 | Training | Held-out | Bake | Roots |
|:--|--:|--:|--:|--:|--:|--:|
| Frozen rich-local | 2,750,616 | — | — | — | 1.00× | 786 |
| Warm-only wres | 2,622,762 | 4.65% | 4.10% | 8.25% | 1.08× | 786 |
| Replan, best of 5 | 2,587,786 | 5.92% | 5.69% | 7.41% | 5.07× | 307 |
| Both, single set, wres | 2,558,645 | 6.98% | 6.75% | 8.46% | 1.08× | 491 |
| Both, best of 3, warm-select wres | 2,540,850 | 7.63% | 7.39% | 9.18% | 3.27× | 573 |
| Both, best of 5, warm-winner wres | 2,534,134 | 7.87% | 7.48% | 10.41% | 5.61× | 307 |
| **Both, best of 5, warm-select wres** | **2,517,202** | **8.49%** | **7.85%** | **12.68%** | **5.53×** | **593** |
| Both, best of 5, warm-select no-wres | 2,541,141 | 7.62% | 7.07% | 11.20% | 5.19× | 641 |
| Both, best of 5, warm-select pb-warm-ext | 2,560,938 | 6.90% | 6.48% | 9.62% | 5.17× | 551 |

"wres" is `s1s2-warm-ext-first-wres`, "no-wres" is `s1s2-warm-ext-first`.
The best configuration saves 20.75% against v2 (ratio 35.70× against
34.72× for replan alone and 32.67× for frozen).

Incremental warm saving on top of replanning, against the replanned pack
of the same search set:

| Search | Policy | All: winner | All: select | Held-out: winner | Held-out: select |
|:--|:--|--:|--:|--:|--:|
| Best of 5 | wres | 2.07% | 2.73% | 3.24% | 5.69% |
| Best of 5 | no-wres | 1.01% | 1.80% | 1.94% | 4.10% |
| Best of 5 | pb-warm-ext | 0.67% | 1.04% | 1.27% | 2.39% |
| Best of 3 | wres | 1.86% | 2.39% | 2.26% | 2.89% |
| Single | wres | 2.79% | 2.79% | 5.01% | 5.01% |

On the frozen plan the same policies save 4.65%, 4.05% and 3.17%. Warm
roots therefore keep 45–59% of their value after replanning with wres
(winner/select), 25–44% with no-wres and 21–33% with pb-warm-ext. In the
other direction, best of 5 with warm-select saves 4.02% on top of
warm-only wres.

By width (best of 5, wres, against replan): warm-winner saves 1.27%,
2.32% and 2.49% at P=1, 8 and 16; warm-select saves 1.33%, 3.29% and
3.32%. At P=1 the root-only policies are equal (1.07% / 1.14%), because
every root sits in one block and residual warming adds only 0.2 points.

### Interactions

- **The two ideas overlap, but less than replanning's root cut
  suggests.** Roots fall by 61% and root bytes by 56% (945,968 → 415,343
  B), but wres on the winner still keeps 45% of its frozen-plan saving.
  Replanning moves bytes into the residual (+58% literal words), and
  `wres` warms that residual from the stage-1 model. Policies that warm
  only roots lose more: no-wres keeps 25% and pb-warm-ext 21%.
- **Warm-select undoes part of the replan.** Choosing by warmed bytes
  picks plans that keep more roots (593 against 307; 606,556 root bytes)
  because warmed roots are cheaper than the replanned deltas. Its picks
  differ from the rich-local winner in 13 of 30 cases. `l600p900`
  (expensive patches) wins 13 cases under wres, against 6 under
  rich-local. The production plan wins 6 cases under wres and none under
  rich-local.
- **Fixed prices plus wres is the cheap point.** One planner pass plus
  one warm bake saves 6.98% at 1.08× bake time, more than best of 5 under
  rich-local alone (5.92% at 5.07×).
- **The held-out packs gain the most**, as for each idea alone. Sascha
  HLSL saves 14.15% and Skia 11.22% (warm-select wres, three widths).
  Warm-select is worth more than warm-winner there (12.68% against
  10.41%). On the training packs the gap is 0.36 points.

Per pack, best of 5, summed over the three widths (root counts in
parentheses):

| Pack | Frozen B | Warm-only wres | Replan | Warm-winner wres | Warm-select wres | Frozen roots |
|:--|--:|--:|--:|--:|--:|--:|
| 0ad | 104,752 | 3.39% (33) | 0.96% (27) | 3.98% (27) | 3.98% (27) | 33 |
| angle | 52,534 | 7.48% (38) | 2.36% (22) | 6.65% (22) | 7.48% (38) | 38 |
| lumos | 320,888 | 9.54% (111) | 6.62% (26) | 9.82% (26) | 10.18% (57) | 111 |
| quake3e | 34,014 | 10.88% (29) | 8.25% (9) | 13.46% (9) | 14.02% (14) | 29 |
| sascha_glsl | 204,501 | 10.82% (143) | 6.52% (28) | 9.26% (28) | 11.59% (107) | 143 |
| sascha_hlsl (held out) | 181,622 | 9.15% (115) | 7.11% (43) | 10.23% (43) | 14.15% (120) | 115 |
| sascha_slang | 191,414 | 7.12% (101) | 5.84% (44) | 9.87% (44) | 10.99% (99) | 101 |
| skia (held out) | 182,811 | 7.35% (117) | 7.71% (48) | 10.58% (48) | 11.22% (71) | 117 |
| wicked | 1,281,687 | 1.44% (82) | 6.02% (50) | 6.91% (50) | 6.91% (50) | 82 |
| xenia | 196,393 | 0.93% (17) | 4.01% (10) | 4.28% (10) | 4.28% (10) | 17 |

On angle the warm-only pack beats every replanned warm pack: warm-winner
(6.65%) is worse than warm-only (7.48%), and warm-select falls back to the
production plan. Wicked and Xenia, where warm roots barely help, get most
of their gain from replanning.

### Bake time

Ryzen 9 5950X, one core (`taskset -c 0`), under the shared perf lock with
other experiments active on the host. Summed over the 30 cases. Encode is
counted once per price set. A rich-local bake is trace parse, refit and
bake. A warm bake is trace parse, refit and `BakeWarmPack`, including its
per-block fallback trials. The determinism re-bake, decode check and file
writes are excluded.

| Stage, production plan | Pass 1 s | Pass 2 s |
|:--|--:|--:|
| Encode | 9.24 | 9.25 |
| Rich-local bake | 7.60 | 7.60 |
| Warm bake, wres | 9.00 | 9.03 |
| Warm bake, no-wres | 7.98 | 8.00 |
| Warm bake, pb-warm-ext | 7.87 | 7.88 |

The second pass repeated `v2` and `fixed` with all policies. Totals moved
by −0.18% to +0.33%; per-case ratios ranged from 0.96 to 1.08. A wres bake
costs 1.4 s (18%) more than a rich-local bake. Warm-select replaces the
rich-local bakes with warm bakes, so it costs less than warm-winner,
which needs every rich-local bake plus one warm bake.

### Decode time

`arixv_arxp_replan_warm wtime` decodes every pack of a case in one
process with one persistent worker pool (`DecodeWarmPackWithPool`, the
warm prototype's benchmark decoder, which also reads `ARXK`). Each of 11
timed runs follows one warm-up and rotates the order of the eight packs.
The warm-up decode of every pack must match the first pack byte for
byte. The frozen pack appears twice to measure A/A noise. Entries sum the
per-case medians.

**Ryzen 9 5950X**, CPUs 0–15, workers = P, shared perf lock:

| Pack set | All ms | Change | P=1 | P=8 | P=16 | Held-out | Per-case median ratio |
|:--|--:|--:|--:|--:|--:|--:|--:|
| Frozen | 361 | — | 243 | 68 | 50 | 42 | — |
| Frozen again (A/A) | 360 | −0.3% | −0.1% | −0.3% | −1.3% | −0.9% | 0.999 (0.93–1.02) |
| Warm-only wres | 364 | +1.0% | +1.0% | +2.4% | −0.8% | +1.9% | 1.032 |
| Replan best of 5 | 362 | +0.3% | −0.4% | +1.9% | +1.6% | +2.5% | 1.032 |
| Warm-winner wres | 363 | +0.6% | +0.0% | +1.9% | +1.4% | +2.5% | 1.056 |
| Warm-select wres | 361 | +0.1% | −0.1% | +0.3% | +0.7% | +1.9% | 1.041 |
| Warm-select no-wres | 362 | +0.4% | +0.1% | +0.7% | +1.4% | +4.2% | 1.037 |
| Warm-select pb-warm-ext | 360 | −0.2% | −0.0% | −1.6% | +1.0% | +2.7% | 1.016 |

**Jetson AGX** (aarch64, 4 cores, g++ 9.4 `-O3`), CPUs 0–3,
workers = min(P, 4), so P=8 and P=16 packs ran on 4 workers. Built from
`git archive` of the experiment commit in a `mktemp -d` directory; pack
hashes were checked after copying and the directory was removed
afterwards:

| Pack set | All ms | Change | P=1 | P=8 | P=16 | Held-out | Per-case median ratio |
|:--|--:|--:|--:|--:|--:|--:|--:|
| Frozen | 1558 | — | 841 | 356 | 361 | 174 | — |
| Frozen again (A/A) | 1547 | −0.7% | −0.3% | −0.5% | −1.7% | −1.0% | 0.993 (0.92–1.03) |
| Warm-only wres | 1626 | +4.4% | +2.7% | +5.9% | +6.8% | +5.8% | 1.075 |
| Replan best of 5 | 1536 | −1.4% | −0.9% | −4.0% | +0.1% | +0.2% | 1.022 |
| Warm-winner wres | 1576 | +1.2% | +0.3% | −0.3% | +4.6% | +3.0% | 1.048 |
| Warm-select wres | 1588 | +2.0% | +0.4% | +2.3% | +5.2% | +5.0% | 1.092 |
| Warm-select no-wres | 1567 | +0.6% | −0.4% | −0.1% | +3.4% | +4.2% | 1.053 |
| Warm-select pb-warm-ext | 1547 | −0.7% | −0.4% | −2.4% | +0.2% | +2.0% | 1.024 |

Wicked is about 57% of every frozen sum and mostly decodes faster after
replanning (ratios 0.93–1.02 on both hosts), which hides slowdowns on smaller packs. Per
case, the median ratio of replanned and warm packs is 1.02–1.09, outside
the A/A median (0.99–1.00) but inside its per-case range. At P=1, 0ad,
angle, lumos and the three Sascha packs are 1–10% slower after
replanning on both hosts, with or without warm roots. This is
replanning's extra residual work, which the phase-1 timing above did not
resolve. The largest ratios (1.2–1.5) are Quake3e and the Sascha packs at
P=8/16, which decode in under 3 ms on Ryzen; there, the stage-1 model
snapshot and the barrier are a larger share of the time. Warm-select wres is the slowest
policy on the Jetson at P=16 (+5.2%), where stage 2 is 4 workers deep.

### Recommendation

- **Best compression: best of 5 price sets, chosen by warmed bytes, with
  `s1s2-warm-ext-first-wres`.** 8.49% below frozen rich-local (12.68% on
  the held-out packs), 20.75% below v2, at 5.5× the bake time. Decode
  sums change by +0.1% on Ryzen and +2.0% on the Jetson; the per-case
  median ratios are 1.04 and 1.09.
- **Cheapest worthwhile point: fixed prices plus wres.** 6.98% at 1.08×
  bake time, with no search.
- **Select by warmed bytes, not by rich-local winners.** At the same
  search, warm-select saves 0.35–0.75 points more for no extra bake
  time. Warming the rich-local winner loses about a quarter of the wres
  gain,
  because the winner already converted the roots that warming would have
  made cheap.
- **wres carries most of the remaining warm value.** Without it, warm
  roots add only 1.0–1.8 points on top of replanning (0.7–1.0 for
  per-block warming). If wres is not adopted, replanning alone captures
  most of what warm roots would add.
- **Next idea:** price sets tuned for warm roots. Under wres the most
  expensive patch price (`l600p900`) and the production plan win most
  often, so the search set picked for rich-local is probably not the best
  one for warm roots.

### Caveats

- **Search sets were chosen for rich-local**, on the training packs only.
  Nothing here was tuned for warm roots or on the held-out packs.
- **The warm planner sees v2 prices.** Warm-select picks among plans
  priced for rich-local; it does not model warm root costs.
- **Root counts are planner members.** Warm packs keep the same roots
  as the plan they warm; the counts show how many members stay
  standalone, not how many get warmed.
- **Decode times come from the warm prototype's decoder** with a
  persistent pool, not the production decoder or the `arxp_live.cpp`
  benchmark decoder in the phase-1 timing. The separate optimized
  decoder branch was not used.
- **Jetson P=8/16 used 4 workers.** Those packs were planned for 8 or 16
  workers.
- **One shared Ryzen host.** Other experiments were running while the
  perf lock was held by this one. A/A per-case ratios ranged 0.93–1.02
  on Ryzen and 0.92–1.03 on the Jetson.

### Checks

- All 600 sweep rows: identical bytes on a second bake and byte-exact
  decode. Every timed pack matched the first pack of its group on decode,
  on both hosts. The perf bake pass reproduced the sweep's bytes and
  hashes.
- `ctest --preset default`: 11/11 with `check_generated` excluded. The
  generator check passes against main's pinned grammar.
- Research build: 25/26, all but `check_generated`, including
  `arxp_replan_warm_test_p1/p8` and `arxp_warm_root_test`.
- ASan/UBSan research build: replan, replan-warm and warm-root tests 5/5,
  and clean corpus runs of 0ad P=8, Skia P=16 and Sascha HLSL P=16 with
  wres and pb-warm-ext.
- The branch changes no production source relative to main `77172d1`.

## Reproduction

From the repository root, with `corpus/packs` and `corpus/spv` linked from
the main checkout and the frozen traces in `build/budget-71039d5`:

```bash
cmake -S . -B build/research -DARIXV_BUILD_RESEARCH_PACK=ON \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build/research -j8 --target arixv_arxp_replan
ctest --test-dir build/research -R arxp_replan --output-on-failure

# Calibration on the frozen traces
mkdir -p build/replan/cal
for f in build/budget-71039d5/*.arxt; do
  build/research/arixv_arxp_replan calibrate "$f" \
    > "build/replan/cal/$(basename "$f" .arxt).csv"
done
python3 scripts/bench/arxp_replan_calibration.py build/replan/cal/*.csv

# Production plan (checks the frozen bytes) and price sweeps
OUT=build/replan/base scripts/bench/arxp_replan_sweep.sh v2
cp build/replan/base/all.csv build/replan/base.csv
OUT=build/replan/s1 scripts/bench/arxp_replan_sweep.sh \
  fixed:lit=600,pat=500,cmd=700 sk70:slit=700,klit=700 \
  l800p600:lit=800,pat=600 l600p900:lit=600,pat=900 \
  "blkg5:/lit=600,pat=500,cmd=700/slit=700,klit=700/lit=800,pat=600/lit=600,pat=900"
python3 scripts/bench/arxp_replan_summary.py build/replan/base.csv \
  build/replan/s1/all.csv --best v2,fixed,sk70,l800p600,l600p900
python3 scripts/bench/arxp_replan_select.py 5 build/replan/base.csv build/replan/s1/all.csv

# Bake and decode timing (holds /tmp/arixv-neon-experiments-perf.lock)
scripts/bench/build_arxp_replan.sh
scripts/bench/arxp_replan_perf.sh
```

Warm roots on replanned packs (branch `t3/arxp-v2-replan-experiment`):

```bash
cmake --build build/research -j8 --target arixv_arxp_replan_warm
ctest --test-dir build/research -R 'arxp_replan|warm_root' --output-on-failure
OUT=build/replan-o3w WARM=1 scripts/bench/build_arxp_replan.sh
REPLAN=build/replan-o3w/arixv_arxp_replan_warm OUT=build/replan/w1 KEEP=1 \
  WARM=s1s2-warm-ext-first-wres,s1s2-warm-ext-first,pb-warm-ext \
  scripts/bench/arxp_replan_sweep.sh v2 fixed:lit=600,pat=500,cmd=700 \
  sk70:slit=700,klit=700 l800p600:lit=800,pat=600 l600p900:lit=600,pat=900
python3 scripts/bench/arxp_replan_warm_summary.py build/replan/w1/all.csv
# Single-core bake and decode timing (holds the perf lock); writes
# build/replan/wperf/{bake,decode}.csv, groups.txt and labels.txt
scripts/bench/arxp_replan_warm_perf.sh
python3 scripts/bench/arxp_replan_warm_summary.py build/replan/wperf/bake.csv
# On another host, from a copy with build/replan/w1 and the groups file:
#   REPLAN=b/arixv_arxp_replan_warm OUT=build/replan/wgroups STAGE=decode \
#     CPUS=0-3 CAP=4 LOCK=$PWD/lock scripts/bench/arxp_replan_warm_perf.sh
```

`run --warm POL,...` adds `roots,root_bytes` to every rich-local row and
one row per policy named `SET+POL`, with `warm_root_blocks,
warm_res_blocks,s1_model_mem_bytes` appended. `wtime WORKERS RUNS FILE`
reads one group of packs of the same modules per line and prints
`file,workers,bytes,median_ms,q1_ms,q3_ms,s1_ms,s2_ms`.

A variant spec is `NAME[:PRICES[/PRICES...]]`. The keys are those in the
table under [Method](#method), plus `score=1` for the layout scorer. A
second price set after `/` turns on per-block choice. An empty first set
means production prices. The grid and one-factor tables come from the
same sweep script with the specs named in their rows.

Each `run` row is `label,P,variant,raw,v2,v2_refit,rich,fnv64,enc_ms,
bake_ms,scored,score_ms`. The `scored` and `score_ms` columns count the
first encode only. Sweeps run before that fix counted both encodes; the
perf run uses only `enc_ms` and `bake_ms`.
