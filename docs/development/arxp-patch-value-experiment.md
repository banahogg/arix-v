# ARXP v2 causal patch-value prediction experiment (research)

Research-only evaluation of richer causal patch-value predictors and coding on
ARXP v2 decision traces (`tools/research/arxp_trace.{h,cpp}`,
[`docs/development/arxp-trace.md`](arxp-trace.md)). Nothing in `src/` or
`include/` is modified; the v2 format, public API, and production binaries are
unchanged.

## Summary

- **Headline result (all 10 packs × `P=1, 8, 16`, 30 frozen `71039d5` traces,
  3,176,327 B total):** net whole-pack savings after 1-bit/block mode signalling
  and command-length varint framing:
  - `patch-learned` (existing `arxp_trace` baseline): **0.61%** all / **0.35%**
    non-Xenia / **0.17%** non-Xenia/Wicked / **0.29%** held-out (`Skia` +
    `Sascha HLSL`).
  - `practical-tier1` (12 KiB fixed cache, no Tier-2 or literal tracking):
    **3.51%** all (**5.8×** `patch-learned`, +92.1 KB) / **3.34%** non-Xenia
    (**9.5×**) / **0.89%** non-Xenia/Wicked (**5.2×**) / **1.28%** held-out
    (**4.4×**, +4.1 KB).
  - `practical-tier2` (adds compact Tier-2 recent offsets, base-slot history,
    neighboring & literal IDs): **3.57%** all (**5.9×**, +93.9 KB) / **3.39%**
    non-Xenia (**9.7×**) / **0.84%** non-Xenia/Wicked (**4.9×**) / **1.16%**
    held-out (**4.0×**).
  - `practical-patchonly` (same 12 KiB cache updated **only on patches** — zero
    work on unpatched copied IDs): **3.27%** all (**92%** of `tier2` with 0 vs
    9.68M copied-ID cache writes) / **3.06%** non-Xenia / **0.89%** held-out.
- **Zero pack-level regressions** across all 30 traces vs `current` for all five
  practical modes, and zero pack-level regressions vs `patch-learned` for
  `patch-rich-trace`, `practical-patchonly`, `practical-tier1`,
  `practical-tier2`, and `practical-tier2-blkopt`.
- **Constructive proof of decodability & causality:** every practical mode was
  encoded and decoded bit-for-bit identically through real
  `RangeEncoder`/`RangeDecoder` streams on all 580,438 patches across all 30
  frozen traces (2,902,190 patch round-trips), and verified by lookahead-mutation
  causality tests (`arxp_patch_value_exp_test`).

## Holdout discipline and corpus

- **Traces:** frozen read-only `main` (`71039d5`) traces at
  `/home/esw/dev/arix-v/build/budget-71039d5/*-p{1,8,16}.arxt` (10 packs × 3
  parallelism widths, `--oracle=inst`).
- **Tuning / design split:**
  - **Development (8 packs, 24 traces):** `0ad`, `angle`, `lumos`, `quake3e`,
    `sascha_glsl`, `sascha_slang`, `wicked`, `xenia`. All feature exploration,
    ablations, candidate ordering, cache sizing, and escape-coder choices were
    performed exclusively on these 8 packs.
  - **Held-out (2 packs, 6 traces):** `skia` and `sascha_hlsl` (marked `[H]` in
    tables). Neither trace was inspected during design; both were evaluated only
    after the implementation and tests were frozen.

## Why `patch-learned` left most non-Xenia savings on the table

Analysis on the 8 dev packs identified four main gaps in `patch-learned`:

1. **Unremapped `!at_id` words that are real IDs.** Derived ID inheritance
   (`ScanRange` / `OpExtInst`) leaves some copied ID operands outside
   `base->ids` (`at_id == false`, `target_id == true`). On `wicked-p8`, 18.4% of
   patches (32% of patch-value bytes, 21.5 KB) have `!at_id`, yet **80.6%** of
   them match `slot.map[base_word]` directly; on `0ad-p8`, **44.1%** of `!at_id`
   patches match `slot.map[base_word]`. `patch-learned` skipped `!at_id`
   lookups, even though `slot.map` is already resident in `src/pack_bulk.cpp`.
