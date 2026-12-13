# ARXP v2 causal remap encoding experiment (research)

Research-only evaluation of causal compression for ARXP v2 ID remap tables
(`docs/format-arxp.md` §6.3), built on `tools/research/arxp_trace.{h,cpp}`.
All copy-span ID mappings remain fixed: spans, patches, and decoded module bytes
are unchanged. No production codec, format, or public API files under `src/` or
`include/` were modified.

## Summary

- **Remap budget.** Across all 10 corpus packs (`main 71039d5`), baseline remap
  tables account for **16.00%** of pack bytes at `P=1` (149,048 B / 931,488 B),
  **12.15%** at `P=8` (131,612 B / 1,082,995 B), and **11.11%** at `P=16`
  (129,027 B / 1,161,844 B), peaking at 19.8–23.2% on `0ad`.
- **Practical causal net whole-pack gains (all 10 packs, after mode signalling
  and varint framing):**
  - **`remap-local-exact`** (exact frozen runs/overrides & full table; zero
    cross-member state): **+0.41%** (`P=1`), **+0.30%** (`P=8`), **+0.25%**
    (`P=16`), with strong gains on sparse-ID packs (`angle` +1.8–2.2%, `xenia`
    +0.5–1.2%, `sascha_slang` +0.7–1.1%).
  - **`remap-prior-exact-block`** (exact frozen runs/overrides & full table;
    causal in-block graph delta prediction): **+0.80%** (`P=1`), **+0.47%**
    (`P=8`), **+0.36%** (`P=16`).
  - **`remap-prior-block-rmonly`** (strict per-block independence, lightweight
    sparse remap-only history, active-ID exact `gap=64`): **+1.39%** (`P=1`),
    **+0.91%** (`P=8`), **+0.71%** (`P=16`).
  - **`remap-prior-s1s2-rmonly`** (publishes Stage-1 sparse remap edges across
    the Stage-1 → Stage-2 barrier; zero copy-loop instrumentation): **+1.39%**
    (`P=1`), **+0.94%** (`P=8`), **+0.85%** (`P=16`).
  - **`remap-prior-s1s2-1cand`** (Stage-1 → Stage-2 published remap+span edges,
    single deterministic merged-graph/sibling prior with 1 adaptive bit,
    active-ID exact `gap=64`): **+1.65%** (`P=1`, 15,370 B / 10.3% of remap),
    **+1.05%** (`P=8`, 11,360 B / 8.6% of remap), **+0.93%** (`P=16`, 10,764 B
    / 8.3% of remap). Peaks at **+4.1–5.4%** of whole pack on `0ad` and
    **+2.9–3.8%** on `angle`.
- **Holdout generalization.** `sascha_hlsl` and `skia` were held out from all
  exploration and tuning. Frozen methods generalized with **0 pack regressions**
  and **0/50 block regressions** across `P=1/8/16` (`HOLDOUT-2` aggregate under
  `remap-prior-s1s2-1cand`: **+1.03%** at `P=1`, **+0.77%** at `P=8`,
  **+0.63%** at `P=16`; `sascha_hlsl` +0.89–1.39%, `skia` +0.37–0.71%).
- **Why most of the remap budget remains.** Cross-module graph composition
  primarily compresses *secondary* base slots (`slot > 0`, ~53% of remap bytes)
  by composing `P_s → ... → P_j → M` through earlier slots of `M`. Primary slots
  (`slot == 0`, ~47% of remap bytes) lack an earlier slot of `M` to compose
  with; even breaking parallel block independence (`oracle.crossblock_prior_adaptive`)
  only reaches **+1.67% / +1.08% / +0.93%** (`P=1/8/16`), and static order-0
  entropy over those cross-block residuals reaches **+2.42% / +1.71% / +1.58%**.
  Thus, practical parallel-independent `remap-prior-s1s2-1cand` captures
  **97–99%** of the adaptive cross-block graph bound.

## Method and experimental hygiene

- **Frozen traces.** 30 traces (`10 packs × {p1, p8, p16}`, `--oracle=inst`,
  `main 71039d5`) read-only from `/home/esw/dev/arix-v/build/budget-71039d5/`.
