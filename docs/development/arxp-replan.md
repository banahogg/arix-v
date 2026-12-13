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
- **Timing came from one shared host.** No Jetson or remote runs were
  made. Decode timings carry several percent of per-case noise.
- **The research hooks live in production sources.** They are inert by
  default: the 30 frozen v2 packs and the golden files reproduce byte for
  byte, and `ctest` passes. `fuzz-smoke` was not run because the default
  path did not change. Run it before adopting any of this in production.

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

A variant spec is `NAME[:PRICES[/PRICES...]]`. The keys are those in the
table under [Method](#method), plus `score=1` for the layout scorer. A
second price set after `/` turns on per-block choice. An empty first set
means production prices. The grid and one-factor tables come from the
same sweep script with the specs named in their rows.

Each `run` row is `label,P,variant,raw,v2,v2_refit,rich,fnv64,enc_ms,
bake_ms,scored,score_ms`. The `scored` and `score_ms` columns count the
first encode only. Sweeps run before that fix counted both encodes; the
perf run uses only `enc_ms` and `bake_ms`.