2. **Sequential SSA base-neighbor interpolation.** When a base ID `b` has not
   yet appeared in the member, nearby base IDs `b ± d` often have. Predicting
   `cache[b - d] + d` (or `cache[b + d] - d`) added **+1.1 pp** across the dev
   corpus alone and nearly doubled non-Xenia/Wicked savings.
3. **Static ordering and mixed rank probabilities.** In `ScorePatchValues`,
   `rank[k]` mixes distinct candidate sources into one probability, and
   `learned_exact` is always tested before `same_delta`. On 7/8 dev packs
   `learned_exact` is stronger, whereas on Wicked `same_delta` is stronger
   (72.1% hit rate). Giving agreement (`learned == same_delta`) its own `Prob`
   and causally ordering `learned` vs `same_delta` by whichever currently has
   the smaller `Prob::value()` (higher `P(hit=1)`) added **+0.30 pp** overall
   (+1.0 pp on Xenia, +0.39 pp on Wicked) with zero extra state or signalling.
4. **Redundant and unanchored escape coding.** `ScorePatchValues` re-codes
   `patch_same_delta` on escapes even after testing `same_delta`, codes
   `is_zero` even though `actual != mapped`, mixes `at_id` and `!at_id` escapes
   in one `FullU32Model`, uses asymmetric `ZigZag` instead of `sign + Gamma(|d|)`,
   and anchors every escape at `mapped` instead of the closest already-tested
   prediction (`slot.map[base_word]` for `!at_id`, or `interp` / near base-slot
   extrapolation for `at_id`).

## Experiment ladder: baselines, practical estimates, and oracle bounds

| Mode | Cost label | Description |
|---|---|---|
| `patch-null` | `model` | Exact baseline reconciliation (`baseline_reproduced = 1`, `coding_saving = 0`, no hypothetical overhead). |
| `patch-learned` | `estimate` | Existing `arxp_trace` 3-candidate predictor (`ScorePatchValues`, unbounded `std::unordered_map`). |
| `patch-rich-trace` | `estimate` | Richer causal `PatchPredictor` (12 KiB cache + `±4` interp + slot MRU deltas + recent IDs) under **unmodified** `ScorePatchValues` (`max_candidates = 4`). Isolates predictor gain from coder gain. |
| `practical-nocache` | `estimate` | Zero learned cache (~1 KiB stack state): `!at_id` remap lookup, `same_delta`, Tier-2 (recent slot/member offsets, base-slot raw delta, recent actuals, neighbor & literal IDs), signed non-zero escape. |
| `practical-patchonly` | `estimate` | 1024-entry direct-mapped cache (12 KiB/block, O(1) generation clear) updated **only on patches** (0 unpatched copied-ID updates), `±4` interp, Tier-1 + Tier-2 (cap 8), anchored signed escape. |
| `practical-tier1` | `estimate` | 1024-entry cache updated on copied IDs & patches, **Tier-1 only** (`!at_id` remap, agreement + dynamic `learned`/`same_delta`, `±4` interp) + interp-anchored signed escape. No Tier-2, no literal-span ID tracking. |
| `practical-tier2` | `estimate` | 1024-entry cache updated on copied IDs & patches, Tier-1 (`±8` interp) + compact Tier-2 (cap 12, shared adaptive bit-tree: base-slot linear extrapolation, raw delta, slot/member MRU deltas, recent actuals, neighbor & literal IDs) + anchored signed escape. |
| `practical-tier2-blkopt` | `estimate` | Same decoder as `practical-tier2`; encoder picks per-block `min(baseline, new)` using the already-charged 1-bit block flag. |
| `O:rich0` (`oracle.rich_static`) | `oracle` | **Optimistic bound (not practical):** unbounded member & block maps, base instruction framing (`word_in_inst`), wide neighbor/next-remapped candidates, per-member empirical binary decision entropy + per-block empirical order-0 escape entropy, zero distribution cost, oracle per-block best-of-two, zero mode bit. |
| `O:zero` (`oracle.zero_val_ceiling`) | `oracle` | **Hard ceiling:** every patch value costs 0 bits, adjusted for command-length varint framing. |