- **Holdout protocol.** All exploratory analysis, predictor design, and
  ablations used only the 8 dev packs (`0ad`, `angle`, `lumos`, `quake3e`,
  `sascha_glsl`, `sascha_slang`, `wicked`, `xenia`). `sascha_hlsl` and `skia`
  were evaluated once after freezing all code and parameters.
- **Fixed mappings.** Every experiment verifies `map'[x] == frozen_map[x]` on
  every active base ID looked up by any copy span of the slot (so every remapped
  word, span, and patch is bit-identical). `exact` variants additionally verify
  `map'[x] == frozen_map[x]` for every `0 <= x < map_size` and preserve the
  exact frozen `(runs, overrides)` list.
- **Don't-care control.** Because `active-equiv` allows unused base IDs (never
  looked up by copy spans of that slot) to keep predicted values instead of
  being reset to identity, we include `remap-control-id64` (`pred = identity`,
  same `kMaxRunGap = 64` as `BuildRemap`) and `remap-control-idinf` (`gap = ∞`)
  to isolate active-ID re-segmentation from cross-module prediction.
- **Causality and parallel block independence.** Predictors interact through
  `arixv_trace::remap_exp::RemapPredictor` using only decoder-available value
  types (`RemapSlotContext`, `RemapSlotObservation`,
  `FinishedMemberObservation`). Adaptive command models reset per coded block.
  - `kBlockOnly`: each stage-1 and stage-2 block starts with empty graph state.
  - `kStage1PlusBlock`: stage-1 blocks decode independently, export read-only
    compact snapshots merged across the existing Stage-1 → Stage-2 barrier, and
    stage-2 blocks remain strictly independent of each other.
  - `kCrossBlockOracle`: breaks parallel block independence (oracle bound only).
- **Signalling and framing.** All practical estimates charge:
  1. Per-slot prior signalling (`use_prior[slot_ctx]` adaptive bit, plus
     `cand_idx` gamma when `> 1` candidate is offered) inside the command model.
  2. One direct mode bit per coded block with delta bases (`mode_signal_bits`).
  3. Exact change in block command-length varints (`framing_bytes`), computed
     from estimated new command stream byte length.
  Modes are scored conservatively as always-on (no per-block baseline fallback).

### Predictor mechanisms

1. **Local run/override structure (`remap-local-exact`, exact frozen runs/ovs):**
   - **Base distinct-ID rank space:** Every run start, run end, and override ID
     in `BuildRemap` belongs to the sorted list of distinct IDs occurring in the
     base module (`0 / 79,501` missing endpoints across dev-8 at `P=8`). Coding
     skips and run counts in distinct-ID rank space compresses sparse-ID packs
     heavily (`xenia`, `angle`, `sascha_slang`, `sascha_hlsl`).
   - **First/rest skip split:** Separate `GammaModel`s for `r == 0` vs `r > 0`
     (`run_skip`) and `o == 0` vs `o > 0` (`ov_skip`).
   - **Target-contiguous run flag:** When `r > 0` and `1 <= raw_skip <= 16`, a
     1-bit adaptive flag predicts `run_ddelta == -raw_skip` (pure deletion in
     base, leaving target IDs contiguous).
   - **Sign-separated delta coding:** `SignedGammaModel` (`is_zero`, `is_neg[3]`
     conditioned on `bound_delta` sign / previous delta sign, `Gamma(|v|)`),
     recovering monotonic ID shift signs lost in ZigZag LSBs.
2. **Causal cross-module graph prior (`GraphRemapPredictor`):**
   - For secondary slots (`slot > 0`), runs bounded BFS (depth ≤ 6, visited ≤
     64, last 12 edges/node) from `base_member` to earlier already-decoded slots
     `0 .. slot-1` of the same member. Exact non-interpolated partial maps are
     composed (`P_s → ... → P_j → M`) and merged across paths *before* applying
     nearest-known-delta piecewise interpolation to remaining gaps.
   - Falls back to the most recent same-base sibling (`by_base_[base_member]`).
   - Stores only compact run/override edges (compressing merged span pairs via
     `CompressPartialToEdge`) and passes only non-interpolated causal partial
     maps to `ObserveRemapSlot` so extrapolated don't-cares never smear across
     hops.
   - `1cand` offers at most one deterministic prior per slot (merged composition
     when available for `slot > 0`, else latest sibling), eliminating `cand_idx`
     overhead and outperforming multi-candidate selection across all widths.

