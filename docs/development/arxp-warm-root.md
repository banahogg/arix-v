# ARXP warm-root compression experiment (research)

This note evaluates sharing coding context among ARX2 root members inside an
ARXP v2 / `rich-local` shader pack while preserving two-stage block-level
parallel independence. It follows the warm-v1 root oracle in
[pack-algorithm-next-steps.md](pack-algorithm-next-steps.md) and builds directly
on the integrated `rich-local` prototype in [arxp-joint.md](arxp-joint.md) and
the frozen `71039d5` decision traces ([arxp-trace.md](arxp-trace.md)).

Nothing here changes `src/`, `include/`, the public API, production v1/v2 pack
bytes, or any wire format. All code lives under `tools/research/`, `tests/`, and
`scripts/bench/`, gated behind `ARIXV_BUILD_RESEARCH_PACK=ON`, and uses a
private `ARXW` tag rejected by the production decoder with
`ARIXV_STATUS_BAD_CONTAINER`.

## Summary

- **Why roots matter now.** After `rich-local` cuts commands, remaps, patches,
  and residuals by 12.7–14.7% vs v2, cold standalone ARX2 roots are **29.5% of
  the pack at P=1, 33.4% at P=8, and 39.2% at P=16** across the ten-pack corpus
  (945,968 of 2,750,616 `rich-local` bytes pooled across P=1/8/16).
- **Structural limit of block-local sharing.** On the eight development packs,
  100% of root bytes sit in multi-root blocks at P=1, but only 71.5% at P=8 and
  41.3% at P=16. At P=16, 129,234 B (37.1% of dev root bytes) sit in
  **single-root Stage-2 blocks** that cannot warm from an earlier root in the
  same block, yet already wait on the Stage-1 barrier.
- **Extended warm statistics beat v1 root copies with zero copy machinery.**
  Carrying the full set of ID-free probability families in `ModelState`
  (`opcode`, `count`, `enum`, `header`, `id_probs`, `literals`, `strings`, plus
  `string_history`) across consecutive roots **beats a warm v1-style block
  (`pb-v1`) on compression (-3.17% vs -2.22% pooled across all 10 packs), bake
  speed (~7× faster root bake), decode speed, and complexity** — because v2
  already converted closely related modules into deltas, leaving structurally
  distinct roots where v1's per-instruction copy flag costs more than incidental
  copies save.
- **Two-stage parallel-safe sharing (`s1s2-warm-ext-first-wres`, recommended
  primary).** Publishing a single stripped `ModelState` snapshot from Stage-1
  block 0 (~110–224 KB per pack; zero extra Stage-1 decode pass; ~0.3–0.6 µs
  publish barrier) warms Stage-2 roots and residuals in parallel with **zero v1
  copy machinery**, saving **4.65% vs `rich-local`** pooled across all 10 packs
  (**-4.31%** at P=1, **-5.11%** at P=8, **-4.50%** at P=16; **-17.43% vs v2**),
  and **-8.25% vs `rich-local`** on the held-out Skia and Sascha HLSL packs.
  Measured decode latency stays within ~1–4% of `rich-local` (within
  measurement IQR). It beats ARXP v1 on **12 of 15** `(pack, P)` cases where
  production `auto` currently selects v1 (100% of all 10 packs at P=8).
- **Optional max-compression tier (`s1s2-hybrid-wres`).** Adding read-only
  Stage-1 root v1 copy bases and per-block `{warm-ext, v1-ext}` selection adds
  another **+0.69 pp** pooled (**-5.34% vs `rich-local`**, **-18.03% vs v2**,
  **-8.72%** on held-out Skia + Sascha HLSL), recovering `lumos` P=16 past v1
  (-4,408 B vs v1) and cutting `xenia` P=16's gap to v1 by 40%, at the cost of
  carrying v1 copy machinery, ~15× more root bake work, and ~4.8× more Stage-1
  scratch memory at P=16.
- **Zero regressions.** Per-block exact byte fallback (ties prefer independent
  ARX2) and pack-level fallback guarantee 0 size regressions across all 270
  `(pack, P, mode)` evaluations.

## Root distribution on the development packs

All design decisions, transfer-family ablations, and candidate selections used
strictly the **8 development packs** (`0ad`, `angle`, `lumos`, `quake3e`,
`sascha_glsl`, `sascha_slang`, `wicked`, `xenia`), holding out **`skia`** and
**`sascha_hlsl`** for final locked evaluation.

On the frozen `71039d5` traces for the 8 development packs:

| P | Pack v2 (B) | Roots (B) | #Roots | Blocks >=2 roots | Root B in >=2-root blocks | Root B in 1-root blocks | Of 1-root: Stage-2 (has S1) |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 800,927 | 198,781 | 128 | 8 | 198,781 (100.0%) | 0 (0.0%) | 0 |
| 8 | 943,307 | 260,122 | 199 | 36 | 185,936 (71.5%) | 74,186 (28.5%) | 38,712 |
| 16 | 1,016,795 | 348,417 | 227 | 40 | 143,909 (41.3%) | 204,508 (58.7%) | 129,234 |

At P=16, `xenia` has **0** blocks with >=2 roots (41,604 B in single-root
Stage-2 blocks, 17,715 B in 8 single-root Stage-1 blocks), and `lumos` has
71,453 B in single-root Stage-2 blocks vs 30,442 B in multi-root blocks. Any
purely block-local root coder leaves those bytes untouched.

## Design: global oracles vs implementable parallel-safe codecs

### Optimistic global oracles (non-parallel upper bounds)

Every oracle collects all ARX2 root modules across the entire pack in global
coding order (ignoring block and stage boundaries), encodes them as one serial
stream, and decode-verifies every module byte-for-byte:

