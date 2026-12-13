# ARXP V1.5b: extended warm-model transfer in the v1 copy architecture (research)

Research only. Production is unchanged: the v1 and v2 formats, encoders and
decoders, the public API, standalone ARX2 and the goldens. V1.5b keeps
V1.5a's v1 layout, plans and instruction copies. It changes one thing: how
much of the probability model a structurally coded member inherits. That
changes the bitstream semantics, so V1.5b packs use a private container,
**ARXQ**, that production decoders reject:

- `arixv_pack_inspect` and `arixv unpack` (current and fa9ae12) report
  BAD_CONTAINER.
- `arixv_decode` and `arixv d` report UNSUPPORTED_FORMAT.

Code:

- `tools/research/arxp_v15b_codec.{h,cpp}`: the ARXQ encoder and decoder.
  It compiles the model through `arxp_warm_root_stream.cpp` and reuses the
  warm-root research's `ext_transfer` family walk.
- `tools/research/arxp_v15b.cpp`: the driver `arixv_arxp_v15b`.
- `tests/arxp_v15b_test.cpp`.
- The one production-source change is a research-only hook,
  `V1Tuning::coder` (`pack::V1BlockCoder`, `src/pack.h`). It replaces the
  block coder inside `EncodeV1` and is null everywhere outside research
  tools.

## Summary

Same 13 packs at P = 1, 8 and 16, complete container bytes including all
signalling. The baseline is V1.5a S2, the smaller of the C1 and C1h0 v1
packs. The primary cohort is the original ten packs without Wicked (27
cases). vk, bw and naga were not used for any choice.

| Policy | vs S2, no Wicked | vs S2, held-out | vs S2, all 39 | Worst case vs S2 | vs auto, no Wicked | vs auto, held-out | Bake vs V1 (P=1 / 8 / 16) |
|:--|--:|--:|--:|--:|--:|--:|--:|
| S2 (V1.5a, pure v1) | 0 | 0 | 0 | 0 | −0.15% | −5.03% | 2.06× / 2.59× / 2.53× |
| **QF2: all families, first stage-1 snapshot** | **−7.73%** | **−9.59%** | **−4.61%** | **−0.60%** | **−7.86%** | **−14.14%** | **2.07× / 2.59× / 2.54×** |
| QS2: all families, snapshot chosen by bytes | −8.03% | −10.52% | −4.86% | −0.63% | −8.17% | −15.02% | 2.06× / 3.04× / 3.42× |
| Q1: QS2 on the C1 plan only | −6.99% | −10.52% | −4.48% | +11.65% | −7.12% | −15.02% | 2.06× / 1.21× / 1.49× |
| warm5 (warmed V2, warm-root review) | −11.95% | −13.51% | −29.29% | | −12.08% | −17.86% | |

- **The extended transfer is a large, consistent win in the v1
  architecture.** Every one of the 39 cases is smaller than S2. QF2 is
  −14.75% against the locked V1 without Wicked (S2: −7.60%) and −16.97%
  held-out (S2: −8.16%).
- **Most of the gain is within the block.** Carrying all model families
  from member to member, instead of v1's opcode, count and enum, gives
  −6.23% (no Wicked), with no stage-1 state at all. That includes all of
  P = 1 (−8.36%). Stage-1 → stage-2 snapshots add 1.4–1.8 points on top.
  Alone, on v1 families, they give −1.07% to −1.38%.
- **QF2 is the smallest useful mechanism.** It has the same bake time as
  S2 (one Q encode per plan), one published snapshot (102–227 KB), and one
  selector varint per stage-2 block. Choosing each block's snapshot by
  bytes (QS2) gains only 0.3 points without Wicked and 0.9 points held-out,
  and costs 17–35% more bake (up to 2.05× S2 on bw P=16).
- **Decode cost.** Latency is +3% to +10% against S2 at 16 threads (worst
  case +17.5%, angle P=8). Peak heap is +4% to +19%.
- **Remaining gap.** Without Wicked, QS2 is 4.44% larger than warmed V2
  (warm5); on the held-out packs, 3.46% larger. auto+QS2 (the smaller of V2
  and QS2) is within 0.94% of warm5 without Wicked. On Wicked, 0ad and
  angle, V2's bulk spans still win by 10–45%, and extended stats recover
  only 1–6% there.