## Optimistic bounds vs practical estimates (aggregate)

All percentages are net shares of **whole-pack bytes** (positive = smaller pack).
Oracle rows are labelled `oracle` and are **not** practical decoder designs.

### Optimistic / oracle bounds (`CostKind::kOracle`)

| Split | Width | Pack B | Remap ceiling (`0 B`) | Baseline static-0 Δ | Cross-block prior (adaptive) | Cross-block prior (static-0) |
|---|---|---:|---:|---:|---:|---:|
| DEV-8 | P=1 | 800,927 | +16.15% (129,334 B) | +0.96% (+7,675 B) | +1.76% (+14,121 B) | +2.52% (+20,199 B) |
| DEV-8 | P=8 | 943,307 | +12.17% (114,832 B) | +0.74% (+7,026 B) | +1.12% (+10,552 B) | +1.75% (+16,467 B) |
| DEV-8 | P=16 | 1,016,795 | +11.00% (111,835 B) | +0.73% (+7,426 B) | +0.95% (+9,702 B) | +1.58% (+16,108 B) |
| HOLDOUT-2 | P=1 | 130,561 | +15.10% (19,717 B) | +0.85% (+1,115 B) | +1.13% (+1,472 B) | +1.78% (+2,331 B) |
| HOLDOUT-2 | P=8 | 139,688 | +12.02% (16,786 B) | +0.78% (+1,083 B) | +0.83% (+1,154 B) | +1.47% (+2,049 B) |
| HOLDOUT-2 | P=16 | 145,049 | +11.86% (17,199 B) | +0.88% (+1,273 B) | +0.75% (+1,094 B) | +1.51% (+2,195 B) |
| **ALL-10** | **P=1** | **931,488** | **+16.00% (149,051 B)** | **+0.94% (+8,790 B)** | **+1.67% (+15,593 B)** | **+2.42% (+22,529 B)** |
| **ALL-10** | **P=8** | **1,082,995** | **+12.15% (131,618 B)** | **+0.75% (+8,109 B)** | **+1.08% (+11,705 B)** | **+1.71% (+18,516 B)** |
| **ALL-10** | **P=16** | **1,161,844** | **+11.11% (129,034 B)** | **+0.75% (+8,699 B)** | **+0.93% (+10,797 B)** | **+1.58% (+18,303 B)** |

### Practical decoder-available estimates — ALL-10 aggregate (`CostKind::kEstimate`)