- `g-warm-v1`: continuous dual stream, v1 allowlisted warm stats (`opcode +
  count + enum`, `carry`), no copies.
- `g-warm-ext`: continuous dual stream, expanded warm stats (`kFamExtAll`,
  `carry`), no copies.
- `g-v1`: one warm v1 block (`pack::PlanBlock` + v1 copies, `adapt=true`, v1
  stats), matching the oracle in `pack-algorithm-next-steps.md`.
- `g-v1-ext`: same as `g-v1` with expanded warm stats.

At P=8 and P=16 these break block-level parallelism and omit per-block framing;
they serve strictly as non-parallel upper bounds.

### Implementable `ARXW` prototype (parallel-safe, all overhead charged)

The prototype in `tools/research/arxp_warm_root.{h,cpp}` and
`tools/research/arxp_warm_root_stream.{h,cpp}` builds complete, deterministic,
decode-verified packs on top of frozen `rich-local` (override refit, hybrid
patch positions, Tier 1 patch values, exact local remaps, resumable
`decl-dedup+bwindow8` residual). Layout, bases, spans, and root membership are
frozen from `71039d5`.

**Wire framing and charged signalling:**

- **Container header byte 6 (`codec_flags`, already present in ARXP, 0 in v2):**
  - bit 0 (`kPackNeedS1Model`): Stage 1 publishes read-only stripped
    `ModelState` snapshots.
  - bit 1 (`kPackNeedS1Bases`): Stage 1 publishes read-only v1 `SharedMember`
    views (`words`, `starts`, `mask`) for its structural roots.
  - bit 2 (`kPackS1ExtFams`): published snapshots carry `kFamExtAll` instead of
    `kFamV1`.
  - bit 3 (`kPackNeedS1DeltaBases`): optional ablation publishing Stage-1 delta
    members as v1 bases.
  - bit 4 (`kPackS1ModelFirstOnly`): only Stage-1 block 0 publishes a snapshot
    (cuts Stage-1 memory 5–7× when Stage 2 only warms from block 0).
- **Per coded block mode byte (same 1 byte already present in `ARXK`):**
  - `0x00`: refitted v2 block fallback.
  - bits 0..3: unchanged `ARXK` flags (`1` exp cmds, `2` resumable residual,
    `4` graph remaps, `8` window-8).
  - bits 4..6 (`root_mode`, 0..7): `0` independent ARX2 (exact `rich-local`),
    `1` `cont-cold`, `2` `warm-v1`, `3` `warm-ext`, `4` `v1-fast`, `5` `v1`,
    `6` `v1-ext`, `7` `v1-fast-ext`.
  - bit 7 (`kBlockHasRootMeta`): when set, **1 extra metadata byte** follows
    `mode` before the `cmd_len` varint: bits 0..4 `s1_model_sel` (0=none,
    1..31=Stage-1 block index+1), bit 5 `use_s1_bases`, bit 6 `warm_residual`.
- **Interleaved root decoding with zero root-index metadata:** When
  `root_mode != 0`, all ARX2 roots of the block share one continuous dual
  (range + backward rANS) stream occupying the tail `[data, end)` of the block
  payload, and per-root `kArx2Len` gamma codes are omitted from the command
  stream. The decoder constructs `WarmRootDecoder` once at block start and
  calls `DecodeNext(out, size)` on-demand as the member loop hits each `kArx2`
  member, then verifies `ConsumedExactly()` at block end.
- **Zero-extra-pass Stage-1 publication:** Stage-1 blocks using `root_mode == 0`
  decode standalone `ARX2` streams through `DecodeSingleArx2WithPublish`,
  capturing `ModelState` and/or `(starts, mask)` in the same pass without
  altering the standalone ARX2 bytes. Published `WarmModelSnapshot` objects are
  stripped via transfer so zero `Tracker` or module-local ID state is retained.
- **Exact fallback:** Every block keeps the strictly smallest complete block
  payload (including mode byte, optional metadata byte, varint length changes,
  and commands); ties prefer independent ARX2 roots. If a block exceeds v2+1,
  it falls back to `mode=0`. If the container fails to shrink vs v2, it keeps
  v2.

## Transfer-family and age ablations (8 dev packs only)

All rows are real, round-tripping, byte-verified container savings vs frozen
`rich-local` (2,386,183 B pooled across the 8 dev packs at P=1/8/16):

