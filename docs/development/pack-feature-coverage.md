# ARXP v2 format-feature coverage

Line and branch coverage say which code ran. They cannot say which
*combinations of layout choices* a round trip exercised. The stage-1
publish bug ([next steps](pack-algorithm-next-steps.md)) needed a stage-1
delta member used as a stage-2 base. Every line on that path already ran
for other layouts, so coverage was complete while the layout itself was
never tested. Feature coverage counts those combinations instead.

## Features

`src/pack_features.h` lists them. The v2 decoder records each one it
reaches, in builds with `ARIXV_PACK_FEATURES=1` only; elsewhere the hooks
compile to nothing.

| Group | Cells |
|---|---|
| `member.stage{1,2}.<kind>` | a member of each kind (empty, dup, delta, arx2, stored) in each stage |
| `base.{in-block,shared}.<kind>` | a delta base of each kind, from the same block or from stage 1 |
| `dup-source.{in-block,shared}.<kind>` | likewise for the source of a duplicate |
| `base.*.positions-not-scan` | a base whose ID positions (§6.2) differ from a full scan |
| `base.*.positions-decide-output` | a remapped copy from such a base where the two position lists disagree on a word the remap changes |
| `residual`, `delta.*` | command-stream choices: several bases, a repeated base, slot switches, explicit header, bound delta, remap with runs or overrides, no remap, literal spans, copy after copy, source offsets, patches, repeated patch deltas |

The `positions-decide-output` cells mark the layouts where the rule that
derives ID positions decides the bytes. They are the only layouts that
tell two candidate rules apart, so a test of the rule must reach them.

## The gate

`pack_feature_gate` (CTest) runs the whole `pack_test` suite against
`arixv_internal_features`. Each round trip takes the features before
decoding and again after both decode paths reproduced the inputs, so a
feature counts only when its pack round-tripped. At the end, every feature
must have been covered, except:
- **impossible** ones, which the format rules out (an empty member as a
  base, a base inside a stored block, ...);
- **not produced** ones: valid layouts our encoder never emits. Only the
  hostile-decode fuzzer reaches them.

Both lists live in `tests/pack_test.cpp`, each entry with its reason. A
listed feature that does round-trip fails the gate too, so the lists stay
accurate. The not-produced list is the set of known blind spots of
round-trip testing: the decoder handles those layouts, but no test checks
its output against an expected result.

When you add a choice to the format (a "may" in the spec), add a feature
for it, and either cover it in `pack_test` or list it with a reason.

Current state: 36 of 49 features round-trip. Six are impossible. Seven are
valid but never produced by our encoder:
- an empty or duplicate member in stage 1;
- a duplicate as a base, in the same block or from stage 1;
- a duplicate of a duplicate, in the same block or from stage 1;
- one member in two base slots.

A test entry point that takes the layout from its input instead of the
planner would cover these seven.

Before the stage-1 fix, the gate failed on `member.stage1.delta`,
`base.shared.delta` and `base.shared.positions-not-scan`. That flagged
the untested layout before any test or fuzzer reached it.

## Reference checks of ID positions

Feature coverage says a layout round-tripped. The reference checks say
that every member's ID positions and `max_id` (§6.2) were the ones the
rule gives, including where the output bytes do not depend on them yet.
They recompute each list independently and compare
(`bulk::check` in `src/pack_bulk.h`):
- **Delta members**, when decoded and when the encoder plans them: from
  the coding history. Each literal span is a range scan by the operand
  walk alone (no fixed-word-count fast path); each copy span inherits its
  base's positions in the copied range, kept when the final word, after
  remap and patches, is below `2^18`. Never a full scan.
- **Other members** (ARX2, duplicates, stored): the scan of their bytes,
  when they are scanned and once more when an in-block delta first copies
  from them. An in-block base must use its own cached positions, so a
  duplicate never takes its source's.
- **Stage-1 publication:** a delta member publishes the positions it was
  decoded with, the others their scan, and the slice entry reads back
  as exactly those and passes stage 2's descriptor check.

They run where `ARIXV_PACK_CHECKS_ON` is 1: by default unless `NDEBUG`
(the `asan` preset, Debug builds), and always in `pack_feature_gate` and
the libFuzzer library, which set `ARIXV_PACK_CHECKS=1`. A failure prints
`ARXP check failed: ...` and aborts. Release builds compile the hooks to
nothing.

Hostile input must never make a check fail:
- Stage 2 reads stage-1 members from caller scratch, which may hold
  anything. A check that finds a base's positions out of order or past its
  body, or sharing memory with the member's output, skips instead of
  failing. It may skip only when that base is a stage-1 member, or an
  in-block delta member derived from one.
- A check reads only memory that the decoder itself read or just wrote:
  rescans of an in-block base are skipped when the block's outputs
  overlap, and stage 1 reads back only the descriptor and positions it
  just wrote.

`pack_test` checks the verify functions on hand-made histories,
`TestDupOfDeltaBase` covers a duplicate of a delta member used as a base,
and `TestTamperedScratch` runs stage 2 against corrupted stage-1 slices.
The pack fuzz harnesses also run stage 2 once more per input against
scratch with a few bytes changed.

## Fuzzing

The libFuzzer pack harnesses (`fuzz_pack_rt_lf`, `fuzz_pack_dec_lf`) link
the fuzz library, which sets `ARIXV_PACK_FEATURES=1`. After each input
that decoded (round-trip: reproduced its modules), they copy the features
into libFuzzer's extra counters, so an input that reaches a new
combination is kept even when it adds no new edges. The round-trip harness
also takes the v2 stage-1 chain option (`EncodeParams::stage1_chains`)
from the input length, so it can build stage-1 delta members.

An option alone is not enough. With only four-module seeds, `pack-rt` ran
10 minutes on 32 jobs on the unfixed code without finding the bug: a
four-module input has at most one stage-1 module, so there is nothing to
chain, and the fuzzer has to grow inputs first. `scripts/fuzz/smoke.sh`
therefore adds 12-module seeds, and with them the same harness failed in
about a minute. When a feature stays uncovered, check whether the inputs
can reach it at all before blaming the fuzzer's luck.