| Experiment | Width | Coding B | Signal B | Framing B | Net B | Net %pack | Net %remap | Regressed blocks | Worst blk B | Peak blk mem | S1 mem |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `remap-local-exact` | P=1 | +3,783.0 | 1.2 | -1 | +3,782.8 | +0.41% | +2.54% | 0/10 | 0.0 | 0.0 KiB | 0.0 KiB |
| `remap-prior-exact-block` | P=1 | +7,459.0 | 1.2 | -1 | +7,458.8 | +0.80% | +5.00% | 0/10 | 0.0 | 1,020.6 KiB | 0.0 KiB |
| `remap-control-id64` | P=1 | +4,404.9 | 1.2 | -1 | +4,404.7 | +0.47% | +2.96% | 0/10 | 0.0 | 0.0 KiB | 0.0 KiB |
| `remap-prior-block-rmonly` | P=1 | +12,920.5 | 1.2 | -1 | +12,920.2 | +1.39% | +8.67% | 0/10 | 0.0 | 2,628.1 KiB | 0.0 KiB |
| `remap-prior-s1s2-full` | P=1 | +15,062.3 | 1.2 | -1 | +15,062.1 | +1.62% | +10.11% | 0/10 | 0.0 | 2,931.0 KiB | 0.0 KiB |
| `remap-prior-s1s2-norank` | P=1 | +13,269.8 | 1.2 | -1 | +13,269.6 | +1.42% | +8.90% | 0/10 | 0.0 | 2,931.2 KiB | 0.0 KiB |
| **`remap-prior-s1s2-1cand`** | **P=1** | **+15,370.3** | **1.2** | **-1** | **+15,370.1** | **+1.65%** | **+10.31%** | **0/10** | **0.0** | **2,730.5 KiB** | **0.0 KiB** |
| `remap-local-exact` | P=8 | +3,243.0 | 10.8 | -2 | +3,234.2 | +0.30% | +2.46% | 3/86 | -0.1 | 0.0 KiB | 0.0 KiB |
| `remap-prior-exact-block` | P=8 | +5,113.9 | 10.8 | -2 | +5,105.2 | +0.47% | +3.88% | 5/86 | -0.4 | 323.2 KiB | 0.0 KiB |
| `remap-control-id64` | P=8 | +3,943.0 | 10.8 | -2 | +3,934.2 | +0.36% | +2.99% | 3/86 | -0.1 | 0.0 KiB | 0.0 KiB |
| `remap-prior-block-rmonly` | P=8 | +9,915.2 | 10.8 | -2 | +9,906.4 | +0.91% | +7.53% | 2/86 | -0.1 | 381.3 KiB | 0.0 KiB |
| `remap-prior-block-full` | P=8 | +10,915.4 | 10.8 | -2 | +10,906.7 | +1.01% | +8.29% | 3/86 | -0.3 | 420.3 KiB | 0.0 KiB |
| `remap-prior-s1s2-rmonly` | P=8 | +10,187.8 | 10.8 | -2 | +10,179.0 | +0.94% | +7.73% | 2/86 | -0.1 | 395.5 KiB | 13.6 KiB |
| `remap-prior-s1s2-norank` | P=8 | +9,448.4 | 10.8 | 0 | +9,437.7 | +0.87% | +7.17% | 7/86 | -4.3 | 433.9 KiB | 21.2 KiB |
| **`remap-prior-s1s2-1cand`** | **P=8** | **+11,368.7** | **10.8** | **-2** | **+11,359.9** | **+1.05%** | **+8.63%** | **3/86** | **-0.3** | **389.5 KiB** | **21.2 KiB** |
| `remap-prior-s1s2-gapinf` | P=8 | +11,599.5 | 10.8 | -2 | +11,590.7 | +1.07% | +8.81% | 3/86 | -0.3 | 436.9 KiB | 21.2 KiB |
| `remap-local-exact` | P=16 | +2,909.4 | 19.0 | 0 | +2,890.4 | +0.25% | +2.24% | 11/152 | -2.0 | 0.0 KiB | 0.0 KiB |
| `remap-prior-exact-block` | P=16 | +4,244.1 | 19.0 | 0 | +4,225.1 | +0.36% | +3.27% | 11/152 | -1.6 | 162.9 KiB | 0.0 KiB |
| `remap-control-id64` | P=16 | +3,594.5 | 19.0 | 0 | +3,575.5 | +0.31% | +2.77% | 11/152 | -1.6 | 0.0 KiB | 0.0 KiB |
| `remap-prior-block-rmonly` | P=16 | +8,286.4 | 19.0 | 0 | +8,267.4 | +0.71% | +6.41% | 10/152 | -1.6 | 205.3 KiB | 0.0 KiB |
| `remap-prior-block-full` | P=16 | +8,846.6 | 19.0 | 0 | +8,827.6 | +0.76% | +6.84% | 10/152 | -1.6 | 226.7 KiB | 0.0 KiB |
| `remap-prior-s1s2-rmonly` | P=16 | +9,939.5 | 19.0 | 0 | +9,920.5 | +0.85% | +7.69% | 10/152 | -1.6 | 255.1 KiB | 66.1 KiB |
| `remap-prior-s1s2-norank` | P=16 | +8,850.0 | 19.0 | 0 | +8,831.0 | +0.76% | +6.84% | 23/152 | -3.9 | 296.3 KiB | 75.9 KiB |
| **`remap-prior-s1s2-1cand`** | **P=16** | **+10,782.8** | **19.0** | **0** | **+10,763.8** | **+0.93%** | **+8.34%** | **10/152** | **-1.6** | **253.0 KiB** | **71.8 KiB** |
| `remap-prior-s1s2-gapinf` | P=16 | +10,902.8 | 19.0 | 0 | +10,883.8 | +0.94% | +8.44% | 10/152 | -1.6 | 294.8 KiB | 75.8 KiB |