All practical estimates (`estimate`) use strictly causal decoder-available state
(no base `inst_begin` framing), reset adaptive models per block, and charge **1
mode bit per coded block with patches** plus the **command-length varint framing
change**.

## Results: per pack and width

Values are **net whole-pack savings** (`%` of pack bytes, positive = smaller).
`p-val` is the baseline `patch_same_delta + patch_delta` share of the pack
(`model`). `[H]` marks held-out packs.

| Trace | Pack (B) | p-val | p-learn | rich-tr | nocache | patchon | tier1 | tier2 | t2-blko | O:rich0 | O:zero |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 0ad-p1 | 31,080 | 3.91% | 0.10% | 0.23% | 1.00% | 1.07% | 1.27% | 1.17% | 1.17% | 2.49% | 3.92% |
| 0ad-p8 | 39,668 | 3.69% | 0.05% | 0.22% | 0.71% | 0.81% | 1.01% | 0.93% | 0.93% | 2.49% | 3.69% |
| 0ad-p16 | 43,233 | 3.96% | 0.05% | 0.21% | 0.65% | 0.77% | 1.04% | 0.94% | 0.94% | 2.67% | 3.96% |
| angle-p1 | 17,109 | 5.57% | 0.41% | 0.56% | 0.49% | 1.06% | 1.26% | 1.27% | 1.27% | 3.01% | 5.57% |
| angle-p8 | 19,079 | 4.75% | 0.23% | 0.33% | 0.31% | 0.75% | 0.95% | 0.95% | 0.95% | 2.89% | 4.76% |
| angle-p16 | 20,607 | 5.14% | 0.15% | 0.30% | 0.28% | 0.79% | 1.00% | 0.92% | 0.93% | 3.25% | 5.14% |
| lumos-p1 | 84,131 | 2.89% | 0.11% | 0.17% | 0.26% | 0.43% | 0.50% | 0.56% | 0.56% | 1.10% | 2.89% |
| lumos-p8 | 107,868 | 1.65% | 0.04% | 0.08% | 0.13% | 0.23% | 0.29% | 0.30% | 0.30% | 0.72% | 1.65% |
| lumos-p16 | 139,370 | 1.02% | 0.01% | 0.02% | 0.07% | 0.10% | 0.15% | 0.15% | 0.15% | 0.45% | 1.02% |
| quake3e-p1 | 8,442 | 6.82% | 0.43% | 0.62% | 0.83% | 1.34% | 1.24% | 1.40% | 1.40% | 3.61% | 6.82% |
| quake3e-p8 | 13,350 | 4.76% | 0.19% | 0.29% | 0.47% | 0.87% | 0.87% | 0.90% | 0.91% | 2.99% | 4.76% |
| quake3e-p16 | 15,226 | 5.22% | 0.28% | 0.57% | 0.63% | 1.10% | 1.31% | 1.27% | 1.27% | 3.52% | 5.23% |
| sascha_glsl-p1 | 69,705 | 5.55% | 0.23% | 0.26% | 0.53% | 0.80% | 0.96% | 0.95% | 0.95% | 2.44% | 5.55% |
| sascha_glsl-p8 | 74,394 | 4.76% | 0.16% | 0.20% | 0.37% | 0.62% | 0.79% | 0.74% | 0.74% | 2.33% | 4.76% |
| sascha_glsl-p16 | 77,294 | 5.13% | 0.16% | 0.21% | 0.39% | 0.64% | 0.81% | 0.76% | 0.76% | 2.55% | 5.13% |
| sascha_hlsl-p1 [H] | 62,064 | 6.00% | 0.14% | 0.19% | 0.15% | 0.51% | 0.96% | 0.79% | 0.79% | 2.52% | 6.00% |
| sascha_hlsl-p8 [H] | 68,065 | 5.66% | 0.10% | 0.14% | 0.05% | 0.35% | 0.81% | 0.62% | 0.62% | 2.58% | 5.66% |
| sascha_hlsl-p16 [H] | 71,272 | 5.37% | 0.08% | 0.13% | 0.02% | 0.33% | 0.76% | 0.58% | 0.58% | 2.56% | 5.37% |
| sascha_slang-p1 | 65,744 | 6.63% | 0.15% | 0.27% | 0.54% | 0.90% | 1.17% | 1.10% | 1.10% | 2.86% | 6.63% |
| sascha_slang-p8 | 72,100 | 5.26% | 0.11% | 0.20% | 0.36% | 0.65% | 0.89% | 0.82% | 0.82% | 2.56% | 5.26% |
| sascha_slang-p16 | 76,150 | 4.95% | 0.09% | 0.20% | 0.27% | 0.55% | 0.77% | 0.68% | 0.68% | 2.49% | 4.95% |
| skia-p1 [H] | 68,497 | 7.02% | 0.52% | 0.92% | 0.88% | 1.57% | 1.89% | 1.85% | 1.85% | 3.56% | 7.02% |
| skia-p8 [H] | 71,623 | 6.50% | 0.45% | 0.77% | 0.75% | 1.38% | 1.70% | 1.64% | 1.64% | 3.47% | 6.50% |
| skia-p16 [H] | 73,777 | 6.18% | 0.40% | 0.65% | 0.61% | 1.17% | 1.51% | 1.42% | 1.43% | 3.31% | 6.18% |
| wicked-p1 | 469,657 | 10.00% | 0.46% | 2.62% | 3.72% | 4.70% | 5.00% | 5.13% | 5.13% | 5.98% | 10.00% |
| wicked-p8 | 554,594 | 12.13% | 0.57% | 3.44% | 5.10% | 6.29% | 6.63% | 6.79% | 6.79% | 7.72% | 12.13% |
| wicked-p16 | 534,138 | 10.11% | 0.51% | 2.47% | 3.46% | 4.50% | 4.85% | 4.98% | 4.98% | 6.01% | 10.11% |
| xenia-p1 | 55,059 | 20.50% | 5.10% | 5.90% | 2.93% | 7.88% | 7.43% | 7.75% | 7.75% | 10.99% | 20.51% |
| xenia-p8 | 62,254 | 20.75% | 5.00% | 5.69% | 2.77% | 7.64% | 7.13% | 7.53% | 7.53% | 12.05% | 20.75% |
| xenia-p16 | 110,777 | 8.90% | 2.74% | 3.21% | 1.19% | 3.96% | 3.87% | 3.93% | 3.93% | 5.87% | 8.90% |