- **Recommendation.** If a decoder change for v1 is on the table, QF2 is
  worth carrying forward as a format candidate: no extra bake, a small and
  bounded decoder cost, and a uniform 4–14% gain. Without that, it is a
  measurement of what warm statistics are worth inside v1 copies. Choosing
  plans by warmed bytes is unnecessary: the S2 plan choice made with v1
  bytes picks the same plan in 38 of 39 cases (QS2fix in the report).

## ARXQ

ARXQ is the ARXP v1 container with:

- the magic "ARXQ" and version 1;
- byte 6: bit 0 WARM (required), bit 2 stage-2 snapshot selectors, bits
  4–5 age policy;
- byte 7: within-block families;
- byte 8: stage-1 snapshot families;
- the v1 counts, tables, block lengths and FNV checksum (over all
  preceding bytes) as before.

`arxp_v15b_codec.h` has the full layout.

A coded block is a v1 block stream (copy flags, ID restoration and dup/byte
members as in v1), with two changes:

1. A structural member after the first starts from the previous structural
   member's model, transferred through the byte-7 families (v1: 7 = opcode,
   count, enum).
2. With selectors on, a coded stage-2 payload starts with a varint: 0 means
   a fresh model, and i + 1 means stage-1 block i's snapshot. The snapshot
   is that block's last structural member's final model, stripped to the
   byte-8 families. The block's first structural member starts from it.

With `bf = 7, sf = 0`, ARXQ's payloads are byte-identical to v1's; the test
checks this on every golden set.

What a snapshot holds. It is built with `ext_transfer::NextModel` into a
fresh `ModelState`, so it keeps only probability values and ages:

| Family (mask) | Contents |
|:--|:--|
| v1 (7) | opcode, count and enum models |
| header (8) | header and generator models |
| id probs (16) | result, type and ID-slot probabilities |
| literals (32) | integer, float and ext-inst literal models |
| strings (64) | string probability models |
| string history (128) | the string match history and MTF pool |

String history is decoded content, not IDs. A snapshot carries no tracker,
no ID tables and no module-local maps, which `ModelState` construction
resets. The decoder builds only the snapshots that some stage-2 selector
names, and reads each selector before stage 1 runs. Stage-1 blocks decode
independently, then stage-2 blocks decode independently against the
stage-1 members and snapshots. Parallel decode is preserved.

All signalling is in the measured bytes:

- one header byte more than v1 (bytes 7 and 8 replace v1's reserved
  byte 7);
- one selector varint per coded stage-2 block (12–33 per pack).

## Experiments (sweep: build/v15b/sweep-*.csv)

All on the 13 packs × P = 1, 8, 16. The cohort columns below are pooled
against the same plan's v1 pack (C1). Choices used only the no-Wicked
original cohort.

| Variant (C1 plan) | no Wicked | P=1 | P=8 | P=16 | held-out | worst (no Wicked) |
|:--|--:|--:|--:|--:|--:|--:|
| bf=7 (v1 coding in ARXQ) | +0.00% | +0.00% | +0.00% | +0.00% | +0.00% | +0.01% (1 byte) |
| **within block only** | | | | | | |
| bf=127 (all probabilities) | −4.78% | −6.51% | −4.62% | −3.63% | −6.47% | −0.27% |
| bf=255 (+ string history) | −6.23% | −8.36% | −6.07% | −4.80% | −8.76% | −0.28% |
| **stage-1 → stage-2 only (bf=7)** | | | | | | |
| sf=255, hub selector | −1.07% | 0 | −1.39% | −1.56% | −1.09% | +0.01% |
| sf=255, chosen by bytes | −1.38% | 0 | −1.76% | −2.06% | −1.27% | +0.01% |
| **both (bf=255, sf=255)** | | | | | | |
| hub (most-copied stage-1 block) | −7.57% | −8.36% | −7.83% | −6.76% | −10.24% | −0.63% |
| hub or none, by bytes | −7.58% | −8.36% | −7.83% | −6.77% | −10.24% | −0.63% |
| first stage-1 block | −7.67% | −8.36% | −8.07% | −6.79% | −9.60% | −0.09% |
| any or none, by bytes | −7.97% | −8.36% | −8.28% | −7.41% | −10.52% | −0.63% |