Comparing `remap-prior-s1s2-1cand` against `remap-control-id64` isolates the
pure cross-module causal prior contribution: **+1.18%** (`P=1`), **+0.69%**
(`P=8`), and **+0.62%** (`P=16`) of whole-pack bytes—over 65–72% of the total
net gain comes from cross-module graph prediction rather than local coding or
active-ID re-segmentation. Unbounded gap merging (`gapinf` vs `gap=64`) adds
only `-0.04%` to `+0.02%` once priors are active.

## Per-pack net whole-pack gains (`*` = held out)

### P=1

| Pack | Pack B | Remap% | `local-exact` | `prior-exact-blk` | `ctrl-id64` | `blk-rmonly` | `s1s2-rmonly` | `s1s2-1cand` | Oracle XB adapt | Oracle XB stat0 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 0ad | 31,080 | 23.23% | +0.59% | +1.19% | +0.65% | +2.88% | +2.88% | **+5.41%** | +5.57% | +6.51% |
| angle | 17,109 | 16.32% | +2.22% | +2.55% | +2.23% | +2.94% | +2.94% | **+3.82%** | +3.85% | +5.09% |
| lumos | 84,131 | 7.19% | +0.07% | +0.10% | +0.19% | +0.25% | +0.25% | **+0.32%** | +0.33% | +0.99% |
| quake3e | 8,442 | 10.38% | +0.34% | +0.34% | +0.44% | +0.51% | +0.51% | **+0.73%** | +0.80% | +2.23% |
| sascha_glsl | 69,705 | 13.16% | +0.29% | +0.34% | +0.34% | +0.59% | +0.59% | **+0.75%** | +0.82% | +1.41% |
| sascha_slang | 65,744 | 18.92% | +1.13% | +1.35% | +1.24% | +1.77% | +1.77% | **+2.10%** | +2.23% | +3.04% |
| wicked | 469,657 | 18.61% | +0.19% | +0.86% | +0.25% | +1.66% | +1.66% | **+1.87%** | +1.85% | +2.54% |
| xenia | 55,059 | 6.13% | +1.11% | +1.15% | +1.13% | +1.15% | +1.15% | **+1.18%** | +1.18% | +2.46% |
| **DEV-8** | **800,927** | **16.15%** | **+0.39%** | **+0.84%** | **+0.46%** | **+1.46%** | **+1.46%** | **+1.75%** | **+1.76%** | **+2.52%** |
| sascha_hlsl* | 62,064 | 16.18% | +0.80% | +0.87% | +0.82% | +1.33% | +1.33% | **+1.39%** | +1.51% | +2.26% |
| skia* | 68,497 | 14.13% | +0.26% | +0.34% | +0.36% | +0.61% | +0.61% | **+0.71%** | +0.78% | +1.35% |
| **HOLDOUT-2** | **130,561** | **15.10%** | **+0.52%** | **+0.59%** | **+0.58%** | **+0.95%** | **+0.95%** | **+1.03%** | **+1.13%** | **+1.78%** |
| **ALL-10** | **931,488** | **16.00%** | **+0.41%** | **+0.80%** | **+0.47%** | **+1.39%** | **+1.39%** | **+1.65%** | **+1.67%** | **+2.42%** |

### P=8

