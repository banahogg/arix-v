# ARXP v2: measurements and next steps

This note follows [the experiment overview](pack-algorithm-experiments.md). It measures where provisional ARXP v2 (`e3f372e`) spends bytes and decode time, tests candidate follow-ups with cheap oracles, and sets out a plan. It also records a v2 correctness bug found along the way, and rules for keeping that class of bug out.

## Summary

- **Correctness first.** A stage-1 block holding several v2 delta members is legal, but the encoder at `e3f372e` never emits one. When one is decoded, stage-2 modules come out wrong while every call returns OK. [Fixed](#fix-as-implemented), with a feature-coverage gate that would have flagged the untested layout.
- **Bytes.** Commands are 36–51% of a single-block v2 pack in nine of ten packs (Lumos 18%), and the largest component in five. ID remap tables and patches together are 21–37% (Lumos 13%), and 84–99% of patched words are ID operands.
- **Decode time.** The ARX2-coded parts (roots and the shared residual) are 51–60% of decode instructions. On Wicked the residual is 6% of output words but 38% of instructions.
- **Parallel layouts.** Almost all of the `P = 16` size penalty is extra ARX2 roots: a stage-1 block has no copy sources, so every hub is a cold ARX2 stream. Coding the hubs as delta chains, which today's format already allows, cut Wicked from 639,247 to 558,548 bytes at 18.6 ms instead of 15.1 ms on 16 workers.
- **Small or negative.** Command dedup across members, ID maps learned from definitions, bounded dependency depth and more single-module hubs all measured small or worse. Warm roots and in-context literal coding give 1–10% on some packs.

## Stage-1 publish mismatch

**Symptom.** Encode a v2 pack whose stage-1 blocks hold delta members. Every stage-1 module decodes correctly, but some stage-2 modules decode to wrong bytes with `ARIXV_STATUS_OK`, on both the two-stage path and `arixv_pack_decode`:

| Pack (`P = 16`, hubs ×2 in 4 chains) | Wrong stage-2 modules |
|---|---:|
| 0 A.D. | 32 of 339 |
| Wicked | 179 of 398 |
| Xenia | 1 of 92 |

**Cause.** §6.2 says stage-1 members are published with "the scan of their bytes", and the encoder plans stage 2 against full scans (`views[s] = {&sm, &sm.ids, sm.max_id}` in `EncodeBlock`). The decoder publishes something else:
- `DecodeBlock` marks a delta member `scanned` with its inherited positions (`self.scanned = true`, `src/pack_bulk.cpp`);
- `EnsureScanned` returns early when `scanned` is set;
- so `BulkStage1` and `BulkDecodeAll` (`src/arixv_pack.cpp`) publish inherited positions for stage-1 delta members.

Stage 2 then remaps at different positions than the encoder planned. Forcing a full scan at publish makes every case above round-trip.

**Why nothing caught it.**
- The encoder puts one module in each stage-1 block. That module has nothing to copy from, so it is never a delta, and no round-trip test can produce the failing state.
- `fuzz_pack_cov.cpp` (`pack-rt`) varies encoder options: parallelism, budget, block cap, flags, coding order and version. The layout inside those options is still the encoder's choice.
- `pack-dec` checks for crashes and compares single-call with two-stage output. Both paths share `EnsureScanned`, so they agree on the wrong bytes.
- Line and branch coverage would have looked complete. The early return in `EnsureScanned` is taken on the normal path (`src/pack_bulk.cpp:381`, a base that is an earlier delta member of the same block). The untested thing is a combination of states, not a line.

**Fix.** Either rule is deterministic; encoder, decoder and spec just have to agree.

| Option | Decode cost | Change |
|---|---|---|
| Inherited positions for stage-1 delta members (recommended) | None | Spec §6.2 and the encoder's stage-2 views |
| Full scan at publish | Rescans every stage-1 delta member | Decoder only |

Inheritance exists because, before it, rescanning every base cost ~3.6 ms of 0 A.D.'s 6.5 ms decode ([bulk-pack.md](bulk-pack.md)), so the first option matches the design intent. v2 is provisional, so the spec can change. The timings below use the second option as a stopgap, which makes their stage-1 numbers slightly pessimistic.

The spec contradicted itself. "ARX2, duplicate, stored and stage-1 members: the scan of their bytes" and "Delta members: derived while decoding, not rescanned" both covered a stage-1 delta member. The encoder followed the first bullet and the decoder the second.

### Fix as implemented

- **Spec (§6.2, §6.6).** A member's ID positions depend only on how it was coded, in either stage. Stage 1 publishes a delta member's derived positions, and scans the others. The decoder already did this, so decoding of existing packs is unchanged.
- **One definition.** `bulk::PublishStage1` (`src/pack_bulk.cpp`) is the rule. `BulkStage1`, `BulkDecodeAll` and the encoder all call it.
- **Closed-loop encoder.** After coding a stage-1 block, the v2 encoder decodes it with `bulk::DecodeBlock`, checks that it reproduces its modules, and publishes each member with `PublishStage1`. Stage-2 planning uses those published positions. A mismatch fails the encode instead of producing a corrupt pack.
- **Encoder option.** `EncodeParams::stage1_chains` (internal, off by default) codes the stage-1 modules as delta chains cut into about `n` blocks within the stage-1 size limit. It makes the failing layout reachable for tests and fuzzing, and is the starting point for the Phase 1 layout work.
- **Tests.**
  - `TestStage1Chains` in `pack_test` is a directed test. Its inputs make a stage-1 delta member's positions differ from its full scan: debug-info `OpExtInst` operands in a literal span, which a range scan cannot see. Stage-2 members then copy from that member with a renumbering remap.
  - Golden vector `13_bulk_stage1_chains.arxp` pins the rule: `golden_test`, which also runs in decoder-only builds, decodes it.
  - The [feature-coverage gate](pack-feature-coverage.md).

**Confirmations.**

| Check | Before the fix | After |
|---|---|---|
| Feature gate, chain option not yet used anywhere | fails; `member.stage1.delta`, `base.shared.delta` and `base.shared.positions-not-scan` never round-tripped (plus 9 others) | passes once the chain option and tests exist (36 of 49 features covered; 13 listed as impossible or not produced) |
| `pack_test` `TestBulk` sweep with the chain option | fails: wrong bytes, status OK | passes |
| `TestStage1Chains` alone (sweep disabled) | fails: wrong bytes, status OK | passes |
| `pack_test` random fuzz (chain option added, 5,000 iterations) | passes: it picks at most 7 modules, so there is one stage-1 module and nothing to chain. The gate showed it never reached the layout | passes |
| libFuzzer `pack-rt`, chain option, smoke seeds (4 modules each), 32 jobs | no crash in 600 s | — |
| same with 12-module seeds (now in `smoke.sh`) | "round trip changed the modules (status=ok)" after about 60 s | the crash input passes |
| Rescan-at-publish decoder with the closed-loop encoder | — | round trips pass, but `golden_test` rejects vector 13, so the golden is what pins the rule |

Two lessons. A fuzzer option that can produce a layout is no evidence that the fuzzer reaches it; only the feature counters show that. And once the encoder plans against decoder output, round trips cannot detect a decoder that departs from the spec; only a golden vector or an independent decoder can.

**The other rule, measured.** The closed loop makes the rule a one-line decoder change, so both were measured. This used `P = 16` with the chain option, single-thread `-O3`, and `taskset` on one core. "Critical" is the slowest stage-1 block plus the slowest stage-2 block, roughly the latency with 16 or more workers.

| Pack, chains | Inherited (adopted): bytes, critical | Rescan at publish: bytes, critical |
|---|---|---|
| 0 A.D., 1 | 45,193, 1.41 ms | 45,064, 1.55 ms |
| 0 A.D., 4 | 47,851, 1.35 ms | 47,753, 1.42 ms |
| Wicked, 1 | 590,211, 13.7 ms | 573,244, 13.7 ms |
| Wicked, 4 | 626,787, 14.1 ms | 610,232, 14.0 ms |
| Xenia, 1 and 4 | 110,087 and 110,059 | same |

- **Bytes.** Rescanning saves 2.6–2.9% on Wicked: stage 2 remaps words that inherited positions miss, instead of patching them.
- **Latency.** On Wicked the rescan cost in stage 1 (+1.0–1.2 ms) is offset by faster stage-2 blocks (fewer patches). On 0 A.D. it adds 5–10%.

**Cost of the fix.** With the default layout (no chains) every pack is byte-identical to the build before the fix. Decode time is unchanged: Wicked, `P = 16`, one core, 81.1–81.4 ms on both builds, interleaved 3×9 runs. Encode is about 3% slower (Wicked 884 → 910 ms, 0 A.D. 79.6 → 81.1 ms), from decoding stage 1 inside the encoder.

We kept inherited positions: no decode cost, and an unchanged decoder. Revisit this with the Phase 1 layout work, which decides how much stage 1 matters. A range scan that knows the member's imports might recover most of the gap without a rescan, for bases in the same block too, but that would be a format change.

## Preventing this class of bug

The bug is drift between two implementations of one rule, in a state that only the decoder could reach. Code coverage on the round-trip fuzzer would not have found it. These rules would have. Rules 1 and 3 are now implemented for stage-1 publication ([fix](#fix-as-implemented)); rules 2, 4 and 5 are not.

1. **The encoder plans against decoder state.** Every value a later decision depends on (ID positions, `max_id`, member views, model state) comes from one function both sides call. Alternatively, the encoder decodes its own output and uses the result. For stage-2 planning, that means decoding the stage-1 blocks and planning against their published records, which costs one decode of stage 1 during encode. Video coders follow the same rule: the encoder predicts from reconstructed frames, never from the source, or the two sides drift. The encoder's in-block `inherited[k]` derives delta members' positions with the decoder's functions (`ScanRange` for literal spans, `InheritIds` for copy spans).
2. **Round-trip tests drive the format's free choices.** Add a test-only entry point that takes the layout from fuzz bytes:
   - each module's stage and block;
   - the coding order;
   - each member's kind (duplicate, delta, ARX2, stored) where legal;
   - each delta member's bases and span cuts.

   It encodes exactly that layout and must round-trip. The production planner then becomes one policy over a space the tests cover. The rule: every "may" in the spec is a fuzzer choice.
3. **Measure coverage of format features, not lines.** In fuzz and test builds, count combinations such as:
   - member kind × stage × "used as a base by a later stage or block";
   - base kind (stage-1 delta, stage-1 ARX2, stored, duplicate) × remap, patches and residual.

   Feed the counters to libFuzzer as extra counters (the `__libfuzzer_extra_counters` section) so new combinations count as progress. Add a CI gate over a manifest of required combinations: each must be reached by a passing round-trip (goldens, `pack_test`, or replay of the fuzz corpus). `pack_test`'s `bulk_seen` already counts member kinds in the goldens; extend it to the cross terms. A combination that no round-trip has exercised counts as a failing test.
4. **Assert cached state against the spec rule.** The scan fast path is already checked against the operand walk (`pack_test --scan-list`). Do the same for every cached or lazily derived value in fuzz and debug builds. For example, at publish, compare the published positions with what §6.2 prescribes for that member. Combined with rule 2, this turns silent wrong output into an immediate failure.
5. **Use an independent implementation for differential checks.** Two decode paths that share helpers agree on shared mistakes. A small, slow decoder written from the spec (no caching, no fast paths) is the strongest oracle for mutated valid packs. It is the lowest priority of the five.

Run the layout fuzzer against v1 once as well. v1 is locked, so any mismatch found there would have to be resolved in favor of the shipped decoder, with a spec amendment.

## Where v2 spends bytes

Single-block packs (`--bulk-only`, `P = 1`). Command components are exact per-field entropies, which sum to the real command bytes within 2 bytes.

| Pack | v2 bytes | Header | Remap tables | Spans | Patches | Member kinds etc. | Residual | ARX2 roots (count) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 0 A.D. | 31,384 | 1,592 | 7,189 | 5,454 | 2,587 | 785 | 4,921 | 8,853 (8) |
| Angle | 17,295 | 641 | 2,791 | 1,507 | 1,709 | 226 | 2,235 | 8,183 (11) |
| Quake3e | 8,433 | 317 | 878 | 1,156 | 920 | 152 | 1,222 | 3,786 (5) |
| Sascha slang | 66,050 | 1,631 | 12,296 | 7,983 | 7,421 | 1,111 | 19,139 | 16,466 (19) |
| Sascha HLSL | 62,815 | 1,436 | 9,841 | 7,065 | 6,932 | 1,022 | 13,806 | 22,710 (32) |
| Sascha GLSL | 70,019 | 1,645 | 9,036 | 7,739 | 6,584 | 1,878 | 14,143 | 28,990 (36) |
| Lumos | 85,665 | 364 | 5,739 | 3,795 | 5,453 | 237 | 14,755 | 55,320 (31) |
| Skia | 69,547 | 1,655 | 9,568 | 7,175 | 9,204 | 926 | 19,677 | 21,337 (35) |
| Xenia | 59,078 | 404 | 3,372 | 3,600 | 18,150 | 211 | 6,949 | 26,388 (5) |
| Wicked | 483,185 | 2,141 | 86,883 | 39,791 | 92,066 | 2,337 | 189,583 | 70,383 (25) |

- **Patches are ID mismatches.** ID operands account for 84% of patched words on 0 A.D., 97% on Wicked and Skia, and 99% on Xenia. These counts include plans the planner later rejected.
- **The residual codes poorly.** It costs 5.05 bits per word on 0 A.D. and 4.94 on Wicked, against 3.52 and 3.56 for the same packs as standalone ARX2. It is coded without the context of the copied instructions around it.
- **Xenia's IDs are unusual.** Its bound is ~25,000 for a few hundred instructions, and the same scattered IDs appear at the same positions across modules. That makes its ARX2 roots expensive (45% of the pack) while copies still work. This is specific to that pack.
- **General compressors give no useful bound.** xz `-9e` on the concatenated modules gives 174,764 B for 0 A.D. (v2: 31,384), 47,376 for Xenia, 101,236 for Skia, 175,640 for Lumos and 2,579,068 for Wicked.

## Where v2 spends decode time

Callgrind instruction shares for single-block decode (`arixv_pack_decode`, `-O2 -g`, no LTO). Command decoding is `DecGamma`/`DecFull` inclusive.

| Pack | ARX2 roots | ARX2 residual | Commands | ID scans | Copy, remap, other |
|---|---:|---:|---:|---:|---:|
| 0 A.D. | 51% (combined) | | ~13% | 7% | ~29% |
| Wicked | 17% | 38% | ~11% | 6% | ~27% |
| Xenia | 50% | 11% | ~15% | 5% | ~20% |

Even with ARX2 decoding costing nothing, single-core decode could gain at most ~2–2.5×. A cost model fitted to these profiles predicts single-core decode within about 30% of the times in [bulk-pack.md](bulk-pack.md): ARX2 roots 14.3 ns per raw byte, residual 81 ns per word, copies 1.5 ns per byte.

## Ideas tested

### Delta-coded stage-1 hubs (encoder-only, measured)

Today stage 1 holds at most `P/2` hubs, one per block. A one-module stage-1 block has no copy sources, so every hub is a cold ARX2 root, and the parallel penalty is almost entirely those roots. Wicked's roots grow from 70,383 B at `P = 1` to 202,073 B at `P = 16`. The same holds for Xenia (26,388 → 81,064 B) and 0 A.D. (8,853 → 23,034 B).

Allowing more one-module hubs makes it worse. With twice the hubs, Wicked grows to 733,783 B. Coding the hubs as v2 delta chains inside multi-module stage-1 blocks reverses that. This layout is already legal, so it only needs encoder changes once the mismatch above is fixed.

Measured on the public two-stage API: `arixv_pack_api_bench`, `--bulk-only --parallelism 16`, physical cores 0–15, 9 runs, every pack verified byte-exact. These use the full-scan-at-publish stopgap.

| Pack | Stage-1 layout | Bytes | 1 worker | 16 workers |
|---|---|---:|---:|---:|
| 0 A.D. | today: 8 one-module hubs | 50,852 | 6.94 ms | 1.49 ms |
| 0 A.D. | ≤16 hubs, 4 chains | 45,140 | 6.46 ms | 1.92 ms |
| 0 A.D. | ≤16 hubs, 2 chains | 41,826 | 5.96 ms | 2.08 ms |
| 0 A.D. | ≤32 hubs, 1 chain | 33,757 | 5.11 ms | 2.39 ms |
| Wicked | today | 639,247 | 80.40 ms | 15.06 ms |
| Wicked | ≤16 hubs, 4 chains | 558,548 | 76.57 ms | 18.56 ms |
| Wicked | ≤16 hubs, 2 chains | 528,589 | 71.22 ms | 23.31 ms |
| Wicked | ≤32 hubs, 1 chain | 489,039 | 73.60 ms | 41.89 ms |
| Xenia | today | 114,494 | 11.70 ms | 2.09 ms |
| Xenia | ≤16 hubs, 4 chains | 94,807 | 7.69 ms | 2.27 ms |
| Xenia | ≤16 hubs, 2 chains | 91,777 | 7.33 ms | 2.76 ms |

Hub counts are the encoder's cap (`k·P/2`). The existing support and size filters may keep fewer.

For comparison, today's `P = 8` Wicked pack is 578,907 B at about 20 ms on 16 workers ([bulk-pack.md](bulk-pack.md), Release + LTO). The 4-chain layout beats it on both axes. A single chain reaches near `P = 1` sizes (Wicked 489,039 against 483,185; 0 A.D. 33,757 against 31,384), but the chain then decodes serially and stage 1 dominates latency. That points to a third stage (see the plan below). Skia barely moves (74,409 → 73,836 B with its hubs in one chain), because its parallel penalty is small.

### Roots coded as one warm v1 block

This oracle codes the same root modules as one v1 block, carrying statistics between modules and allowing copies.

| Pack | ARX2 roots | As v1 block | Change in total pack |
|---|---:|---:|---:|
| 0 A.D. | 8,853 | 8,400 | −1.4% |
| Angle | 8,183 | 7,502 | −3.9% |
| Quake3e | 3,786 | 3,320 | −5.5% |
| Sascha slang | 16,466 | 14,899 | −2.4% |
| Sascha HLSL | 22,710 | 19,049 | −5.8% |
| Sascha GLSL | 28,990 | 25,061 | −5.6% |
| Lumos | 55,320 | 49,312 | −7.0% |
| Skia | 21,337 | 17,411 | −5.6% |
| Xenia | 26,388 | 20,333 | −10.2% |
| Wicked | 70,383 | 66,984 | −0.7% |

This would put v2 ahead of v1 on Lumos, but not on Xenia (still +17%), Skia (+10%) or the Sascha GLSL and HLSL packs.

### Literal instructions coded in context

This oracle costs each delta member's literal instructions inside a standalone ARX2 encode of their own module (`EncodeModuleInstCosts`), and compares the total with the shared residual. The in-context side has no statistics carried across members, which the shared residual does have.

| Pack | Residual | In context | Change in total pack |
|---|---:|---:|---:|
| 0 A.D. | 4,921 | 4,032 | −2.8% |
| Angle | 2,235 | 1,634 | −3.5% |
| Quake3e | 1,222 | 1,167 | −0.7% |
| Sascha slang | 19,139 | 21,477 | +3.5% |
| Sascha HLSL | 13,806 | 13,949 | +0.2% |
| Sascha GLSL | 14,143 | 15,692 | +2.2% |
| Lumos | 14,755 | 12,875 | −2.2% |
| Skia | 19,677 | 15,436 | −6.1% |
| Xenia | 6,949 | 5,742 | −2.0% |
| Wicked | 189,583 | 154,247 | −7.3% |

Replaying the tracker over copied instructions would give v1-like decode speed. This is only worth building as a model that reads context from output already written.

### ID map learned from definitions

Instead of one fixed remap table per base, this oracle learns `map[base_id]` from each definition copied so far, and falls back to the table. It counts ID positions in copies that neither scheme predicts.

| Pack | Mismatches today | With learned map |
|---|---:|---:|
| 0 A.D. | 689 | 557 |
| Sascha GLSL | 3,875 | 3,255 |
| Lumos | 3,646 | 3,321 |
| Skia | 7,063 | 5,208 |
| Xenia | 11,484 | 7,748 |
| Wicked | 93,584 | 48,536 |

Each definition then needs a predictor choice (Wicked has 535,437 of them), which eats most of the gain: an estimated 3–6% of the pack. Most remaining mismatches are real dataflow differences between variants, not renaming.

### Command redundancy across members

xz `-9e` over plain-varint dumps of every delta member's commands, against v2's range-coded commands:

| Pack | v2 commands | xz on raw records |
|---|---:|---:|
| 0 A.D. | 16,016 | 17,812 |
| Sascha GLSL | 25,238 | 27,620 |
| Lumos | 15,224 | 16,704 |
| Skia | 26,875 | 29,356 |
| Xenia | 25,334 | 22,820 |
| Wicked | 221,075 | 207,032 |

Sibling members do not repeat each other's commands enough for a second-level copy scheme to pay.

### Bounded dependency depth

Today's single-block plans are long chains: maximum depth 115 on 0 A.D., 52 on Xenia, 63 on Skia, 69 on Sascha GLSL and 178 on Wicked. Decoding one Wicked member needs on average 65% of the pack's bytes, and even unlimited workers would leave a modelled critical path of 45 ms. Excluding deep members as bases, to make a dependency-graph schedule viable:

| Pack | Depth limit | Bytes | Modelled critical path |
|---|---|---:|---:|
| 0 A.D. | none | 31,384 | 1.3 ms |
| 0 A.D. | 16 | 48,491 | 0.9 ms |
| 0 A.D. | 4 | 61,165 | 0.9 ms |
| Wicked | none | 483,185 | 45.2 ms |
| Wicked | 16 | 846,690 | 14.0 ms |
| Wicked | 4 | 964,036 | 9.4 ms |

This is worse than today's two-stage `P = 16` layout (Wicked 639,247 B at 15.1 ms measured). Variants are most similar to their neighbors, so parallelism has to come from cutting chains, not from shallow trees.

## Not yet tested

- **A third stage.** Roots, then hubs decoded in parallel as deltas of those roots, then everything else. The single-chain sizes above show its ceiling. It needs a format and API change: an additive `stage(n)` beside `stage1`/`stage2`, and `N` stages of scratch.
- **Time-weighted planning.** Let the planner turn residual into copy plus patches when that saves decode time. The planner currently ends a copy at more than one literal difference per instruction.
- **Update packs.** Code a new release's pack against the previous one, supplied by the caller. Two-version corpora are easy to get: Wicked comes from release zips, Xenia from git paths and 0 A.D. from release tarballs.
- **Smaller command refinements.** Code patch values as ranks among candidate IDs instead of additive deltas (they cost 3.2–8.9 bits each today). Predict a slot's remap table from its base's own remap (Wicked has 1,806 tables for 365 delta members).

## Plan

**Phase 0: correctness, before any layout work.**
- Done: inherited positions for stage-1 delta members in §6.2, with the encoder planning against the decoder's published state (rule 1); feature counters with a CI gate (rule 3); a golden vector with a multi-module stage-1 v2 block; a directed test; 12-module seeds for `pack-rt`; the encoder's in-block `inherited[k]` on the decoder's `InheritIds`.
- Open: the layout-from-bytes harness (rule 2), which would cover the seven layouts on the gate's not-produced list; spec assertions on cached state (rule 4); the layout fuzzer once against v1.

**Phase 1: encoder only, format unchanged.**
- A layout optimizer that chooses hub count and chain cuts against a latency target, using the cost model above.
- Time-weighted planning.
- Benchmark all ten packs at `P = 1, 8, 16` on 1, 4, 8 and 16 workers.
- Gate: new points beat today's `P = 8` and `P = 16` points on size and latency for Wicked and 0 A.D., with no regression elsewhere.

**Phase 2: v2 format changes, only if gated, before v2 freezes.**
- A third stage, if Phase 1 leaves Wicked-class packs more than ~10% above their `P = 1` size at `P = 16` latency.
- Warm roots, if they save at least 3% on the packs where auto still chooses v1.
- Remap-table and patch refinements only if they come almost free.

**Phase 3: research.**
- A context model for literal instructions that reads already-written output. Gate: at least 15% off the residual without slowing v2 decode by more than 1.3×.
- Build a two-release corpus and prototype update packs.

## Method and reproduction

- Every probe ran on an instrumented copy of `e3f372e`'s sources; neither worktree was modified. The patch, the probes and build instructions are in the main checkout's ignored `build/algorithm-review/experiments/v2-analysis/` (not checked in).
- Timed runs used `-O3` without LTO, the exclusive perf lock (`flock /tmp/arixv-neon-experiments-perf.lock`) and `taskset -c 0-15` on the Ryzen 9 5950X. Today's `P = 16` layout reproduced the [bulk-pack.md](bulk-pack.md) times closely (0 A.D. 1.49 against 1.40 ms; Wicked 15.06 against 15.8 ms).
- Profiles came from callgrind, because `perf_event_paranoid` is 4 on this host.
- Latencies marked "modelled" come from the cost model above and are not measurements.