## Results: aggregates vs current and `patch-learned`

Byte-weighted net whole-pack savings (mode signalling across all 247 blocks with
patches totals 30.9 B; command-length varint framing delta totals −1 B):

| Subset | Pack (B) | p-val | p-learn | rich-tr | nocache | patchon | tier1 | tier2 | t2-blko | O:rich0 | O:zero |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| All (30 traces) | 3,176,327 | 8.37% | 0.61% | 1.85% | 2.33% | 3.27% | 3.51% | 3.57% | 3.57% | 4.87% | 8.37% |
| All non-Xenia (27) | 2,948,237 | 7.87% | 0.35% | 1.64% | 2.36% | 3.06% | 3.34% | 3.39% | 3.39% | 4.57% | 7.87% |
| Non-Xenia/Wicked (24) | 1,389,848 | 4.58% | 0.17% | 0.28% | 0.38% | 0.67% | 0.89% | 0.84% | 0.84% | 2.29% | 4.58% |
| Dev 8 packs (24) | 2,761,029 | 8.71% | 0.66% | 2.06% | 2.62% | 3.63% | 3.84% | 3.93% | 3.93% | 5.15% | 8.71% |
| Dev 7 non-Xenia (21) | 2,532,939 | 8.15% | 0.36% | 1.83% | 2.67% | 3.42% | 3.68% | 3.76% | 3.76% | 4.82% | 8.15% |
| **Held-out 2 (6)** | **415,298** | **6.12%** | **0.29%** | **0.47%** | **0.42%** | **0.89%** | **1.28%** | **1.16%** | **1.16%** | **3.01%** | **6.12%** |
| All P=1 | 931,488 | 8.61% | 0.63% | 1.83% | 2.27% | 3.21% | 3.44% | 3.51% | 3.51% | 4.75% | 8.61% |
| All P=8 | 1,082,995 | 9.31% | 0.65% | 2.20% | 2.92% | 3.94% | 4.18% | 4.25% | 4.25% | 5.62% | 9.31% |
| All P=16 | 1,161,844 | 7.31% | 0.55% | 1.54% | 1.83% | 2.69% | 2.94% | 2.97% | 2.97% | 4.28% | 7.31% |
| Non-Xenia P=1 | 876,429 | 7.86% | 0.35% | 1.57% | 2.23% | 2.92% | 3.19% | 3.24% | 3.24% | 4.36% | 7.86% |
| Non-Xenia P=8 | 1,020,741 | 8.61% | 0.38% | 1.99% | 2.93% | 3.71% | 4.00% | 4.05% | 4.05% | 5.23% | 8.61% |
| Non-Xenia P=16 | 1,051,067 | 7.14% | 0.32% | 1.36% | 1.90% | 2.56% | 2.84% | 2.87% | 2.87% | 4.11% | 7.15% |
| Held-out P=1 | 130,561 | 6.54% | 0.34% | 0.57% | 0.53% | 1.07% | 1.45% | 1.35% | 1.35% | 3.06% | 6.54% |
| Held-out P=8 | 139,688 | 6.09% | 0.28% | 0.46% | 0.41% | 0.88% | 1.26% | 1.14% | 1.14% | 3.04% | 6.09% |
| Held-out P=16 | 145,049 | 5.78% | 0.25% | 0.39% | 0.32% | 0.76% | 1.14% | 1.01% | 1.01% | 2.94% | 5.78% |