| Pack | Pack B | Remap% | `local-exact` | `prior-exact-blk` | `ctrl-id64` | `blk-rmonly` | `s1s2-rmonly` | `s1s2-1cand` | Oracle XB adapt | Oracle XB stat0 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 0ad | 39,668 | 20.08% | +0.42% | +1.02% | +0.47% | +2.79% | +3.02% | **+4.65%** | +4.75% | +5.82% |
| angle | 19,079 | 13.62% | +1.83% | +2.00% | +1.85% | +2.49% | +2.51% | **+2.92%** | +2.94% | +4.19% |
| lumos | 107,868 | 3.36% | +0.03% | +0.03% | +0.08% | +0.08% | +0.08% | **+0.08%** | +0.08% | +0.46% |
| quake3e | 13,350 | 6.66% | +0.13% | +0.16% | +0.20% | +0.23% | +0.23% | **+0.38%** | +0.43% | +1.59% |
| sascha_glsl | 74,394 | 9.10% | +0.18% | +0.20% | +0.25% | +0.37% | +0.37% | **+0.49%** | +0.54% | +1.06% |
| sascha_slang | 72,100 | 13.23% | +0.81% | +0.89% | +0.90% | +1.20% | +1.20% | **+1.29%** | +1.34% | +2.07% |
| wicked | 554,594 | 14.27% | +0.12% | +0.38% | +0.19% | +0.96% | +0.99% | **+1.03%** | +1.03% | +1.55% |
| xenia | 62,254 | 6.90% | +1.17% | +1.17% | +1.18% | +1.19% | +1.19% | **+1.20%** | +1.42% | +2.85% |
| **DEV-8** | **943,307** | **12.17%** | **+0.28%** | **+0.47%** | **+0.35%** | **+0.94%** | **+0.97%** | **+1.09%** | **+1.12%** | **+1.75%** |
| sascha_hlsl* | 68,065 | 12.43% | +0.62% | +0.70% | +0.64% | +1.00% | +1.00% | **+1.05%** | +1.13% | +1.85% |
| skia* | 71,623 | 11.62% | +0.20% | +0.22% | +0.29% | +0.45% | +0.45% | **+0.50%** | +0.54% | +1.10% |
| **HOLDOUT-2** | **139,688** | **12.02%** | **+0.41%** | **+0.45%** | **+0.46%** | **+0.72%** | **+0.72%** | **+0.77%** | **+0.83%** | **+1.47%** |
| **ALL-10** | **1,082,995** | **12.15%** | **+0.30%** | **+0.47%** | **+0.36%** | **+0.91%** | **+0.94%** | **+1.05%** | **+1.08%** | **+1.71%** |

### P=16

| Pack | Pack B | Remap% | `local-exact` | `prior-exact-blk` | `ctrl-id64` | `blk-rmonly` | `s1s2-rmonly` | `s1s2-1cand` | Oracle XB adapt | Oracle XB stat0 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 0ad | 43,233 | 19.84% | +0.34% | +0.65% | +0.39% | +2.02% | +3.08% | **+4.14%** | +3.87% | +5.15% |
| angle | 20,607 | 14.97% | +2.00% | +2.10% | +2.01% | +2.26% | +2.93% | **+3.13%** | +3.28% | +4.82% |
| lumos | 139,370 | 2.48% | +0.02% | +0.02% | +0.03% | +0.04% | +0.04% | **+0.04%** | +0.06% | +0.34% |
| quake3e | 15,226 | 6.23% | +0.04% | +0.07% | +0.08% | +0.15% | +0.15% | **+0.13%** | +0.23% | +1.46% |
| sascha_glsl | 77,294 | 9.28% | +0.14% | +0.15% | +0.22% | +0.35% | +0.38% | **+0.44%** | +0.50% | +1.12% |
| sascha_slang | 76,150 | 11.73% | +0.67% | +0.70% | +0.78% | +0.99% | +0.99% | **+1.03%** | +1.07% | +1.84% |
| wicked | 534,138 | 14.41% | +0.11% | +0.31% | +0.19% | +0.81% | +1.00% | **+1.05%** | +1.02% | +1.62% |
| xenia | 110,777 | 2.43% | +0.54% | +0.54% | +0.55% | +0.54% | +0.54% | **+0.54%** | +0.55% | +1.13% |
| **DEV-8** | **1,016,795** | **11.00%** | **+0.23%** | **+0.36%** | **+0.30%** | **+0.73%** | **+0.89%** | **+0.97%** | **+0.95%** | **+1.58%** |
| sascha_hlsl* | 71,272 | 11.57% | +0.55% | +0.60% | +0.58% | +0.88% | +0.88% | **+0.89%** | +0.96% | +1.72% |
| skia* | 73,777 | 12.13% | +0.16% | +0.19% | +0.21% | +0.34% | +0.34% | **+0.37%** | +0.55% | +1.31% |
| **HOLDOUT-2** | **145,049** | **11.86%** | **+0.35%** | **+0.39%** | **+0.40%** | **+0.61%** | **+0.61%** | **+0.63%** | **+0.75%** | **+1.51%** |
| **ALL-10** | **1,161,844** | **11.11%** | **+0.25%** | **+0.36%** | **+0.31%** | **+0.71%** | **+0.85%** | **+0.93%** | **+0.93%** | **+1.58%** |

