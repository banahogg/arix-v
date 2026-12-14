# ARXP V1.5c: causal ID prediction for v1 instruction copies (research)

Research only. Production is unchanged: the v1 and v2 formats, encoders and
decoders, the public API, standalone ARX2 and the goldens. V1.5c builds on
V1.5b's QF2 (ARXQ: extended warm transfer, first stage-1 snapshot). It
changes how a copied instruction's ID words are restored. That changes the
bitstream semantics again, so V1.5c packs use a second private container,
**ARXC**, which production decoders reject.

Code:

- `tools/research/arxp_v15c_ids.inc`: the ID restoration modes (`HookC`,
  `SigC`) and per-word accounting (`IdStats`). It is included by
  `arxp_v15b_codec.cpp`.
- `tools/research/arxp_v15b_codec.{h,cpp}`: these take an `id_mode`. With 0
  they write ARXQ, with the V1.5b code path. Otherwise they write ARXC.
- `tools/research/arxp_v15b.cpp`: driver keys `id` (mode bits) and `pids`
  (the planner's ID cost model), and `--idstats PATH`.
- `tests/arxp_v15b_test.cpp`: `TestV15c` and `TestV15cHostile`.
- One production-source change, research-only: `V1PlanKnobs::ids`
  (`src/pack.h`, `src/pack_block.inc`). It defaults to 0, which is the v1
  planner, and nothing outside the research driver sets it.

## Summary

Same 13 packs at P = 1, 8 and 16. All figures are complete container bytes,
including all signalling. The primary cohort is the original ten packs
without Wicked (27 cases). vk, bw and naga were not used for any choice.
Each column is (numerator / denominator − 1) on pooled bytes.

| Policy | vs QF2, no Wicked | vs QF2, all ten | vs QF2, held-out | Worst case vs QF2 | vs V2, no Wicked | vs auto, no Wicked | vs warm5, no Wicked | Bake vs V1 (P=1 / 8 / 16) |
|:--|--:|--:|--:|--:|--:|--:|--:|--:|
| QF2 (V1.5b) | 0 | 0 | 0 | 0 | −14.25% | −7.86% | +4.79% | 2.11× / 2.63× / 2.57× |
| C2: QF2 plans, ARXC mode 184 | −8.90% | −26.94% | −10.16% | −0.51% | −21.88% | −16.07% | −4.54% | 2.09× / 2.60× / 2.54× |
| **R2: replanned with the ID cost model, mode 184** | **−10.27%** | **−30.33%** | **−12.42%** | **−2.01%** | **−23.05%** | **−17.33%** | **−5.97%** | **1.35× / 1.81× / 1.72×** |
| RX2: R2 with mode 191 | −10.44% | −30.86% | −12.45% | −2.62% | −23.20% | −17.48% | −6.15% | (≈ R2) |

- **ID restoration was the largest remaining v1 cost.** In QF2 (no
  Wicked) it is 23.0% of payload bits, and copy signalling is 9.4%. The
  biggest item is defs (result IDs) that miss both the map and the running
  delta: 263k explicit gammas, 1.19 Mbit, 10.7% of payload. Most of them
  were predictable from decoded state. The next fresh ID would have hit
  55% of them, m(b − 1) + 1 77%, and a defs-only delta 79%. On Wicked, ID
  restoration is 52% of payload, and on 0ad 45%.
- **Three small candidate predictors close most of it.** These are a
  defs-only running delta, a "fresh ID" bit, and a neighbour mapping
  m(b − j) + j. With them, ID restoration falls to 16.4% of payload (no
  Wicked). Defs cost 0.94 bits per ID instead of 2.44, and 29.7% (not 52%)
  of Wicked's payload. Contexts on the existing bits gain almost nothing.
- **Cost-aware replanning pays once the planner knows the new costs.**
  Without the cost model, every global planner scale tried is neutral or
  worse (no Wicked). With it, plans gain another 1.4 points. Replanning is
  also *cheaper*: R2 bakes in 0.64–0.69× QF2's time (the cause was not
  profiled).
- **No regressions.** All 39 cases are smaller than QF2 (R2's smallest gain
  is −2.01%, xenia P16). R2 is smaller than V2 in 38 of 39 cases (lumos P8:
  +1.45%).