| Variant | P=1 saved | P=8 saved | P=16 saved | All 3 widths saved |
|:---|---:|---:|---:|---:|
| `pb-cont-cold` (framing/flush only) | 1,419 (0.20%) | 2,127 (0.27%) | 2,345 (0.26%) | 5,891 (0.25%) |
| `pb-f-v1-carry` (`opcode+count+enum`, carry) | 10,243 (1.47%) | 9,749 (1.22%) | 8,136 (0.92%) | 28,128 (1.18%) |
| `pb-f-v1-reset` (`opcode+count+enum`, reset) | 7,595 (1.09%) | 8,193 (1.02%) | 7,271 (0.82%) | 23,059 (0.97%) |
| `pb-f-v1-mid` (`opcode+count+enum`, mid cap) | 10,053 (1.44%) | 9,837 (1.23%) | 8,296 (0.93%) | 28,186 (1.18%) |
| `pb-f-v1+hdr` (+ header/generator models) | 10,552 (1.52%) | 10,074 (1.26%) | 8,394 (0.95%) | 29,020 (1.22%) |
| `pb-f-v1+lit` (+ int/float/ext-inst models) | 12,122 (1.74%) | 11,449 (1.43%) | 9,471 (1.07%) | 33,042 (1.38%) |
| `pb-f-v1+str` (+ string probability models) | 13,856 (1.99%) | 12,515 (1.56%) | 10,101 (1.14%) | 36,472 (1.53%) |
| `pb-f-v1+id` (+ result/type/id-slot probs) | 15,069 (2.16%) | 13,753 (1.71%) | 10,944 (1.23%) | 39,766 (1.67%) |
| `pb-f-v1+strh` (+ string probs + history/MTF) | 17,594 (2.53%) | 16,180 (2.02%) | 13,141 (1.48%) | 46,915 (1.97%) |
| `pb-f-extprobs` (all prob families, no str hist) | 20,887 (3.00%) | 18,568 (2.32%) | 14,534 (1.64%) | 53,989 (2.26%) |
| `pb-f-extall-carry` (all prob + str hist, carry) | 24,609 (3.54%) | 22,222 (2.77%) | 17,565 (1.98%) | 64,396 (2.70%) |
| `pb-f-extall-reset` (all, reset ages) | 12,529 (1.80%) | 14,344 (1.79%) | 12,696 (1.43%) | 39,569 (1.66%) |
| `pb-f-extall-mid` (all, mid age cap) | 23,752 (3.41%) | 22,348 (2.79%) | 17,885 (2.01%) | 63,985 (2.68%) |
| `s1s2-f-v1-carry` (+ S1 warm model, v1 fams) | 10,243 (1.47%) | 13,150 (1.64%) | 13,673 (1.54%) | 37,066 (1.55%) |
| `s1s2-f-extprobs` (+ S1 warm model, ext probs) | 20,887 (3.00%) | 26,166 (3.26%) | 26,534 (2.99%) | 73,587 (3.08%) |
| `s1s2-f-extall-carry` (+ S1 warm model, all) | 24,609 (3.54%) | 31,351 (3.91%) | 31,933 (3.60%) | 87,893 (3.68%) |

Every added family improves all 8 dev packs at every width. Carrying ages
(`carry`) decisively beats `reset` (+24.8 KB on `extall`) and slightly edges
`mid`. No module-local IDs, tracker tables, or raw arena pointers cross the
boundary (`InstGroup::id_slot` is transferred by `(inst_index, slot)` key with
only its `in_typed`/`in_list`/`typed_rank`/`rank` probabilities copied;
`EnumLiteralCache` copies only `stride_match[]`; `IntConstCache` stays fresh).

## Locked final evaluation (all 10 packs, P=1/8/16)

All candidates were locked before evaluating the held-out packs (`skia`,
`sascha_hlsl`). Baseline `v2` and `rich-local` rows were verified byte-exact,
fallback-exact, and FNV-1a-hash-exact against
`/home/esw/dev/arix-v/build/live/confirm.csv` on all 30 cases.

### Measurement conditions and noise disclosure

- **Host:** AMD Ryzen 9 5950X (16 physical cores / 32 threads), `g++ 15.2.0`
  (`-O3 -DNDEBUG`, CMake `Release`, no LTO), CPU governor `powersave`.
- **Protocol:** Exclusive `flock /tmp/arixv-neon-experiments-perf.lock`, pinned
  with `taskset -c 0-15`, `workers = P` (1, 8, 16), 1 warmup + 11 timed runs
  per pack with rotating mode order.
- **Host load disclosure:** Shared workstation load average was `3.60, 4.41,
  3.25` before the run and `2.43, 3.91, 3.18` after; summed per-pack IQRs
  (`Q3 - Q1`) are reported alongside summed medians below. Differences smaller
  than the IQR (~8–17 ms at P=8/16) are within host jitter.
- **Bake time accounting:** Prototype `Bake ms` re-encodes the command stream
  once per candidate (because the research driver replays traces instead of
  running inside `EncodeBlock`). The table therefore also reports `Root Bk ms`
  (`root_plan_ms + root_enc_ms`), which isolates the actual root-coding work.

### Aggregate results across all 10 packs (29,952,972 raw bytes per width)