*(Note: on `0ad-p16` and `wicked-p1/p16`, `s1s2-1cand` slightly exceeds
`orXBAdp` by 0.02–0.27% because the encoder candidate selector uses a fast
gamma-length heuristic rather than exact adaptive-model trial coding, and
stage-2-only graphs avoid cross-block BFS noise from unrelated blocks.)*

## Regressions, CPU, and memory implications

- **Regressions.**
  - **Pack level:** `0 / 30` traces regressed across every practical method
    (all 24 dev traces and all 6 held-out traces improved).
  - **Block level (conservative always-on mode):** `0 / 10` blocks regressed at
    `P=1`, `2–3 / 86` at `P=8` (worst `-0.3 B`), and `10–11 / 152` at `P=16`
    (worst `-1.6 B` to `-2.0 B`, on tiny 1–2 remap blocks). On held-out packs,
    `0 / 50` blocks regressed across all widths. With per-block mode selection
    using the already-charged 1-bit block flag, worst-case block regression
    would be capped at `-0.125 B`.
- **Memory footprint.**
  - Production `DecodeBlock` keeps only `Scratch::maps` (reused per slot) and
    discards remap tables after each member.
  - `remap-local-exact` adds **0 KiB** cross-member history (only a lazy
    per-base `base_distinct` vector when remapped, bounded by `nids <= max_id`).
  - `remap-prior-s1s2-1cand` retains bounded compact `(runs, ovs)` edges per
    block: worst-case peak history across all 10 packs (Wicked) is **2.67 MiB**
    at `P=1` (1 giant block), **390 KiB/block** at `P=8`, and **253 KiB/block**
    at `P=16`, plus **21 KiB** (`P=8`) / **72 KiB** (`P=16`) of read-only
    Stage-1 published edges shared across stage-2 workers.
  - `remap-prior-s1s2-rmonly` uses **396 KiB/block** (`P=8`) / **255 KiB/block**
    (`P=16`) and **14–66 KiB** Stage-1 published, with no copy-span pair
    recording.
  - Note: during `PredictRemap`, temporary BFS scratch allocates up to
    `max_bfs_visited` vectors of length `map_size` (for Wicked `max_id ~ 8k`,
    up to ~2 MiB transient per worker; bounded by tightening `max_bfs_visited`
    or composing sparsely).
- **CPU implications (non-timed analytical assessment).**
  - **Base distinct-ID scan:** Lazy bitset scan over `base.ids` reads
    3.07M–3.82M ID positions total across all 10 packs (cached once per remapped
    base). Dropping `base_distinct` (`remap-prior-s1s2-norank`) eliminates this
    scan completely at a cost of **0.17–0.23%** of whole-pack bytes (mainly on
    sparse-ID packs `xenia`, `angle`, `sascha_hlsl`, `sascha_slang`).
  - **Graph BFS & composition:** `remap-prior-s1s2-1cand` executes 121,779
    partial-map compositions across all 10 packs at `P=8` (77,699 at `P=16`).
    Because `DecodeBlock` spends only ~11–15% of instructions on command
    decoding today (`pack-algorithm-next-steps.md`), dense `O(map_size)`
    composition inside BFS would be non-trivial on Wicked-class shaders unless
    implemented sparsely over runs/overrides or gated to a shallow depth (depth
    2–3 captures >95% of depth-6 savings).
  - **Copy hot loop:** `remap-prior-s1s2-rmonly` never touches the copy-span
    hot loop and retains **90–92%** of `s1s2-1cand`'s net saving (`+0.94%` vs
    `+1.05%` at `P=8`, `+0.85%` vs `+0.93%` at `P=16`).