- **Decode cost is neutral against QF2.** Latency at 16 threads is 0.96 to
  1.01× QF2 by cohort (worst case skia P16 1.055×). Peak heap is 0.98 to
  1.03× (worst case sascha_hlsl P16 1.066×).
- **Remaining gap.** R2 is now **smaller** than warmed V2 (warm5): −5.97%
  without Wicked, −8.46% held-out and −2.30% over all ten. It is still
  larger on 0ad (+1.60%), angle (+10.63%) and Wicked (+1.77%), and in 9 of
  39 individual cases (worst: Wicked P16, +17.58%).
- **Recommendation: R2** (mode 184 + `pids=1, lit=900`). If a v1 decoder
  change is on the table, R2 is the candidate to carry forward. It adds
  four bounded predictors with constant per-word work and one context bit
  each, needs no tables beyond v1's, and gives −10% over QF2 at lower bake
  and equal decode. RX2's extra bits (skip, agree, hist) add 0.17 points
  for three more contexts and are not worth the format surface.

## Where the ID bits go

Accounting is per ID word of a copied instruction, measured in the encoder
(`--idstats`, first candidate only). Roles are 1 = def (result ID) and
2 = use. Bits are the ideal costs of the coded probabilities; the container
bytes in the results are the real figures. The no-Wicked cohort is the
original ten packs without Wicked at P = 1, 8 and 16.

| Item (no Wicked) | QF2 | R2 |
|:--|--:|--:|
| payload | 11.10 Mbit | 9.96 Mbit |
| copy signalling (start, rep, dist, pos, len) | 9.38% | 10.56% |
| ID restoration total | 22.97% | 16.38% |
| defs: bits per ID | 2.44 | 0.94 |
| defs: explicit events / bits | 262,770 / 1.19 Mbit (10.7%) | 30,353 / 0.26 Mbit (2.6%) |
| uses: bits per ID | 0.70 | 0.63 |
| uses: explicit events / bits | 105,806 / 0.81 Mbit (7.3%) | 84,646 / 0.69 Mbit (6.9%) |

Under QF2, what a defs explicit would have hit (no Wicked; one ID may count
in several):

| Candidate | Would hit |
|:--|--:|
| next fresh ID | 143,480 (55%) |
| m(b − 1) + 1 | 201,886 (77%) |
| m(b + 1) − 1 | 11,390 (4%) |
| defs-only running delta | 207,358 (79%) |
| last def + 1 | 190,018 (72%) |
| residual within ±2 | 51,331 (20%) |

- **The map and delta bits are already efficient.** Map hits cost
  0.07–0.23 bits on average. The delta bit is wasted (coded when the map
  entry equals b + d, so a miss is implied) on 0.04% of bits.
- **Defs were the problem.** In v1 a def's prediction is b + d with d
  shared by defs and uses. Uses mostly hit the map, so d drifts towards
  the uses' offsets. A copied block of defs then misses the delta on every
  word after the first new correspondence. That is why "defs-only delta"
  and "neighbour + 1" each recover most of them.
- **What remains after R2 is the uses' explicit residuals** (6.9% of
  payload, 85k events, 8.1 bits each). They are IDs defined outside any
  copied span, with no structural relation that these candidates see. Only
  19% of them are within ±2 of b + d.

## ARXC

ARXC is ARXQ (`docs/development/arxp-v15b.md`) with:

- the magic "ARXC";
- byte 9: the ID mode, nonzero;
- the counts, tables, block lengths and checksum after it as before (the
  checksum covers byte 9).

The decoder rejects an ARXC header whose byte 9 is 0, and production rejects
the magic. Every byte of signalling is in the measured sizes: one header
byte more than ARXQ.

### Restoration