| P | Mode | Bytes | Ratio | vs `rich-local` | vs `v2` | Dec ms | IQR ms | S1 ms | S2 ms | Root Bk ms | S1 mem KB |
|---:|:---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | `v2` | 931,488 | 32.16× | -14.78% | +0.00% | 109.68 | 7.69 | 0.00 | 109.62 | 0.0 | 0.0 |
| 1 | `rich-local` | 811,523 | 36.91× | +0.00% | +12.88% | 239.68 | 10.28 | 0.00 | 239.63 | 0.0 | 0.0 |
| 1 | `pb-warm-v1` | 797,161 | 37.57× | +1.77% | +14.42% | 239.60 | 5.70 | 0.00 | 239.54 | 41.6 | 0.0 |
| 1 | `pb-warm-ext` | 777,785 | 38.51× | +4.16% | +16.50% | 240.16 | 19.67 | 0.00 | 240.10 | 42.8 | 0.0 |
| 1 | `pb-v1` | 788,747 | 37.98× | +2.81% | +15.32% | 245.29 | 22.11 | 0.00 | 245.23 | 420.2 | 0.0 |
| 1 | `s1s2-warm-ext-first` | 777,785 | 38.51× | +4.16% | +16.50% | 239.63 | 12.19 | 0.00 | 239.56 | 42.7 | 0.0 |
| 1 | `s1s2-warm-ext-first-wres` | 776,549 | 38.57× | +4.31% | +16.63% | 241.24 | 7.45 | 0.00 | 241.18 | 42.8 | 0.0 |
| 1 | `s1s2-warm-ext-best-wres` | 776,549 | 38.57× | +4.31% | +16.63% | 242.14 | 7.24 | 0.00 | 242.08 | 42.8 | 0.0 |
| 1 | `s1s2-hybrid` | 777,196 | 38.54× | +4.23% | +16.56% | 241.49 | 7.34 | 0.00 | 241.43 | 460.9 | 0.0 |
| 1 | `s1s2-hybrid-fast-wres` | 776,141 | 38.59× | +4.36% | +16.68% | 241.41 | 14.03 | 0.00 | 241.36 | 459.9 | 0.0 |
| 1 | `s1s2-hybrid-wres` | 775,960 | 38.60× | +4.38% | +16.70% | 242.27 | 9.49 | 0.00 | 242.20 | 461.7 | 0.0 |
| 8 | `v2` | 1,082,995 | 27.66× | -17.19% | +0.00% | 44.59 | 7.12 | 12.04 | 32.47 | 0.0 | 0.0 |
| 8 | `rich-local` | 924,168 | 32.41× | +0.00% | +14.67% | 75.13 | 16.78 | 14.11 | 62.26 | 0.0 | 0.0 |
| 8 | `pb-warm-v1` | 910,661 | 32.89× | +1.46% | +15.91% | 77.09 | 17.06 | 13.76 | 62.54 | 55.1 | 0.0 |
| 8 | `pb-warm-ext` | 893,981 | 33.51× | +3.27% | +17.45% | 81.97 | 13.78 | 14.46 | 67.45 | 55.6 | 0.0 |
| 8 | `pb-v1` | 903,052 | 33.17× | +2.28% | +16.62% | 83.54 | 9.43 | 14.69 | 68.63 | 413.6 | 0.0 |
| 8 | `s1s2-warm-ext-first` | 883,907 | 33.89× | +4.36% | +18.38% | 79.81 | 12.62 | 14.05 | 65.72 | 100.2 | 1,215.7 |
| 8 | `s1s2-warm-ext-first-wres` | 876,945 | 34.16× | +5.11% | +19.03% | 77.97 | 16.42 | 14.60 | 63.01 | 99.8 | 1,356.5 |
| 8 | `s1s2-warm-ext-best-wres` | 875,808 | 34.20× | +5.23% | +19.13% | 76.91 | 12.24 | 13.96 | 62.54 | 98.7 | 2,590.9 |
| 8 | `s1s2-hybrid` | 879,622 | 34.05× | +4.82% | +18.78% | 78.77 | 10.28 | 14.89 | 64.10 | 1,801.6 | 2,647.4 |
| 8 | `s1s2-hybrid-fast-wres` | 873,040 | 34.31× | +5.53% | +19.39% | 79.12 | 15.47 | 13.80 | 65.55 | 1,788.5 | 2,759.2 |
| 8 | `s1s2-hybrid-wres` | 872,352 | 34.34× | +5.61% | +19.45% | 79.52 | 10.59 | 13.82 | 65.15 | 1,797.0 | 2,788.2 |
| 16 | `v2` | 1,161,844 | 25.78× | -14.48% | +0.00% | 35.02 | 4.49 | 14.09 | 20.82 | 0.0 | 0.0 |
| 16 | `rich-local` | 1,014,925 | 29.51× | +0.00% | +12.65% | 58.74 | 9.88 | 18.64 | 40.27 | 0.0 | 0.0 |
| 16 | `pb-warm-v1` | 1,003,898 | 29.84× | +1.09% | +13.59% | 59.75 | 7.59 | 18.82 | 39.85 | 78.7 | 0.0 |
| 16 | `pb-warm-ext` | 991,605 | 30.21× | +2.30% | +14.65% | 59.95 | 10.85 | 18.93 | 41.03 | 79.5 | 0.0 |
| 16 | `pb-v1` | 997,820 | 30.02× | +1.69% | +14.12% | 59.55 | 8.80 | 18.54 | 40.03 | 471.1 | 0.0 |
| 16 | `s1s2-warm-ext-first` | 977,650 | 30.64× | +3.67% | +15.85% | 58.72 | 8.02 | 19.11 | 39.85 | 140.7 | 1,373.6 |
| 16 | `s1s2-warm-ext-first-wres` | 969,268 | 30.90× | +4.50% | +16.58% | 60.85 | 12.03 | 20.48 | 40.19 | 140.7 | 1,373.6 |
| 16 | `s1s2-warm-ext-best-wres` | 965,405 | 31.03× | +4.88% | +16.91% | 59.65 | 8.57 | 18.90 | 40.34 | 135.1 | 5,914.7 |
| 16 | `s1s2-hybrid` | 964,263 | 31.06× | +4.99% | +17.01% | 58.41 | 7.52 | 18.98 | 39.38 | 2,083.7 | 6,479.0 |
| 16 | `s1s2-hybrid-fast-wres` | 956,400 | 31.32× | +5.77% | +17.68% | 60.23 | 11.02 | 19.87 | 41.45 | 2,053.4 | 6,479.0 |
| 16 | `s1s2-hybrid-wres` | 955,315 | 31.35× | +5.87% | +17.78% | 59.12 | 7.44 | 19.24 | 39.56 | 2,046.5 | 6,479.0 |
| All | `v2` | 3,176,327 | 28.29× | -15.48% | +0.00% | — | — | — | — | 0.0 | 0.0 |
| All | `rich-local` | 2,750,616 | 32.67× | +0.00% | +13.40% | — | — | — | — | 0.0 | 0.0 |
| All | `pb-warm-v1` | 2,711,720 | 33.14× | +1.41% | +14.63% | — | — | — | — | 175.5 | 0.0 |
| All | `pb-warm-ext` | 2,663,371 | 33.74× | +3.17% | +16.15% | — | — | — | — | 178.0 | 0.0 |
| All | `pb-v1` | 2,689,619 | 33.41× | +2.22% | +15.32% | — | — | — | — | 1,304.8 | 0.0 |
| All | `s1s2-warm-ext-first` | 2,639,342 | 34.05× | +4.05% | +16.91% | — | — | — | — | 283.6 | 2,589.3 |
| All | `s1s2-warm-ext-first-wres` | 2,622,762 | 34.26× | +4.65% | +17.43% | — | — | — | — | 283.4 | 2,730.1 |
| All | `s1s2-warm-ext-best-wres` | 2,617,762 | 34.33× | +4.83% | +17.59% | — | — | — | — | 276.6 | 8,505.6 |
| All | `s1s2-hybrid` | 2,621,081 | 34.28× | +4.71% | +17.48% | — | — | — | — | 4,346.2 | 9,126.4 |
| All | `s1s2-hybrid-fast-wres` | 2,605,581 | 34.49× | +5.27% | +17.97% | — | — | — | — | 4,301.9 | 9,238.2 |
| All | `s1s2-hybrid-wres` | 2,603,627 | 34.51× | +5.34% | +18.03% | — | — | — | — | 4,305.2 | 9,267.2 |