The C1h0 plan gives the same picture: bf=255 −6.24%, first −7.78%, by
bytes −8.03%.

Family ablation. Each row is v1's families plus one more, within the block
only, without Wicked:

| Added family | Gain |
|:--|--:|
| header | −0.90% |
| id probs | −1.84% |
| literals | −0.62% |
| strings | −1.41% |
| string history | −2.39% |
| strings + history | −2.87% |
| all | −6.23% |

Every family helps. The single-family gains sum to 7.2%, against 6.2% for
all together, so they overlap only a little. The stage-1
snapshot families behave the same way (sf = 7 / 15 / 23 / 39 / 71 / 127 /
255 with bf = 7, by bytes: −0.61 / −0.66 / −0.90 / −0.71 / −0.77 / −1.22 /
−1.38%).

Adaptation ages (bf = 255):

| Age policy | Gain vs C1 | Worst case |
|:--|--:|--:|
| carry (v1's age caps) | −6.23% | |
| mid caps | −5.54% | |
| reset to age 0 | −0.89% | +3.51% |

With snapshots, the order is the same: carry −7.97%, mid −7.23%, reset
−1.90%. Carrying wins, as in the warm-root study.

Wicked gains only 1.2–1.4% (QS2 vs S2: all ten −4.07%, without Wicked −8.03%), and
Xenia only 0.6–1.0%. Both are dominated by long near-duplicate content
that copies already cover.

Plans. Choosing between C1 and C1h0 by warmed bytes (QS2) and by v1 bytes
(QS2fix) agree in 38 of 39 cases; the exception differs by 113 bytes. C1
alone keeps V1.5a's hub outlier (Xenia P=16 +11.65% vs S2), so both plans
are still needed. The planner's cost pass still uses v1-family warm costs;
an extended-family cost pass is not tried.

## Results (locked settings; build/v15b/report.md)

Pooled bytes, % vs locked V1:

| Mode | no Wicked | all ten | held-out | all 13 |
|:--|--:|--:|--:|--:|
| V1 | 1,627,432 | 4,035,040 | 555,171 | 4,590,211 |
| FAST | +1.93% | +2.06% | +2.01% | +2.05% |
| V2 | −0.58% | −21.28% | −2.43% | −19.00% |
| auto (V1 or V2) | −7.47% | −24.06% | −3.30% | −21.55% |
| warm5 (warmed V2) | −18.64% | −37.62% | −20.57% | −35.55% |
| S2 | −7.60% | −8.95% | −8.16% | −8.86% |
| auto+S2 | −11.56% | −25.71% | −8.31% | −23.61% |
| **QF2** | **−14.75%** | −12.52% | **−16.97%** | −13.06% |
| QS2 | −15.03% | −12.66% | −17.82% | −13.28% |
| auto+QF2 | −17.67% | −28.17% | −16.97% | −26.82% |
| auto+QS2 | −17.88% | −28.26% | −17.82% | −27.00% |

By P, no Wicked, vs V1:

| P | S2 | QF2 | QS2 |
|--:|--:|--:|--:|
| 1 | −8.46% | −16.11% | −16.11% |
| 8 | −8.77% | −15.99% | −16.34% |
| 16 | −5.82% | −12.50% | −12.93% |

Per case vs S2 (QF2):

| Cohort | Median | Worst | Best | Cases worse than S2 |
|:--|--:|--:|--:|--:|
| no Wicked | −7.57% | −0.60% | −13.46% | 0 |
| held-out | −10.41% | −5.65% | −13.85% | 0 |

Per-pack bytes are in the report. Notes:

- The sascha packs, vk and bw gain 10–14%.
- quake3e, lumos, skia and naga gain 5–9%.
- 0ad and angle gain 3–6%.
- Wicked and Xenia gain about 1%.

QS2 vs V2 per case:

- QS2 beats V2 in 29 of 39 cases.
- V2 stays smaller on 0ad, angle and Wicked at every P, and on lumos at
  P=8.
- In those cases auto+QS2 takes V2.

### Bake time

Single core (taskset -c 2), one variant per process, sum over all 13
packs. Every candidate encode is counted. QF2 and QS2 encode both plans
(at P = 1, one plan, as S2).

| Mode | P=1 | P=8 | P=16 |
|:--|--:|--:|--:|
| V1 | 5.4 s (1.00×) | 10.0 s | 9.7 s |
| C1 | 2.06× | 0.99× | 1.05× |
| S2 | 2.06× | 2.59× | 2.53× |
| C1 + bf=255 | 2.08× | 0.99× | 1.05× |
| C1 + bf=sf=255, hub | 2.07× | 0.99× | 1.05× |
| C1 + bf=sf=255, first | 2.07× | 0.99× | 1.05× |
| Q1 (C1, by bytes) | 2.06× | 1.21× | 1.49× |
| **QF2** | **2.07×** | **2.59×** | **2.54×** |
| QS2 | 2.06× | 3.04× | 3.42× |

- The extended transfer itself costs nothing measurable at bake time.
- Choosing by bytes encodes each stage-2 block once per published snapshot
  plus once fresh: 5 encodes at P=8 and 9 at P=16.
- Worst per-case QF2/S2 is 1.03×. Worst QS2/S2 is 2.05× (bw P=16).

### Decode latency and memory

`arixv_arxp_v15b time 16 13`: 16 threads (min(P, 16) workers), 13 runs,
median ms. It interleaves:

- V1: review v1 pack, public staged API;
- S2: v1 pack, public staged API;
- E1: ARXQ with bf=7 (v1 coding), research decoder;
- QS2 and QF2.

| Cohort | P | V1 | S2 | E1 | QS2 | QF2 | QS2/S2 | QF2/S2 | QS2/E1 |
|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| original | 1 | 535.6 | 516.8 | 517.1 | 552.9 | 553.9 | 1.070 | 1.072 | 1.069 |
| original | 8 | 90.6 | 90.7 | 89.8 | 93.0 | 93.5 | 1.025 | 1.031 | 1.035 |
| original | 16 | 61.1 | 61.4 | 56.7 | 60.6 | 64.9 | 0.986 | 1.057 | 1.068 |
| held-out | 1 | 56.6 | 52.1 | 52.1 | 57.1 | 57.3 | 1.097 | 1.099 | 1.096 |
| held-out | 8 | 8.7 | 8.4 | 8.5 | 9.2 | 9.3 | 1.092 | 1.106 | 1.079 |
| held-out | 16 | 5.7 | 5.4 | 5.5 | 6.0 | 6.0 | 1.095 | 1.100 | 1.079 |

- E1 ≈ S2, so the research decoder's own overhead is negligible. Q/E1 is
  the cost of the mechanism: +3.5% to +9.6%.
- The cost comes from the extended per-member transfer (more contexts
  copied and live), not from snapshots: P=1 has none and shows the same
  ratio.
- Worst case vs S2 is +17.5% (angle P=8); others are ≤ +14.5%.
- For scale, the V1.5a session measured V1 744 ms, FAST 645, V2 188 and
  warm5 278 (sums over all 39 cases). V1.5b does not change v1's position
  relative to V2 and warm-root decode speed.

Peak heap during decode (`arixv_arxp_v15b_mem`, counting operator new),
sum over cases:

| P | QS2/S2 | QF2/S2 | Worst |
|--:|--:|--:|:--|
| 1 | 1.19 | 1.19 | bw 1.27 |
| 8 | 1.06 | 1.05 | bw 1.20 |
| 16 | 1.09 | 1.04 | quake3e 1.20 |

- Published snapshots are 102–227 KB for QF2 (one) and 155 KB–1.56 MB for
  QS2 (all the referenced ones), estimated by `EstimateModelBytes`.
- Scratch: a production-grade decoder would hold the referenced snapshots
  next to the stage-1 members in scratch. That is about 0.1–0.2 MB per
  pack for QF2.

## Verification

- **Production unchanged.**
  - The default CLI's v1, v1 `--fast-decode`, v2 and auto outputs are
    byte-identical to the review's packs (or V1.5a's verified outputs for
    auto) in all 39 cases.
  - The goldens and every preset pass.
  - With the hook null, `EncodeV1` is the V1.5a code path. With the hook
    set and v1 settings, ARXQ's payloads equal v1's, which the test checks
    on all golden sets at P = 1/4/8/16, production and S2 knobs.