Per ID word of a copied instruction with base word b, the (target, base)
correspondence table m and running delta d (v1's state), candidates are
tried in order. Each one is a binary hit bit, and the first hit wins:

1. **map**: t == m(b), if b has an entry. Context: role, plus the `agree` and
   `hist` contexts if those bits are set.
2. **delta**: t == b + d. Context: role and whether b had an entry. With
   **kIdDefDelta (128)**, defs use a running delta that only defs update
   (per target and base); uses keep v1's shared d. With **kIdSkip (1)**,
   this bit is omitted when m(b) == b + d.
3. **fresh (8)**, defs only: t == F, where F is 1 + the largest ID word the
   target member has decoded so far. Skipped when F equals a candidate
   already rejected.
4. **near (16)**: t == N, where N is m(b − 1) + 1, else m(b + 1) − 1, from the
   first entry found. **kIdNearWide (32)** searches m(b − j) + j for
   j = 1..4, then m(b + j) − j for j = 1..2. Skipped when N equals a
   rejected candidate or when there is no entry.
5. **explicit**: gamma(zigzag(t − (b + d))), with the delta from step 2.
   **kIdExplCtx (64)** gives the gamma a separate model when b had an
   entry.

Then m(b) := t, and the deltas are updated. Mode bits 2 (**agree**: whether
m(b) == b + d) and 4 (**hist**: the same role's previous outcome, as map,
delta or other) only add contexts.

| Mode | Bits | Meaning |
|--:|:--|:--|
| 184 (R2, C2) | 128 + 32 + 16 + 8 | defs-only delta, fresh, wide near |
| 191 (RX2) | 184 + 1 + 2 + 4 | + skip, agree, hist |
| 255 | 191 + 64 | + explicit context |

### Causality and independence

- Every candidate uses only state that the decoder has when it reaches the
  word: the target member's earlier words, and the base member's words.
- The table, deltas and max ID are reset per target member (stamped by
  member index), as v1's map is.
- The `SigC` probabilities live per block, as v1's do.
- No state crosses blocks, and stage-2 blocks see only stage-1 members and
  snapshots, as in ARXQ. Parallel decode is unchanged.
- The decoder is checked byte-exact on every pack, threaded and serial.

## The planner's ID cost model (`pids`)

V1.5a's planner costs each candidate copy with v1's restoration, using the
map bit, delta bit, and explicit log2 bound per ID word. `V1PlanKnobs::ids
= 1` costs it the way mode 184 codes it:

- defs predict with their own running delta;
- a miss tries the neighbour candidate (the same j = 1..4 / 1..2 search,
  over the overlay and the map) with its own adaptive `near_hit` bin;
- the remaining cost is the explicit bound.

The planner does not model the fresh bit. It is a planning cost only; the
coded stream is whatever the mode says. `lit = 900` scales the literal cost a copy is credited with saving
(`lit_pm`) from 1000 to 900. With the cost model it gains another 0.35
points; without it, it loses 1.82% (s5). R2 copies 3.6% more instructions
than QF2 (no Wicked).

## Experiments

All sweeps use the C1 plan only (hubs = 1, bias = 4000, the QF2 ARXQ
settings), on the original ten packs at P = 1, 8 and 16. Figures are
pooled bytes against the named base, no Wicked; "all ten" includes it.
Files: `build/v15c/s1..s7.csv`.

### s1: single mechanisms (base: mode 0, i.e. QF2-C1)

| Variant | Mode | No Wicked | All ten | Worst case |
|:--|--:|--:|--:|--:|
| skip | 1 | −0.01% | −0.01% | 0.00% |
| agree | 2 | −0.04% | −0.14% | +0.06% |
| hist | 4 | −0.07% | −0.06% | +0.31% |
| fresh | 8 | −3.76% | −20.14% | +0.21% |
| near | 16 | −7.23% | −26.68% | −0.78% |
| def delta | 128 | −6.17% | −20.06% | +1.82% |
| def delta + fresh | 136 | −6.85% | −21.92% | +1.87% |
| def delta + near | 144 | −8.05% | −25.83% | −0.12% |
| fresh + near | 24 | −7.42% | −26.25% | −0.71% |
| def delta + fresh + near | 152 | −8.35% | −26.14% | −0.05% |
| + skip, agree, hist | 159 | −8.49% | −26.54% | −0.39% |

### s2: neighbour width and the explicit context (base: 159)

| Variant | Mode | No Wicked | All ten |
|:--|--:|--:|--:|
| wide near | 191 | −0.32% | −0.52% |
| explicit context | 223 | +0.04% | +0.04% |
| both | 255 | −0.28% | −0.47% |
| near + wide only | 48 | +0.81% | −0.78% |
| without fresh | 183 | +0.02% | −0.08% |
| core (no skip/agree/hist) | 184 | −0.17% | +0.03% |

### s6: leave one out from 191 (fixed plans)

| Removed | Mode | No Wicked | All ten | Worst case |
|:--|--:|--:|--:|--:|
| skip | 190 | +0.02% | +0.02% | +0.06% |
| agree | 189 | +0.03% | +0.21% | +0.24% |
| hist | 187 | +0.11% | +0.34% | +0.78% |
| fresh | 183 | +0.34% | +0.43% | +1.66% |
| near | 175 | +1.97% | +6.30% | +8.63% |
| wide | 159 | +0.32% | +0.52% | +2.55% |
| def delta | 63 | +0.74% | −0.08% | +6.72% |
| skip + agree + hist (= 184) | 184 | +0.15% | +0.55% | +0.79% |
| … and fresh (= 176) | 176 | +0.50% | +0.98% | +2.32% |

Neighbour prediction is the core mechanism. The defs-only delta and fresh
bit add about 1 point together. Contexts are worth 0.15 points in total.

### s3–s5, s7: replanning (base: mode 191, fixed plans, unless noted)

| Variant | No Wicked | All ten | Worst case |
|:--|--:|--:|--:|
| bias 0 / 2000 / 8000, no cost model | +0.11% / +0.04% / 0.00% | −0.16% / −0.11% / +0.27% | |
| lit 1100 / 1200 / 1400, no cost model | +0.04% / +0.36% / +1.71% | −1.31% / −1.94% / −1.73% | |
| `pids=1` | −1.01% | −4.65% | +0.17% |
| `pids=1`, bias 2000 / 8000 | −0.87% / −1.18% | −4.58% / −4.69% | |
| **`pids=1`, lit 900** | **−1.36%** | **−4.79%** | **−0.26%** |
| `pids=1`, lit 900 → 800 / 700 (s5, vs lit 900) | −0.06% / +0.27% | +0.14% / +0.77% | |
| `pids=1`, lit 900, bias 8000 (s5, vs lit 900) | +0.03% | +0.09% | |
| lit 900 without `pids` (s5, vs `pids` lit 900) | +1.82% | +7.69% | +8.96% |
| s7: mode 184 replanned (vs 184 fixed) | −1.35% | −4.60% | −0.25% |
| s7: mode 191 replanned (vs 184 fixed) | −1.51% | −5.31% | −0.25% |

- **Global scales without the cost model only help Wicked.** Every one is
  neutral or worse without Wicked.
- **The cost model is what makes replanning pay.** lit 800 is within noise
  of 900 and was not taken.

### Negative and dropped

- **Contexts on the existing bits** (skip, agree, hist): about 0.15 points
  together. Not recommended.
- **Explicit-gamma context** (64): +0.04%.
- **A fresh-bit context on the explicit residual** (an earlier mode bit,
  removed): −0.40% without Wicked, but worst case +13.6%, and residual 0
  becomes possible when F was not tried, which gamma cannot code. Dropped.
- **A role-separated delta for uses too** (an earlier mode bit, removed):
  uses are better served by the shared delta. Defs-only replaced it.
- **Global lit/bias scaling** without the ID cost model: see s3.
- **Uses' explicit residuals** remain the largest ID item. None of the
  candidates here addresses them. The would-hit counters show no simple
  predictor above 5%.

## Results (locked settings; build/v15c/report.md)

All 13 packs at P = 1, 8 and 16, `--det`. The research driver decodes every
pack and compares it byte for byte. C2, R2 and RX2 are each the smaller of
the C1 and C1h0 plans; at P = 1 only C1. References: V1 and V2 from the
review's packs, auto as V1.5a, warm5 from the warm-root review, S2 from
V1.5a, and QF2 from V1.5b.

### Bytes

| Cohort (cases) | QF2 | C2 | R2 | R2 vs QF2 | R2 vs S2 | R2 vs V1 | R2 vs V2 | R2 vs auto | R2 vs warm5 |
|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| no Wicked (27) | 1,387,462 | 1,263,967 | 1,244,991 | −10.27% | −17.21% | −23.50% | −23.05% | −17.33% | −5.97% |
| all ten (30) | 3,529,675 | 2,578,945 | 2,459,208 | −30.33% | −33.06% | −39.05% | −22.58% | −19.75% | −2.30% |
| held-out (9) | 460,948 | 414,122 | 403,688 | −12.42% | −20.82% | −27.29% | −25.47% | −24.81% | −8.46% |
| 0ad (3) | 149,317 | 105,036 | 102,193 | −31.56% | −34.47% | −46.04% | −10.34% | −10.34% | +1.60% |
| angle (3) | 63,905 | 54,616 | 53,773 | −15.85% | −19.59% | −27.90% | −5.32% | −5.32% | +10.63% |
| Wicked (3) | 2,142,213 | 1,314,978 | 1,214,217 | −43.32% | −44.05% | −49.57% | −22.09% | −22.09% | +1.77% |

R2 vs QF2 by P (no Wicked): −13.69% / −9.75% / −8.19% at P = 1 / 8 / 16.
The per-case median is −9.32%.

- **auto+R2** (the smaller of V2 and R2) picks R2 in 38 of 39 cases. Without
  Wicked it is −17.43% against auto and −6.09% against warm5.
- **Cases where R2 is larger than warm5**: 0ad P16 (+12.1%), angle P1, P8
  and P16 (+3.1%, +12.4%, +15.2%), lumos P8 (+17.2%), xenia P8 (+13.4%),
  Wicked P16 (+17.6%), bw P16 (+1.6%) and naga P16 (+0.06%). These are the
  packs where V2's bulk span copies and warm roots cover very long shared
  runs.

### Bake time

Single core (`taskset -c 2`, under the perf lock), every candidate encode
included. Sum of ms over all 13 packs; ratio against V1.

| Mode | P=1 | P=8 | P=16 |
|:--|--:|--:|--:|
| V1 | 5,732 (1.00×) | 10,458 (1.00×) | 10,049 (1.00×) |
| QF2 (C1 + C1h0) | 12,067 (2.11×) | 27,493 (2.63×) | 25,806 (2.57×) |
| C2 | 11,987 (2.09×) | 27,140 (2.60×) | 25,540 (2.54×) |
| R2 | 7,716 (1.35×) | 18,962 (1.81×) | 17,242 (1.72×) |

The worst per-case R2/QF2 bake ratio is 1.23× (lumos P16). The ID modes
themselves cost nothing measurable in encode time.

### Decode latency and memory

16 threads (`taskset -c 0-15`, perf lock), median of 13 runs, summed over
cases.

| Cohort | P | V1 | S2 | QF2 | R2 | R2/QF2 | R2/S2 | Worst case R2/QF2 |
|:--|--:|--:|--:|--:|--:|--:|--:|:--|
| no Wicked | 1 | 168.0 | 160.2 | 172.5 | 171.5 | 0.995 | 1.071 | xenia 1.023 |
| no Wicked | 8 | 28.2 | 27.7 | 30.6 | 30.2 | 0.986 | 1.090 | lumos 1.004 |
| no Wicked | 16 | 17.8 | 17.5 | 18.7 | 18.6 | 0.997 | 1.062 | skia 1.055 |
| Wicked | 1 | 371.1 | 362.0 | 395.7 | 385.4 | 0.974 | 1.065 | |
| Wicked | 8 | 63.5 | 63.8 | 65.1 | 63.9 | 0.982 | 1.002 | |
| Wicked | 16 | 41.8 | 43.4 | 46.5 | 44.5 | 0.959 | 1.027 | |
| held-out | 1 | 56.2 | 52.5 | 58.2 | 58.0 | 0.996 | 1.105 | vk 1.001 |
| held-out | 8 | 8.9 | 8.7 | 9.7 | 9.7 | 0.998 | 1.109 | vk 1.004 |
| held-out | 16 | 5.9 | 5.7 | 6.2 | 6.3 | 1.013 | 1.105 | bw 1.064 |

Peak heap during decode (sum over all 39 cases; `arixv_arxp_v15b_mem`):

| P | V1 | S2 | QF2 | R2 | R2/QF2 | Worst case R2/QF2 |
|--:|--:|--:|--:|--:|--:|:--|
| 1 | 66.4 MB | 68.7 MB | 81.9 MB | 82.4 MB | 1.007 | sascha_hlsl 1.016 |
| 8 | 53.7 MB | 57.7 MB | 62.2 MB | 61.2 MB | 0.984 | vk 1.028 |
| 16 | 76.9 MB | 81.7 MB | 83.0 MB | 85.5 MB | 1.029 | sascha_hlsl 1.066 |

The ID modes add a few bytes per (target, base) pair (`RoleDeltas`). The
differences track plan changes (copy count and member sizes), not the
mechanism.

## Verification

- **Production unchanged.**
  - `V1PlanKnobs::ids` defaults to 0. The planner code it gates is not
    reached otherwise.
  - The default CLI's v1, v1 `--fast-decode`, v2 and auto outputs are
    byte-identical to the reference packs in all 39 cases.
  - The goldens and every preset pass.
- **ARXQ unchanged.** id mode 0 writes ARXQ through the V1.5b code path. The
  V1.5b checks (ARXQ = v1 with v1 families) still pass.
- **Rejected by production.**
  - API: `arixv_pack_inspect` returns BAD_CONTAINER and `arixv_decode`
    fails (asserted in the test).
  - CLI: the current and fa9ae12 CLIs reject `.arxc`.
- **Byte-exact and deterministic.**
  - The driver decodes and compares every research pack.
  - The final step encodes each one twice (`--det`), 39 cases × 6
    variants.
  - The bake step's separate processes reproduce the same sizes.
- **Tests.** `arxp_v15b_test` adds:
  - `TestV15c`: modes 1, 2, 4, 8, 16, 32, 64, 128, 184, 191 and 255, with
    default, S2 and S2 + `ids=1, lit=900` plans, on the golden packs. It
    checks round trips (threaded and serial), determinism with and without
    `IdStats`, and the ARXC magic and byte 9.
  - `TestV15cHostile`: every truncation fails, bit flips don't crash, id
    byte 0 is rejected, ARXQ bytes relabelled ARXC are rejected, and mode
    0 writes ARXQ.
- **Presets.** Results are listed in the commit message: default, release,
  asan, tsan, decoder-only, `ARIXV_BUILD_PACK=OFF`, the research build, and
  fuzz-smoke.

## Limitations

- **A format change.** ARXC needs a decoder that knows these modes (or a v1
  revision), on top of ARXQ's. It is a research container: trusted local
  inputs only.
- **The planner models near but not fresh.** A fuller cost model might move
  a few more copies.
- **Uses' explicit residuals are not addressed.** They are the largest
  remaining ID item (6.9% of payload).
- **FAST_DECODE-style v1 variants were not studied** with these modes.
- **Tuned on the original ten.** The held-out packs agree: R2 is −12.42%
  against QF2, and every case is smaller.
- **One machine, one quiet run.** Reference figures for V2 and warm5 decode
  come from the V1.5a session.

## Reproduce

Run from the repository root. This needs:

- `build/v15a/lists` (from `scripts/bench/arxp_v15a.sh build`);
- V1.5a's and V1.5b's results, for the reference columns and the S2 and
  QF2 packs (`scripts/bench/arxp_v15b.sh final decode`);
- the main checkout's corpus and review evidence (`ARIXV_DATA`,
  `ARIXV_REVIEW`).

The grammar is pinned at spirv-headers 02c0394.

```bash
scripts/bench/arxp_v15c.sh build    # build/rel: arixv_arxp_v15b{,_mem}, CLI
scripts/bench/arxp_v15c.sh ids      # ID-bit accounting: ids{0,1,2}.summary
scripts/bench/arxp_v15c.sh sweep    # s1..s7 (bytes, C1 plan, original ten)
scripts/bench/arxp_v15c.sh final    # C2, R2, RX2 with --det, build/v15c/out
scripts/bench/arxp_v15c.sh bake     # pinned single-core encode timings
scripts/bench/arxp_v15c.sh decode   # latency (16 threads) + peak heap
scripts/bench/arxp_v15c.sh report   # build/v15c/report.md
```

R2 is the smaller of

```
Rc1:  order=1,coding=1,hubs=1,cost=1,bias=4000,pref=512,pmax=32,lit=900,pids=1,bf=255,sf=255,sel=3,id=184
Rch0: the same with hubs=0
```

At P = 1 it uses Rc1 only. C2 drops `lit=900,pids=1`. RX2 uses `id=191`.