Reference production totals across all 10 packs:
- P=1: `v1` = 1,225,855 B, `auto` = 899,612 B, `v2` = 931,488 B
- P=8: `v1` = 1,376,934 B, `auto` = 1,067,639 B, `v2` = 1,082,995 B
- P=16: `v1` = 1,432,251 B, `auto` = 1,097,035 B, `v2` = 1,161,844 B

### Held-out generalization (`skia` + `sascha_hlsl`, pooled P=1/8/16)

Savings generalized strongly to the two held-out packs (364,433 B `rich-local`
pooled across 6 cases):

| Mode | Held-out Bytes | vs `rich-local` | vs `v2` | P=1 / P=8 / P=16 Dec ms |
|:---|---:|---:|---:|---:|
| `v2` | 415,298 | -13.96% | +0.00% | 15.38 / 4.40 / 3.85 |
| `rich-local` | 364,433 | +0.00% | +12.25% | 30.76 / 7.44 / 6.30 |
| `pb-warm-v1` | 353,665 | +2.95% | +14.84% | 31.00 / 7.23 / 6.11 |
| `pb-warm-ext` | 341,584 | +6.27% | +17.75% | 31.28 / 6.62 / 6.61 |
| `pb-v1` | 347,417 | +4.67% | +16.35% | 32.57 / 7.75 / 6.71 |
| `s1s2-warm-ext-first` | 337,130 | +7.49% | +18.82% | 31.27 / 7.76 / 6.77 |
| `s1s2-warm-ext-first-wres` | 334,366 | +8.25% | +19.49% | 31.30 / 6.53 / 6.53 |
| `s1s2-warm-ext-best-wres` | 334,021 | +8.35% | +19.57% | 31.27 / 6.33 / 6.56 |
| `s1s2-hybrid` | 335,552 | +7.92% | +19.20% | 32.18 / 6.81 / 6.47 |
| `s1s2-hybrid-fast-wres` | 333,246 | +8.56% | +19.76% | 31.82 / 7.95 / 6.43 |
| `s1s2-hybrid-wres` | 332,647 | +8.72% | +19.90% | 32.17 / 7.95 / 6.02 |

### Optimistic global oracles vs implementable techniques (all 10 packs)

Implied whole-pack savings vs `rich-local` (replacing standalone roots with one
non-parallel serial stream; `wres` is excluded from oracles because it also
warms the residual):

| P | Standalone roots (B) | `g-warm-v1` (oracle) | `g-warm-ext` (oracle) | `g-v1` (oracle) | `g-v1-ext` (oracle) | `pb-warm-ext` (real) | `s1s2-warm-ext-first` (real) | `s1s2-hybrid` (real) |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 239,781 | 1.73% | 4.12% | 2.77% | 3.99% | **4.16%** | **4.16%** | **4.23%** |
| 8 | 308,379 | 2.27% | 5.65% | 6.12% | 7.63% | 3.27% | 4.36% | 4.82% |
| 16 | 397,808 | 2.49% | 6.47% | 12.61% | 14.02% | 2.30% | 3.67% | 4.99% |
| All | 945,968 | 2.19% | 5.50% | 7.52% | 8.91% | 3.17% | 4.05% | 4.71% |

At P=1, real `pb-warm-ext` (4.16%) actually edges `g-warm-ext` (4.12%) because
omitting `kArx2Len` from the command stream saves ~300 B across the ten packs.
At P=8 and P=16, `s1s2-warm-ext-first` captures 67–77% of the non-parallel
`g-warm-ext` oracle with 100% Stage-2 parallelism intact. The remaining gap to
`g-v1-ext` at P=16 (14.02% vs 4.99%) comes overwhelmingly from `lumos` and
`xenia`, where independent Stage-2 blocks hold structurally similar roots that
cannot copy from one another without serializing Stage 2.

### Packs where production `auto` selects v1

Across all 30 `(pack, P)` cases, production `auto` picks v1 in 15 cases:

| Pack | P | `v1` | `v2` | `rich-local` | `pb-warm-ext` | `s1s2-warm-ext-first-wres` | `s1s2-hybrid-wres` | `first-wres − v1` | `hybrid-wres − v1` |
|:---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `lumos` | 1 | 80,111 | 84,131 | 79,657 | 70,638 | 70,292 | 70,292 | -9,819 | -9,819 |
| `sascha_glsl` | 1 | 64,487 | 69,705 | 64,482 | 57,634 | 57,519 | 57,519 | -6,968 | -6,968 |
| `sascha_hlsl` | 1 | 58,234 | 62,064 | 56,128 | 51,177 | 51,126 | 51,126 | -7,108 | -7,108 |
| `skia` | 1 | 59,584 | 68,497 | 59,285 | 55,107 | 54,999 | 54,809 | -4,585 | -4,775 |
| `xenia` | 1 | 45,164 | 55,059 | 45,937 | 45,706 | 45,647 | 45,248 | +483 | +84 |
| `sascha_glsl` | 8 | 72,432 | 74,394 | 69,021 | 63,092 | 61,116 | 60,367 | -11,316 | -12,065 |
| `sascha_hlsl` | 8 | 63,515 | 68,065 | 61,229 | 57,109 | 55,318 | 55,128 | -8,197 | -8,387 |
| `skia` | 8 | 62,779 | 71,623 | 60,969 | 57,124 | 56,241 | 55,710 | -6,538 | -7,069 |
| `lumos` | 16 | 125,315 | 139,370 | 136,754 | 131,509 | 126,646 | 120,907 | +1,331 | -4,408 |
| `quake3e` | 16 | 13,743 | 15,226 | 13,690 | 13,460 | 12,544 | 12,417 | -1,199 | -1,326 |
| `sascha_glsl` | 16 | 73,617 | 77,294 | 70,998 | 66,839 | 63,732 | 62,870 | -9,885 | -10,747 |
| `sascha_hlsl` | 16 | 65,045 | 71,272 | 64,265 | 61,260 | 58,556 | 58,038 | -6,489 | -7,007 |
| `sascha_slang` | 16 | 75,067 | 76,150 | 68,239 | 65,561 | 63,191 | 62,741 | -11,876 | -12,326 |
| `skia` | 16 | 63,429 | 73,777 | 62,557 | 59,807 | 58,126 | 57,836 | -5,303 | -5,593 |
| `xenia` | 16 | 82,841 | 110,777 | 99,022 | 98,900 | 98,025 | 92,430 | +15,184 | +9,589 |

### Per-pack byte results (all 10 packs, P=1/8/16)

#### P=1

| Pack | `v2` | `rich-local` | `pb-warm-ext` | `pb-v1` | `s1s2-warm-ext-first-wres` | `s1s2-hybrid-wres` |
|:---|---:|---:|---:|---:|---:|---:|
| `0ad` | 31,080 | 28,595 | 28,082 (+1.79%) | 28,193 (+1.41%) | 27,990 (+2.12%) | 27,990 (+2.12%) |
| `angle` | 17,109 | 15,745 | 14,590 (+7.34%) | 15,045 (+4.45%) | 14,569 (+7.47%) | 14,569 (+7.47%) |
| `lumos` | 84,131 | 79,657 | 70,638 (+11.32%) | 74,150 (+6.91%) | 70,292 (+11.76%) | 70,292 (+11.76%) |
| `quake3e` | 8,442 | 7,792 | 7,075 (+9.20%) | 7,318 (+6.08%) | 7,029 (+9.79%) | 7,029 (+9.79%) |
| `sascha_glsl` | 69,705 | 64,482 | 57,634 (+10.62%) | 60,689 (+5.88%) | 57,519 (+10.80%) | 57,519 (+10.80%) |
| `sascha_hlsl` *(held out)* | 62,064 | 56,128 | 51,177 (+8.82%) | 52,839 (+5.86%) | 51,126 (+8.91%) | 51,126 (+8.91%) |
| `sascha_slang` | 65,744 | 58,617 | 55,952 (+4.55%) | 57,335 (+2.19%) | 55,838 (+4.74%) | 55,838 (+4.74%) |
| `skia` *(held out)* | 68,497 | 59,285 | 55,107 (+7.05%) | 55,633 (+6.16%) | 54,999 (+7.23%) | 54,809 (+7.55%) |
| `wicked` | 469,657 | 395,285 | 391,824 (+0.88%) | 392,211 (+0.78%) | 391,540 (+0.95%) | 391,540 (+0.95%) |
| `xenia` | 55,059 | 45,937 | 45,706 (+0.50%) | 45,334 (+1.31%) | 45,647 (+0.63%) | 45,248 (+1.50%) |

#### P=8

| Pack | `v2` | `rich-local` | `pb-warm-ext` | `pb-v1` | `s1s2-warm-ext-first-wres` | `s1s2-hybrid-wres` |
|:---|---:|---:|---:|---:|---:|---:|
| `0ad` | 39,668 | 36,477 | 35,991 (+1.33%) | 36,089 (+1.06%) | 35,193 (+3.52%) | 35,193 (+3.52%) |
| `angle` | 19,079 | 17,769 | 17,221 (+3.08%) | 17,388 (+2.14%) | 16,665 (+6.21%) | 16,572 (+6.74%) |
| `lumos` | 107,868 | 104,477 | 97,312 (+6.86%) | 99,904 (+4.38%) | 93,347 (+10.65%) | 91,055 (+12.85%) |
| `quake3e` | 13,350 | 12,532 | 11,682 (+6.78%) | 11,752 (+6.22%) | 10,739 (+14.31%) | 10,559 (+15.74%) |
| `sascha_glsl` | 74,394 | 69,021 | 63,092 (+8.59%) | 65,607 (+4.95%) | 61,116 (+11.45%) | 60,367 (+12.54%) |
| `sascha_hlsl` *(held out)* | 68,065 | 61,229 | 57,109 (+6.73%) | 58,767 (+4.02%) | 55,318 (+9.65%) | 55,128 (+9.96%) |
| `sascha_slang` | 72,100 | 64,558 | 61,272 (+5.09%) | 62,824 (+2.69%) | 58,748 (+9.00%) | 58,813 (+8.90%) |
| `skia` *(held out)* | 71,623 | 60,969 | 57,124 (+6.31%) | 57,686 (+5.38%) | 56,241 (+7.75%) | 55,710 (+8.63%) |
| `wicked` | 554,594 | 445,702 | 441,975 (+0.84%) | 442,204 (+0.78%) | 438,691 (+1.57%) | 438,467 (+1.62%) |
| `xenia` | 62,254 | 51,434 | 51,203 (+0.45%) | 50,831 (+1.17%) | 50,887 (+1.06%) | 50,488 (+1.84%) |