- **Stage-1 → Stage-2 publication value.** At `P=16`, publishing Stage-1 sparse
  remap edges across the existing Stage-1 barrier increases net aggregate saving
  from **+0.76%** (`blk-full`) to **+0.93%** (`s1s2-1cand`)—and on `0ad-p16`
  from `+2.73%` to `+4.14%`—almost completely eliminating the parallel
  block-splitting loss while preserving 100% parallel block independence.
- **Recommendation for Phase 2.** With fixed mappings, practical causal remap
  compression yields **~0.9–1.1% net whole-pack savings** at `P=8/16` (up to
  3–4.7% on chain-heavy packs like `0ad` and `angle`). Given ARXP v2's
  "almost free" decode-speed gate (`pack-algorithm-next-steps.md`), a
  format change should only be considered if either: (a) local exact coding
  (`local-exact`, 0 cross-member memory, `+0.25–0.41%` aggregate, `+1–2%` on
  sparse-ID packs) is bundled cheaply with other v2 command refinements, or
  (b) a sparse-run composition implementation of `s1s2-rmonly-1cand` is
  benchmarked on an idle machine to confirm negligible decode-time overhead.

## Code, tests, and reproduction

- **Files (research-only, isolated from `src/` and `include/`):**
  - `tools/research/arxp_remap_exp.{h,cpp}`, `tools/research/arxp_remap_exp_main.cpp`
  - `tests/arxp_remap_exp_test.cpp`
  - `scripts/bench/arxp_remap_summary.py`
- **Build & test:**
  ```bash
  cmake -S . -B build/research -DCMAKE_BUILD_TYPE=RelWithDebInfo -DARIXV_BUILD_RESEARCH_PACK=ON
  cmake --build build/research -j4 --target arixv_arxp_remap_exp arxp_remap_exp_test arxp_trace_test
  build/research/arxp_remap_exp_test --golden-dir tests/golden
  ```
- **Reproduce all 30 traces:**
  ```bash
  python3 scripts/bench/arxp_remap_summary.py \
    --bin build/research/arixv_arxp_remap_exp \
    --trace-dir /home/esw/dev/arix-v/build/budget-71039d5 \
    --split all
  ```
- **Real `RangeEncoder`/`RangeDecoder` round-trip check:**
  ```bash
  build/research/arixv_arxp_remap_exp roundtrip \
    /home/esw/dev/arix-v/build/budget-71039d5/skia-p8.arxt
  ```
- **Validation performed:**
  - `arxp_remap_exp_test` checks exact baseline reconciliation, strict
    lookahead causality (mutating future remaps, member spans/bytes, and oracle,
    with post-cut sensitivity check), stage-1 and stage-2 parallel block
    independence, fixed-mapping & exact-table invariants, real `RangeEncoder` /
    `RangeDecoder` round-trips, and hypothetical signalling/framing identities
    across all v2 goldens (09–13) and 5 synthetic multi-block / stage-1-chain
    packs.
  - Real `RangeEncoder`/`RangeDecoder` round-trips verified on dev (`0ad-p8`,
    `wicked-p8`) and all 6 held-out traces (`skia`, `sascha_hlsl` at `P=1/8/16`).
  - `arxp_remap_exp_test` and `0ad-p8`/`skia-p8` round-trips ran clean under
    ASan/UBSan (`-fsanitize=address,undefined -fno-sanitize-recover=undefined`).
  - `ctest --preset default` passed 11/12 (only the worktree-specific
    `check_generated` mismatch documented in `docs/development/arxp-trace.md`
    failed, unrelated to this research-only change); `arxp_trace_test` and
    `arxp_remap_exp_test` passed in `build/research`.
  - `baseline_reproduced == 1` and `fixed_mappings_verified == 1` asserted on
    all 30 frozen traces.