- **Rejected by production.**
  - API: `arixv_pack_inspect` returns BAD_CONTAINER and `arixv_decode`
    fails (asserted in the test).
  - CLI: the current and fa9ae12 CLIs fail with "bad container" (unpack)
    and "unsupported format" (d).
- **Byte-exact and deterministic.**
  - Every research pack is decoded and compared by the driver.
  - The final step encodes each one twice (`--det`), 39 cases × 7
    variants.
  - The bake step's separate processes reproduce the same sizes, which the
    report asserts.
- **Tests.** `arxp_v15b_test` covers:
  - v1 equivalence;
  - round trips over 10 family/age/selector configurations, P = 1/2/4/8,
    production and S2 plans, on every golden pack and their union, with
    threaded and serial decode;
  - determinism;
  - production rejection;
  - every truncation, bit flips across the pack, and invalid flags.

  It passes in Release, under ASan/UBSan and under TSan.
  `arxp_v15b_run_p{1,8}` run the driver with `--det` on golden packs.
- **Presets.** Results are listed in the commit message: default, release,
  asan, tsan, decoder-only, `ARIXV_BUILD_PACK=OFF`, the research build,
  and fuzz-smoke.

## Limitations

- **A format change.** V1.5b needs a decoder that knows ARXQ (or a v1
  revision). Frozen v1 readers cannot use it. ARXQ itself is a research
  container: trusted local inputs only.