#### P=16

| Pack | `v2` | `rich-local` | `pb-warm-ext` | `pb-v1` | `s1s2-warm-ext-first-wres` | `s1s2-hybrid-wres` |
|:---|---:|---:|---:|---:|---:|---:|
| `0ad` | 43,233 | 39,680 | 39,218 (+1.16%) | 39,307 (+0.94%) | 38,017 (+4.19%) | 38,002 (+4.23%) |
| `angle` | 20,607 | 19,020 | 18,523 (+2.61%) | 18,683 (+1.77%) | 17,373 (+8.66%) | 17,373 (+8.66%) |
| `lumos` | 139,370 | 136,754 | 131,509 (+3.84%) | 133,097 (+2.67%) | 126,646 (+7.39%) | 120,907 (+11.59%) |
| `quake3e` | 15,226 | 13,690 | 13,460 (+1.68%) | 13,484 (+1.50%) | 12,544 (+8.37%) | 12,417 (+9.30%) |
| `sascha_glsl` | 77,294 | 70,998 | 66,839 (+5.86%) | 68,399 (+3.66%) | 63,732 (+10.23%) | 62,870 (+11.45%) |
| `sascha_hlsl` *(held out)* | 71,272 | 64,265 | 61,260 (+4.68%) | 62,355 (+2.97%) | 58,556 (+8.88%) | 58,038 (+9.69%) |
| `sascha_slang` | 76,150 | 68,239 | 65,561 (+3.92%) | 66,710 (+2.24%) | 63,191 (+7.40%) | 62,741 (+8.06%) |
| `skia` *(held out)* | 73,777 | 62,557 | 59,807 (+4.40%) | 60,137 (+3.87%) | 58,126 (+7.08%) | 57,836 (+7.55%) |
| `wicked` | 534,138 | 440,700 | 436,528 (+0.95%) | 436,748 (+0.90%) | 433,058 (+1.73%) | 432,701 (+1.82%) |
| `xenia` | 110,777 | 99,022 | 98,900 (+0.12%) | 98,900 (+0.12%) | 98,025 (+1.01%) | 92,430 (+6.66%) |

## Negative findings, regressions, and complexity tradeoffs

1. **Per-block warm v1-style root block (`pb-v1`) is strictly dominated by
   `pb-warm-ext`.** `pb-v1` saves 2.22% pooled vs 3.17% for `pb-warm-ext`,
   costs 7.3× more root bake time (1,305 ms vs 178 ms) for `PlanBlock`, adds
   copy-hook/IdTable decoder complexity, and is slightly slower to decode
   (245.3 vs 240.2 ms at P=1). Even `pb-v1-ext` (dev 8: 2.65%) trails
   `pb-warm-ext` (dev 8: 2.70%) because per-instruction copy flags hurt more
   than incidental intra-block root copies save once v2 has already extracted
   bulk deltas.
2. **Publishing Stage-1 delta members as v1 copy bases (`s1s2-hybrid-s1delta`)
   does not pay.** Across all 24 dev cases and 6 held-out cases it saved 32 B
   total (0 B on 28 of 30 cases) while adding a Stage-1 `ModuleIdRoles` scan
   pass and up to ~139 KB of extra Stage-1 base scratch.
3. **Resetting adaptation ages (`AgePolicy::kReset`) hurts.** On dev packs,
   `pb-f-extall-reset` dropped savings from 2.70% (`carry`) to 1.66%.
4. **Selecting among all Stage-1 models (`pick_best_s1_model`) has weak
   return.** Comparing `s1s2-warm-ext-first-wres` (block 0 only, `kPackS1ModelFirstOnly`)
   with `s1s2-warm-ext-best-wres` (all `S1 <= 8` blocks): searching all Stage-1
   models saved only +0.18 pp pooled (5,000 B across 2.75 MB) while multiplying
   Stage-1 published memory by 4.3× at P=16 (5.91 MB vs 1.37 MB across 10
   packs) and occasionally regressing slightly on multi-root blocks (`skia-p16`
   +17 B, `sascha_slang-p8` +65 B) where the 1-root selection heuristic picked
   a model suboptimal for later roots in the block.
5. **Holdout bug caught and fixed.** On `skia-p16`, two encoder/decoder edge
   cases interacted on a block whose cold resumable residual fell back to the
   v2 residual (`res_cold.empty()`): (a) warm-root payload assembly omitted the
   v2 residual bytes in that branch, and (b) `allow_warm_residual` overwrote
   `s1_sel` in `meta` on a `use_s1_bases` block whose roots were coded with
   `s1_sel == 0`. Both were fixed and covered by a synthetic regression test in
   `tests/arxp_warm_root_test.cpp`.
