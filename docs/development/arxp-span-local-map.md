# ARXP span-local ID mapping experiment (research)

Can a copy span keep its own ID mapping without signalling a new table? The
[mapping scope study](arxp-trace.md#mapping-scope-and-limits) found that a
free per-span map would cut inherited-site patches at P=8 from 166,831 to
13,330, but a causal "last value" predictor breaks 76,411 correct
predictions. This experiment looks for causal local exceptions to the
stable slot maps, implements the best one as a real patch stream on top of
the frozen **rich-local** research codec, and measures real bytes, exact
round trips and decode time. Nothing in `src/` or `include/` changed. There
are no public knobs. The v2 format, production encoder and decoder are
untouched.

## Summary

- **Best practical approach (`sel:repeat+near+lc`):** an in-span temporary
  ID map plus deviation contexts, chosen per coded block against the
  rich-local patch stream. It saves **1.07%** of whole-pack bytes against
  frozen rich-local across all 30 cases (29,419 B of 2,750,616 B). This
  gives **14.33%** against v2, versus 13.40% for rich-local. Dev-8 saves
  1.19% and the held-out Skia and Sascha HLSL save 0.26%. No pack grows.
- **The gain is concentrated.** Wicked saves 1.70–2.11% and Xenia
  0.80–1.99%. Skia, the best held-out pack, saves 0.45–0.52%, Quake 3e
  0.18–0.45%, and the other six packs save 0.00–0.15%.
- **All bytes are real.** Every variant is baked twice with identical
  bytes and decoded by the experimental ARXK decoder from the bytes alone.
  All 150 pack decodes reproduced every module. The rich-local reference
  reproduces the sizes and FNV-1a hashes in `build/live/confirm.csv` for all
  30 cases.
- **Decode cost is within noise of rich-local.** Over three timing passes,
  the sum of per-pack median decode times for `sel:repeat+near+lc` ranged
  from −2.5% to +3.4% of rich-local at P=1, 8 and 16. The single-worker P=1
  runs, the least noisy, ranged from −0.3% to +0.8%. The first
  implementation cost +10–16% at P=1. Two decoder changes, described under
  [Decode time](#decode-time), removed it.
- **Most of the oracle gap is the cost of signalling the maps.** A
  temporary map that lives for one span and needs no signalling reaches
  116,231 site deviations at P=8 (from 177,990 table misses on the refitted
  traces). The free-span oracle's 13,330 ignores the 103,427 (span, ID)
  groups whose first occurrence must differ from the table. In Wicked,
  those first occurrences form about 18.8k runs with a shared delta.
  Nearly every run start is a Tier 1 escape (17.9k). No causal anchor tried
  makes the new delta cheap.
- **Recommendation:** do not adopt this as a standalone format change. The
  in-span temporary map is cheap and safe, and its causal state is
  bounded, but it pays mainly on Wicked and Xenia. Revisit it only if the
  patch stream is redesigned in any case, for example together with a fix
  for the non-inherited ID operands described below. That fix is a larger,
  separate lever on Wicked.

## Baselines and protocol

- **Inputs:** the frozen `71039d5` traces
  (`/home/esw/dev/arix-v/build/budget-71039d5/*-p{1,8,16}.arxt`), ten packs
  at three widths. Each trace is refitted with `RefitOverrides`, as in the
  rich-local bake.
- **Primary baseline:** frozen rich-local (`7c66328`/`c7d326e`): override
  refit, hybrid patch positions, Tier 1 values, local exact remaps, and a
  residual with deduplicated declarations plus an eight-instruction window.
  The experiment reuses its bake (`arxp_live_bake.inc`) and decoder
  (`arxp_live.cpp`). Only the patch stream changes. Remap tables, residual
  context, span commands and layout stay frozen.
- **Secondary baseline:** v2 (the trace's own pack).
- **Holdout:** Skia and Sascha HLSL were held out. All design choices were
  made on the eight dev packs at P=8, then checked on dev at P=1 and P=16.
  Disclosures:
  - Before the holdout discipline began, an early smoke run that was
    debugging a round-trip failure printed Skia P=8 bytes for the first
    four variants.
  - The distance histogram that motivated the near context (finding 2) was
    printed for Wicked, Sascha Slang and Skia at P=8.
  - The ±8 window and the buckets follow the Wicked rows, and no setting
    was compared on Skia. A held-out look at analysis counts is still a
    leak, so treat the held-out savings as slightly optimistic.
  - At pack level, the held-out gain (0.26%) is far below dev (1.19%). The final variant was
  evaluated on the holdout once. After that, the decoder speed-ups and a
  simpler non-site count context for lazy counts (needed to drop the
  pre-pass) changed the totals by 2 bytes. They were not tuned on any
  pack. All tables show the final code.
- **Labels:** *real* means bytes of a complete baked container. *Count*
  means a plain count. An *oracle* uses information a decoder lacks.
  An *estimate* sums model bits in the encoder (`-log2 p` before update).

## What the traces show

All numbers below are on the refitted traces. Counts cover inherited ID
sites (base ID positions inside copy spans) unless stated otherwise.

| P | Table misses | Free map per member slot (oracle) | Free map per span (oracle) | In-span temporary map (causal, count) | Changed (span, ID) groups |
|---|---:|---:|---:|---:|---:|
| 1 | 134,327 | 122,519 | 13,313 | 91,603 | 78,606 |
| 8 | 177,990 | 166,831 | 13,330 | 116,231 | 103,427 |
| 16 | 167,747 | 157,977 | 12,318 | 110,057 | 98,108 |

On the original traces the analysis reproduces the published 182,484,
166,831 and 13,330 at P=8, and the causal last-value check's 3,147 fixes
and 76,411 breaks.

1. **Deviations are strictly span-local.** At P=8 a temporary map that
   predicts an ID's final word from its earlier occurrence in the same
   span, falling back to the table, fixes 65,261 table misses and breaks
   only 3,502. Carrying the map into later spans fails:
   - The member's last value fixes 66,738 misses but breaks 34,328.
   - Where the previous copy span of the slot deviated on an ID, the next
     span's first occurrence takes the previous value 972 times. It takes
     the table 8,053 times and a new value 12,300 times. This holds even
     when the next span continues the same base region (43 / 206 / 55).
   - At a first occurrence whose member last value differs from the table,
     the final word equals the table 30,826 times and the last value
     only 1,477 times.
2. **First occurrences follow the span's delta.** 62,665 of the 102,562
   first occurrences in a span that differ from both the table and the
   member's last value equal *table + the span's last deviation delta*
   (57,867 in Wicked).
   In Wicked a new ID 1–8 above the last deviating ID, and above every
   deviating ID so far, follows the delta 75% of the time. In Sascha
   Slang and Skia that rate is 16–31%. Beyond ±8 it is at most 11%.
3. **Run starts carry the information.** In Wicked P=8 the 79,918 deviating
   distinct IDs form 18,767 runs of consecutive distinct IDs with one table
   delta (17,511 with one raw delta). The other packs show little run
   structure (runs ≈ 0.8 × values). The run starts roughly match Wicked's
   17,917 Tier 1 escapes. Anchoring those escapes at the member's maximum
   decoded ID + 1 hits 1,331 exactly. An oracle choice among three anchors
   (prediction, prediction + span delta, prediction + previous span delta)
   only shortens the escape from 4.7 to 2.7 log2 units before paying for
   the choice.
4. **Non-inherited ID operands are a separate, larger lever on Wicked.**
   Non-site patch positions cost 156.9k bits in Wicked P=8, more than all
   inherited-site positions. 24,713 of those patches sit on a copied word
   whose raw value equals an ID seen earlier in the span. 24,375 of them
   take exactly that ID's (table) value. They are ID operands missing from
   the inherited ID positions. Only 12.9% of such words are patched, so
   flagging them without instruction framing would roughly break even. Fix
   this in ID-position derivation, not with span maps.

## The coder

`tools/research/arxp_span_map.cpp` implements one `joint::PatchStream` per
coded block. It replaces the hybrid positions + Tier 1 values of each copy
span and walks the span in word order. At each inherited ID site it decides
whether the final word deviates from a local prediction. The position
contexts can therefore use every final word already decoded in the span:

- **Prediction (`repeat`).** At a site whose base ID occurred earlier in
  this span, the prediction is that occurrence's final word. Otherwise it
  is the remap table. The map is cleared for each span with a generation
  stamp and needs no signalling.
- **Classes.** Repeat sites form two lazy classes (earlier occurrence on or
  off the table). Other sites follow the hybrid: flags at hot sites (the
  member's history says the ID was patched in its last span, with contexts
  for the previous hot flag and remapping) and lazy skip lists for four
  cold classes (history unseen or unpatched × remapped).
- **Near flags (`near`).** After a deviation in the span, a first
  occurrence within ±8 of the last deviating base ID gets an adaptive flag.
  Its contexts are the distance bucket (7) and whether it lies above every
  deviating ID so far.
- **Lazy counts (`lc`).** Each class's deviation count is coded at the
  class's first site in the walk, with the context "has the span deviated
  yet". The skips follow. Without `lc`, counts are coded before the walk,
  and only for classes that can occur in the span. That requires a
  first-occurrence pre-pass.
- **Values.** Tier 1 (`joint::SiteValues`, a per-site view of the existing
  coder) receives the prediction as `mapped`. Where the temporary map
  overrides the table, the table word is an extra first candidate (source
  6). Non-site patches keep the hybrid count and skips over non-site words
  (coded before the walk). Their values use Tier 1, interleaved in word
  order, including the existing non-ID table lookup.
- **Per-block choice (`sel:`).** The bake encodes every coded block with
  both the rich-local stream and the new one, and keeps the shorter command
  stream. Bit 4 of the existing ARXK block mode byte records the choice,
  so the selection adds no bytes. A format of its own would need at least
  that bit.

Causality and parallel independence: the decoder receives only the
container bytes. Its state is the block's adaptive models, the member's
hybrid history and the span's temporary map. Each block starts fresh. No
state crosses blocks or stages, and residual and remap scheduling are
unchanged. The encoder runs the same walk with known final words. For the
lazy classes, the encoder's dry run computes the counts and skip indices.

## Results (real bytes, round-tripped)

`seq` is the new coder with every feature off (hybrid classes, sequential
order). It is 0.01% larger than rich-local because the non-site count has
a slightly different context, which confirms the anchor. `repeat` adds the
temporary map, and `repeat+near+lc` adds the near flags and lazy counts.
All three are always on. `sel:` picks per block.

| P | Group | v2 | rich-local | seq | repeat | repeat+near+lc | sel:repeat+near+lc |
|---|---|---:|---:|---:|---:|---:|---:|
| 1 | Dev-8 | 800,927 | 696,110 | -0.01% | +1.02% | +1.11% | **+1.12%** |
| 1 | Held-out 2 | 130,561 | 115,413 | -0.01% | +0.11% | +0.28% | **+0.28%** |
| 1 | All 10 | 931,488 | 811,523 | -0.01% | +0.89% | +0.99% | **+1.00%** |
| 8 | Dev-8 | 943,307 | 801,970 | -0.01% | +1.14% | +1.28% | **+1.30%** |
| 8 | Held-out 2 | 139,688 | 122,198 | -0.01% | +0.06% | +0.20% | **+0.26%** |
| 8 | All 10 | 1,082,995 | 924,168 | -0.01% | +1.00% | +1.14% | **+1.16%** |
| 16 | Dev-8 | 1,016,795 | 888,103 | -0.01% | +1.01% | +1.14% | **+1.16%** |
| 16 | Held-out 2 | 145,049 | 126,822 | -0.00% | +0.04% | +0.17% | **+0.24%** |
| 16 | All 10 | 1,161,844 | 1,014,925 | -0.01% | +0.89% | +1.01% | **+1.04%** |
| All | Dev-8 | 2,761,029 | 2,386,183 | -0.01% | +1.06% | +1.18% | **+1.19%** |
| All | Held-out 2 | 415,298 | 364,433 | -0.01% | +0.07% | +0.22% | **+0.26%** |
| All | All 10 | 3,176,327 | 2,750,616 | -0.01% | +0.93% | +1.05% | **+1.07%** |

Percentages are savings against rich-local. Rich-local itself saves
13.40% against v2 overall. The best variant saves 14.33% against v2.

Per trace (bytes; `sel` blocks = coded blocks that chose the new stream):

| Trace | v2 | rich-local | repeat | repeat+near+lc | sel:repeat+near+lc | seq | saved vs rich-local | sel blocks |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 0ad-p1 | 31,080 | 28,595 | 28,622 | 28,631 | 28,595 | 28,599 | 0.00% | 0 |
| 0ad-p8 | 39,668 | 36,477 | 36,500 | 36,528 | 36,475 | 36,482 | 0.01% | 1 |
| 0ad-p16 | 43,233 | 39,680 | 39,685 | 39,706 | 39,673 | 39,686 | 0.02% | 3 |
| angle-p1 | 17,109 | 15,745 | 15,755 | 15,747 | 15,745 | 15,747 | 0.00% | 0 |
| angle-p8 | 19,079 | 17,769 | 17,796 | 17,786 | 17,763 | 17,770 | 0.03% | 3 |
| angle-p16 | 20,607 | 19,020 | 19,046 | 19,043 | 19,013 | 19,019 | 0.04% | 4 |
| lumos-p1 | 84,131 | 79,657 | 79,661 | 79,631 | 79,631 | 79,660 | 0.03% | 1 |
| lumos-p8 | 107,868 | 104,477 | 104,501 | 104,464 | 104,454 | 104,478 | 0.02% | 5 |
| lumos-p16 | 139,370 | 136,754 | 136,788 | 136,768 | 136,749 | 136,757 | 0.00% | 2 |
| quake3e-p1 | 8,442 | 7,792 | 7,770 | 7,757 | 7,757 | 7,792 | 0.45% | 1 |
| quake3e-p8 | 13,350 | 12,532 | 12,519 | 12,517 | 12,510 | 12,533 | 0.18% | 3 |
| quake3e-p16 | 15,226 | 13,690 | 13,668 | 13,668 | 13,664 | 13,690 | 0.19% | 9 |
| sascha_glsl-p1 | 69,705 | 64,482 | 64,516 | 64,462 | 64,462 | 64,488 | 0.03% | 1 |
| sascha_glsl-p8 | 74,394 | 69,021 | 69,040 | 68,986 | 68,954 | 69,027 | 0.10% | 4 |
| sascha_glsl-p16 | 77,294 | 70,998 | 70,999 | 70,935 | 70,893 | 71,005 | 0.15% | 6 |
| sascha_hlsl-p1* | 62,064 | 56,128 | 56,213 | 56,113 | 56,113 | 56,133 | 0.03% | 1 |
| sascha_hlsl-p8* | 68,065 | 61,229 | 61,369 | 61,281 | 61,224 | 61,238 | 0.01% | 1 |
| sascha_hlsl-p16* | 71,272 | 64,265 | 64,397 | 64,308 | 64,240 | 64,269 | 0.04% | 5 |
| sascha_slang-p1 | 65,744 | 58,617 | 58,611 | 58,570 | 58,570 | 58,622 | 0.08% | 1 |
| sascha_slang-p8 | 72,100 | 64,558 | 64,579 | 64,542 | 64,511 | 64,562 | 0.07% | 3 |
| sascha_slang-p16 | 76,150 | 68,239 | 68,295 | 68,248 | 68,207 | 68,243 | 0.05% | 8 |
| skia-p1* | 68,497 | 59,285 | 59,075 | 58,979 | 58,979 | 59,288 | 0.52% | 1 |
| skia-p8* | 71,623 | 60,969 | 60,761 | 60,670 | 60,661 | 60,974 | 0.51% | 7 |
| skia-p16* | 73,777 | 62,557 | 62,375 | 62,296 | 62,277 | 62,558 | 0.45% | 13 |
| wicked-p1 | 469,657 | 395,285 | 389,045 | 388,550 | 388,550 | 395,328 | 1.70% | 1 |
| wicked-p8 | 554,594 | 445,702 | 437,422 | 436,410 | 436,410 | 445,767 | 2.08% | 9 |
| wicked-p16 | 534,138 | 440,700 | 432,363 | 431,409 | 431,409 | 440,755 | 2.11% | 17 |
| xenia-p1 | 55,059 | 45,937 | 45,033 | 45,022 | 45,022 | 45,938 | 1.99% | 1 |
| xenia-p8 | 62,254 | 51,434 | 50,464 | 50,454 | 50,454 | 51,436 | 1.91% | 9 |
| xenia-p16 | 110,777 | 99,022 | 98,250 | 98,244 | 98,232 | 99,021 | 0.80% | 10 |

\* held out.

The always-on variants lose up to 0.23% on small or held-out packs
(Sascha HLSL with `repeat`), so the per-block choice matters. Choosing per
block, no trace grows.

### Estimates and ceilings

These are separate from the real bytes above. In the `seq` encoder, which
is equivalent to rich-local, inherited-site positions and values cost the
following model bits:

| P | rich-local B | ID-site positions (bits/8) | ID-site values (bits/8) | Ceiling if every inherited-site patch were free |
|---|---:|---:|---:|---:|
| 1 | 811,523 | 35,599 | 42,560 | 9.63% |
| 8 | 924,168 | 40,424 | 48,857 | 9.66% |
| 16 | 1,014,925 | 38,794 | 45,040 | 8.26% |

No ID mapping scheme can save more than this ceiling (an oracle) without
also changing non-site patches, remaps or residuals. The best practical
variant recovers about 11% of it. Most of the rest is first-occurrence
signalling: 317,891 site deviations remain across the 30 traces with
`repeat+near+lc` (480,064 in `seq`), and 103,262 of them are escapes.

In Wicked P=8 (always on, `repeat+near+lc`, model bits), the remaining site
costs are:

| Item | Bits |
|---|---:|
| Has-patches flags | 11.3k |
| Hot flags (24.0k deviations) | 11.2k |
| Near flags (38.7k deviations) | 25.7k |
| Repeat classes, counts + skips (7.3k deviations) | 35.5k |
| Cold classes, counts + skips (17.1k deviations) | 70.6k |
| Site values (87.2k; 17.9k escapes, 57.6k same-delta hits) | 209.0k |
| Non-site positions | 156.9k |
| Non-site values | 45.5k |

## Decode time

`arixv_arxp_span_map time` bakes each variant, then decodes it 1 + 11 times
in memory with the persistent worker pool from the rich-local benchmark.
It alternates which variant goes first and reports the median of the 11
timed runs. The timed region and the decoder are those of
`arxp_live.cpp`; only the patch stream differs. The setup:

- Release build (`-O3`, GCC 15.2, no LTO), CPUs 0–15 of this 32-thread
  host via `taskset`, workers = min(P, 16).
- Every run held the exclusive `flock` on
  `/tmp/arixv-neon-experiments-perf.lock`.
- **Noise:** processes from another session (`arixv_arxp_replan`, 2–7 at
  a time) did not take the lock and kept the load average at 2.7–8.9.
  Absolute times drifted by up to 25% between passes, for example
  rich-local at P=8 summed to 67.6–94.7 ms. Compare within a pass only.

Sum of the ten per-pack medians (ms), with `sel:repeat+near+lc` and
always-on `repeat` relative to rich-local in the same pass:

| Pass | P | rich-local | repeat | sel:repeat+near+lc | Wicked, sel vs rich-local |
|---|---:|---:|---:|---:|---:|
| c | 1 | 259.57 | +4.3% | −0.3% | −0.7% |
| c | 8 | 67.55 | +3.1% | −0.0% | +0.3% |
| c | 16 | 63.39 | +1.8% | −1.6% | −3.4% |
| d | 1 | 272.41 | +4.6% | +0.2% | +0.3% |
| d | 8 | 94.69 | +7.7% | +3.4% | +5.2% |
| d | 16 | 80.48 | −1.1% | −2.5% | −3.1% |
| e | 1 | 250.97 | +5.3% | +0.8% | +1.1% |
| e | 8 | 81.25 | +2.9% | +2.7% | +3.4% |
| e | 16 | 61.94 | +2.6% | −0.6% | +0.1% |

The first implementation measured +10.5–15.6% at P=1 (Wicked P=1 141 →
172 ms) in three passes. Two decoder changes, which do not alter the
bitstream, removed that cost:

- Interleaving the temporary map's generation and value into one array.
- Building the span's site list without per-site `push_back`. With lazy
  counts the decoder also needs no first-occurrence pre-pass, and spans
  with no deviation take a fast path.

Always-on `repeat` still runs the pre-pass because its class counts precede
the walk. It stays 2–8% slower. `perf` was not available
(`perf_event_paranoid` = 4), so there is no profile.
## Complexity

- **Decoder state per block worker:**
  - One array of (generation, value) `uint32_t` pairs as long as the
    largest base max ID seen (peak 25,290 entries, about 198 KiB, on
    Xenia). It could shrink with 16-bit generations or a small
    direct-mapped table.
  - The hybrid member history, which already exists.
  - Tier 1 state, unchanged: a 12 KiB cache.
  - About 20 more adaptive models.
- **Work per inherited site:**
  - In spans with a deviation: one walk step (temporary-map read/write,
    history read, class choice) and the existing Tier 1 cache update.
  - In spans without one: a has-patches flag, a history scan, the Tier 1
    observe and the history write, as in rich-local.
  - Rich-local already walks every site twice (hybrid and Tier 1).
- **Binary decisions:** near flags at first occurrences within ±8 of the
  span's last deviation, plus lazy class counts. Repeat sites cost no
  per-site decision.
- **Encoder:** the walk runs three times per span (dry run, skip indices,
  coding). With `sel:` the encoder codes every block twice.
- **No cross-block or cross-stage state.** Stage-1 publication, residual
  resumption and remap tables are unchanged.

## Negative findings

- Cross-span carry of local maps in any form (member last value, previous
  span of the slot, continuations of the same base region) mostly breaks
  stable mappings. Local exceptions do not persist beyond a span.
- Sending only repeats whose earlier occurrence deviated to the repeat
  class (`rdev`) was worse: dev-8 P=8 gained 0.85% instead of 1.22%.
  Taking all repeats out of the cold skip lists is part of the gain.
- One repeat class instead of two (`repeat1`) cost 0.03 percentage points.
- A context on the hot flags for "span deviated yet" (`hotdev`) did not
  help. Near flags only above the last deviation (`nearpos`) are within
  noise of ±8.
- Fresh-ID anchors (member maximum + 1, last deviation + 1) and choosing
  between span and previous-span deltas do not make escapes cheap enough to
  pay for signalling.
- Signalled span-local runs would mainly replace near flags, which cost
  about 0.66 bits per deviation in Wicked. The run start (new delta) costs
  the same either way.

## Limitations

- Frozen layout, base choices, span boundaries and remap tables. The
  planner was not re-run with cheaper patches, which could favour longer
  copies.
- The per-block choice compares command-stream lengths under fresh models
  and is greedy per block.
- Encoder-side model-bit breakdowns are estimates. Only the totals in the
  results tables are real bytes.
- The experimental decoder is a research prototype for trusted,
  self-generated inputs. It has no input hardening.
- The anchor `seq` differs from rich-local by 0.01% because of the
  non-site count context. Percentages compare against the real rich-local
  bytes.

## Validation

- **Bake and decode.** All 150 bakes (30 traces × 5 variants) were baked
  twice with identical bytes and decoded from the container bytes alone,
  reproducing every module. 90 always-on bakes also matched each decoded
  span's patches against the encoder's (`ARIXV_SM_DEBUG=1`).
- **Reference.** The rich-local reference matches `confirm.csv` sizes and
  FNV-1a hashes on all 30 traces.
- **Research tests.** `ctest` in the research build passes 22 of 23 tests.
  New are `arxp_span_map_test` (every variant on goldens 09–13) and
  `arxp_span_map_debug_test`. `arxp_live_test` and `arxp_joint_test` cover
  the refactored decoder and bake. `arxp_patch_value_exp_test` covers the
  seventh Tier 1 source slot.
- **Default preset.** `ctest --preset default` passes 11 of 12.
- **`check_generated`.** It fails in both builds only because this
  worktree's `grammar-deps/spirv-headers` is at 29981f6. Against main's
  pinned 02c0394 (`deps/grammar-sources.lock.json`),
  `scripts/gen_grammar_tables.py --grammar-dir <main>/grammar-deps/... --check`
  passes.
- **Sanitizers.** ASan/UBSan builds of the tool round-trip goldens 09–13,
  0ad P=8, Skia P=16, Xenia P=8, Sascha HLSL P=1 and Wicked P=16 with four
  variants each, with no reports.
- **Not run.** `fuzz-smoke` was not run because no model, tracker or pack
  code changed, and the experimental decoder is not fuzzed.

## Reproduction

```bash
cmake -S . -B build/research -DARIXV_BUILD_RESEARCH_PACK=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build/research -j4 --target arixv_arxp_span_map
ctest --test-dir build/research -R 'arxp_(span_map|live|joint)' --output-on-failure
D=/home/esw/dev/arix-v/build/budget-71039d5
mkdir -p build/span-map
ls $D/*.arxt | xargs -P4 -I{} sh -c 'build/research/arixv_arxp_span_map bake \
  --variants rich-local,seq,repeat,repeat+near+lc,sel:repeat+near+lc {} \
  > build/span-map/bake-$(basename {} .arxt).csv'
cat build/span-map/bake-*.csv > build/span-map/bake.csv
build/research/arixv_arxp_span_map analyze $D/*.arxt > build/span-map/analyze.csv
# Other analyses: analyze --original, carry, runs, nonsite (see main).
# Timing: Release build, exclusive lock, CPUs 0-15, workers = min(P, 16).
cmake -S . -B build/research-rel -DARIXV_BUILD_RESEARCH_PACK=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build/research-rel -j4 --target arixv_arxp_span_map
for p in 8 16 1; do w=$((p < 16 ? p : 16))
  flock -x /tmp/arixv-neon-experiments-perf.lock taskset -c 0-15 \
    build/research-rel/arixv_arxp_span_map time $w 11 \
    rich-local,repeat,sel:repeat+near+lc $D/*-p$p.arxt > build/span-map/time-p$p.csv
done
python3 scripts/bench/arxp_span_map_summary.py build/span-map/bake.csv \
  build/span-map/analyze.csv build/span-map/time-p*.csv
```

`ARIXV_SM_DETAIL=1` prints per-class model bits and Tier 1 hit sources for
each bake. `ARIXV_SM_DEBUG=1` compares each decoded span's patches with
the encoder's. It is valid for always-on variants with one worker, as in
`bake`.