- **Decode cost is per member.** The extended transfer copies more model
  state between members. That costs 3–10% latency, and up to 19% peak heap
  at P = 1. A production version could share read-only tables instead of
  copying them; that is not tried here.
- **Planner unchanged.** Plans are V1.5a's, costed with v1-family warm
  statistics. A cost pass with extended families might move copy decisions
  slightly; it is not measured.
- **Snapshot memory is an estimate** (`EstimateModelBytes`). The heap
  figures are measured.
- **Tuned on the original ten.** Choices were made without Wicked, on
  those packs; the held-out packs agree (QF2 −9.59% vs S2, no regressions).
- **One machine, one quiet run.** Reference figures for V2 and warm5
  decode come from the V1.5a session.

## Reproduce

Run from the repository root. This needs `build/v15a/lists` (from
`scripts/bench/arxp_v15a.sh build`), the main checkout's corpus and review
evidence (`ARIXV_DATA`, `ARIXV_REVIEW`), and V1.5a's `final.csv` and
`decode.csv` for the reference columns.

```bash
scripts/bench/arxp_v15b.sh build    # build/rel: arixv_arxp_v15b{,_mem}, CLI
scripts/bench/arxp_v15b.sh sweep    # families / ages / selectors (bytes)
scripts/bench/arxp_v15b.sh final    # QS2 and QF2 settings, --det, build/v15b/out
scripts/bench/arxp_v15b.sh bake     # pinned single-core encode timings
scripts/bench/arxp_v15b.sh decode   # latency (16 threads) + peak heap
scripts/bench/arxp_v15b.sh report   # build/v15b/report.md
python3 scripts/bench/arxp_v15b_sweep_summary.py build/v15b/sweep-main.csv
```

Variant keys for `arixv_arxp_v15b run`:

- V1.5a's `order`, `coding`, `hubs`, `cost`, `bias`, `pref` and `pmax`;
- `bf`: within-block families;
- `sf`: snapshot families;
- `age`: 0 carry, 1 reset, 2 mid;
- `sel`: 0 hub, 1 by bytes, 2 hub or none, 3 first.

QF2 is the smaller of

```
C1:  order=1,coding=1,hubs=1,cost=1,bias=4000,pref=512,pmax=32,bf=255,sf=255,sel=3
C1h0: the same with hubs=0
```

At P = 1 it uses C1 only.