6. **Memory and scheduling.**
   - `pb-warm-ext`: 0 B Stage-1 memory, no scratch/API change; Stage-1 and
     Stage-2 schedules are completely unchanged.
   - `s1s2-warm-ext-first-wres`: ~110–224 KB per pack of immutable Stage-1
     scratch (block 0's stripped `ModelState` only), published in ~0.3–0.6 µs at
     the existing Stage-1 barrier. No Stage-2 lock or inter-block coupling.
   - `s1s2-hybrid-wres`: up to ~1.31 MB on `lumos-p16` (8 Stage-1 `ModelState`s
     + 246 KB of Stage-1 v1 `starts`/`mask`), ~1 µs barrier merge, and ~15×
     heavier root bake (`PlanBlock`).

## Recommendation

Adopt **extended warm-model transfer without v1 copies** in two clean tiers,
with no new public knobs:

1. **Primary recommendation (`s1s2-warm-ext-first-wres`, or
   `s1s2-warm-ext-first` if keeping residual untouched):** Carry `kFamExtAll`
   (all ID-free probability families + string history, `carry` ages) across
   roots within each block and publish a single stripped `ModelState` snapshot
   from Stage-1 block 0 across the existing Stage-1 barrier (optionally warming
   the resumable residual too). It delivers **4.65% off `rich-local` (17.43%
   off v2; 8.25% off `rich-local` on held-out Skia + Sascha HLSL)** with zero
   v1 copy machinery, ~130 KB/pack Stage-1 memory, negligible decode latency
   impact, and bounded O(1)-pass root bake cost.
2. **If Stage-1 scratch must stay completely unchanged:** `pb-warm-ext` alone
   delivers **3.17% off `rich-local` (6.27% on held-out)** with zero Stage-1
   memory and zero decode slowdown, beating a full per-block v1 root block.
3. **Do not adopt `s1s2-hybrid-wres` (v1 root copies) by default.** Its +0.69 pp
   incremental gain over `s1s2-warm-ext-first-wres` comes almost exclusively
   from P=16 `lumos` and `xenia`, while bringing in the entire v1 copy planner
   and decoder hook, 5× Stage-1 memory, and 15× root bake time.

## Reproduction

```bash
# Build research targets (-O3 for timings, RelWithDebInfo for unit tests)
cmake -S . -B build/warm-root-o3 -DCMAKE_BUILD_TYPE=Release -DARIXV_BUILD_RESEARCH_PACK=ON
cmake --build build/warm-root-o3 -j4 --target arixv_arxp_warm_root arxp_warm_root_test
ctest --test-dir build/warm-root-o3 -R arxp_warm_root_test --output-on-failure

# Global oracles (non-parallel upper bounds)
build/warm-root-o3/arixv_arxp_warm_root oracle \
  /home/esw/dev/arix-v/build/budget-71039d5/*.arxt > build/warm-root/final/oracle_all10.csv

# Locked final 10-pack benchmark under exclusive perf lock
MODES="v2,rich-local,pb-warm-v1,pb-warm-ext,pb-v1,s1s2-warm-ext-first,s1s2-warm-ext-first-wres,s1s2-warm-ext-best-wres,s1s2-hybrid,s1s2-hybrid-fast-wres,s1s2-hybrid-wres"
flock /tmp/arixv-neon-experiments-perf.lock bash -euo pipefail -c '
  for p in 8 16 1; do
    taskset -c 0-15 build/warm-root-o3/arixv_arxp_warm_root bench "$p" 11 \
      --modes="'"$MODES"'" /home/esw/dev/arix-v/build/budget-71039d5/*-p${p}.arxt \
      > "build/warm-root/final/p${p}.csv"
  done
'

# Summarize and verify confirm.csv baseline parity
python3 scripts/bench/arxp_warm_root_summary.py \
  build/warm-root/final/p1.csv build/warm-root/final/p8.csv build/warm-root/final/p16.csv \
  --confirm /home/esw/dev/arix-v/build/live/confirm.csv
```

## Validation

- **Zero production diff:** `git diff --stat src/ include/` is empty; all new
  targets in `CMakeLists.txt` are gated behind `ARIXV_BUILD_RESEARCH_PACK AND
  ARIXV_BUILD_ENCODER`.
- **Standard repo checks:**
  - `cmake --preset default && cmake --build --preset default -j4 && ctest --preset default -E check_generated`: **11/11 passed** (including `pack_test`, `pack_feature_gate`, `golden_test`, `public_api_test`, `fuzz_roundtrip_smoke`).
  - `python3 scripts/gen_grammar_tables.py --grammar-dir /home/esw/dev/arix-v/grammar-deps/spirv-headers/include/spirv/unified1 --check`: **passed** (worktree `grammar-deps/spirv-headers` is at a newer commit than `main`'s pinned grammar, so `check_generated` was run directly against `main`'s pinned copy).
  - `cmake --preset decoder-only && cmake --build --preset decoder-only -j2 && ctest --preset decoder-only -E check_generated`: **5/5 passed**.
  - `-DARIXV_BUILD_PACK=OFF` build & test: **9/9 passed**.
- **Research tests and sanitizers:**
  - `ctest --test-dir build/warm-root -R "arxp_"`: **9/9 passed** (`arxp_trace_test`, `arxp_trace_oracle_test`, `arxp_joint_test`, `arxp_live_test`, `arxp_warm_root_test`, `arxp_patch_pos_test`, `arxp_patch_value_exp_test`, `arxp_residual_ctx_test`, `arxp_remap_exp_test`).
  - `arxp_warm_root_test` passed in RelWithDebInfo, Release (`-O3`), ASan+UBSan, and TSan builds (covering 96 transfer-family/age/mode round-trips, goldens 09–13, exact `rich-local` byte parity vs `arxp_live::Bake`, `ARXW` rejection by `arixv_pack_inspect`, and synthetic edge/regression cases).
  - Corpus multi-threaded runs (`0ad-p8`, `xenia-p16`, `skia-p16`, `sascha_hlsl-p16`) passed cleanly under ASan+UBSan and (`0ad-p8`, `skia-p16`) under TSan with 4 workers.
- **Determinism and baseline parity:** `--check-det` passed across all 24 dev traces and all 6 held-out traces across all 23 candidate policies; `v2` and `rich-local` matched `/home/esw/dev/arix-v/build/live/confirm.csv` on bytes, fallback counts, and FNV-1a hashes across all 30 `(pack, P)` cases.

## On replanned packs

[arxp-replan.md](arxp-replan.md#warm-roots-on-replanned-packs) measures
these policies on top of replanned ARXP v2 decisions. After replanning,
`s1s2-warm-ext-first-wres` adds 2.07% when it warms the replanned winner
and 2.73% when the plan is chosen by warmed bytes (8.49% below frozen
rich-local in total). Root-only warming adds 0.7–1.8%.