Absolute net byte totals across all 30 traces (Δ vs `patch-learned` in
parentheses):

| Mode | All 30 (B) | Non-Xenia (B) | Held-out 2 (B) | Tier-1 / Tier-2 / Esc |
|---|---:|---:|---:|---|
| `patch-learned` | 19,325.7 | 10,366.3 | 1,191.2 | — |
| `patch-rich-trace` | 58,774.0 (+39,448.3) | 48,429.4 (+38,063.1) | 1,955.8 (+764.6) | — |
| `practical-nocache` | 74,122.9 (+54,797.2) | 69,463.9 (+59,097.7) | 1,736.8 (+545.6) | 68.0% / 15.7% / 16.3% |
| `practical-patchonly` | 103,806.7 (+84,480.9) | 90,334.5 (+79,968.2) | 3,712.3 (+2,521.1) | 78.9% / 6.6% / 14.6% |
| `practical-tier1` | 111,413.4 (+92,087.6) | 98,602.3 (+88,236.0) | 5,313.2 (+4,122.0) | 80.5% / 0.0% / 19.5% |
| `practical-tier2` | 113,263.1 (+93,937.4) | 99,957.3 (+89,591.0) | 4,822.3 (+3,631.1) | 80.5% / 6.4% / 13.1% |
| `practical-tier2-blkopt` | 113,269.3 (+93,943.5) | 99,963.4 (+89,597.1) | 4,825.6 (+3,634.4) | 80.5% / 6.4% / 13.1% |

## CPU, memory, and regression implications

No timed benchmarking was run under concurrent load. Instead, we report exact
state footprints and operation counts against `src/pack_bulk.cpp`:

- **Memory per block (reused across members, zero heap churn):**
  - Adaptive models (`PracticalModels`): ~480 B (2 `FullU32Model`s + 48 `Prob`s;
    compared to ~4 KiB for `bulk::Models`).
  - `FixedBaseCache`: 1,024 × 12 B = **12 KiB** (L1-resident, O(1) generation
    counter reset per member; replaces `patch-learned`'s unbounded
    `std::unordered_map`).
  - Per-member slot & neighbor history (`MemberCausalState`): ~1.1 KiB max for
    16 slots (`kMaxBases`).
  - **No base `inst_begin` framing** is required by any practical mode.
- **CPU work per patch vs per copied ID:**
  - Across all 30 traces (580,438 patches), populating `FixedBaseCache` on
    unpatched copied IDs (`tier1`/`tier2`) performs **9,677,464** cache writes
    (**16.7×** patches; up to **121.7×** on `0ad-p1`), and Tier-2 literal-ID
    tracking performs **978,019** MRU pushes (already-scanned `ScanRange` IDs).
  - **`practical-patchonly`** eliminates **100%** of unpatched copied-ID work
    (0 vs 9.68M writes) and retains **92%** of `tier2`'s total net gain
    (**3.27%** vs **3.57%**, and actually leads on Xenia: 7.64% vs 7.53% at
    P=8 because unpatched IDs do not evict patched entries).
  - **`practical-tier1`** eliminates Tier-2 candidate generation and
    literal-span tracking (0 `literal_id_updates`), yet delivers the **highest**
    savings on non-Xenia/Wicked (**0.89%**) and held-out packs (**1.28%** on
    `Skia` + `Sascha HLSL`). On small packs, Tier-2's `t2_hit_prob` and
    `t2_idx_tree` cold-start cost slightly outweighs Tier-2 hits (6.4% of
    patches), whereas on Wicked (+0.15 pp) and Xenia (+0.35 pp) Tier-2 wins.
  - **Recommendation for any future format study:** evaluate `practical-tier1`
    and `practical-patchonly` (with Tier-1 only) first in timed decode
    benchmarks — they give the cleanest ratio-per-cycle Pareto frontier and
    zero/minimal touch to `CopySpan`.
- **Regressions (pack-level and block-level across 247 coded blocks with
  patches):**
  - Pack-level vs `current`: **0 / 30** regressions for all practical modes.
  - Pack-level vs `patch-learned`: **0 / 30** regressions for
    `patch-rich-trace`, `practical-patchonly`, `practical-tier1`,
    `practical-tier2`, and `practical-tier2-blkopt`. (`practical-nocache` trails
    `patch-learned` on Xenia and Sascha HLSL P=8/16 because it has no learned
    map.)
  - Block-level vs `current`:
    - `practical-nocache`: 30 / 247 blocks regressed (worst −22.62 B).
    - `practical-patchonly`: 16 / 247 blocks regressed (worst −9.29 B).
    - `practical-tier1`: **3 / 247** blocks regressed (worst **−0.63 B**; 0 on
      held-out packs).
    - `practical-tier2`: 11 / 247 blocks regressed (worst −2.40 B).
    - `practical-tier2-blkopt`: worst block capped at **−0.125 B** (the 1-bit
      mode flag alone; 11 blocks fall back to baseline and pay only that bit).

## Reproduction and validation

```bash
cmake -S . -B build/research -DCMAKE_BUILD_TYPE=RelWithDebInfo -DARIXV_BUILD_RESEARCH_PACK=ON
cmake --build build/research -j4 --target arixv_arxp_patch_value_exp arxp_patch_value_exp_test

# Unit tests: baseline reconciliation, real RangeEncoder/RangeDecoder round-trip
# (goldens + synthetic + INT32_MIN/INT32_MAX deltas), lookahead-mutation
# causality checks, signalling/framing invariants, kOracle vs kEstimate checks.
./build/research/arxp_patch_value_exp_test --golden-dir tests/golden

# Full 30-trace evaluation with bit-exact round-trip verification:
./build/research/arixv_arxp_patch_value_exp --summary --verify-roundtrip \
  /home/esw/dev/arix-v/build/budget-71039d5/*-p{1,8,16}.arxt
```
