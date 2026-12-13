# ARXP v2 decision traces (research)

`tools/research/arxp_trace.{h,cpp}` is a research-only library for entropy and
prediction experiments on ARXP v2 packs. A trace captures the encoder's final
decisions once. Experiments then replay it many times without rerunning
similarity search, layout planning or delta planning. The library also
includes a CLI (`arixv_arxp_trace`), tests (`arxp_trace_test`,
`arxp_trace_oracle_test`) and an example summary script
(`scripts/bench/arxp_trace_summary.py`).

Nothing here touches the codec. The library makes no change to sources under
`src/` or `include/`, so pack bytes, the format, the public API, the decoder
and normal-build performance are unchanged. It builds only with
`ARIXV_BUILD_RESEARCH_PACK=ON`, like the other research probes.

## Design

**The trace is read from the emitted pack.** The library does not
instrument the encoder. An independent, cost-annotating reader parses the
final v2 bitstream (`format-arxp.md` §2, §6). It uses only the public API and
the normative scan helpers of `src/pack_bulk.h` (`ScanIdsImpl` without the
fast path, `ScanRange`, `InheritIds`). This has several consequences:

- **Only final decisions appear.** The trace contains no discarded candidate
  layouts from the bounded planner, no trial encodes from two-pass stage-2
  cuts, no rejected delta plans and no coding of blocks that were later
  stored. By construction, it holds exactly what the decoder sees.
- **The encoder needs no changes.** `pack_bulk_encode.cpp` is untouched, so
  concurrent planner work (for example, time-weighted delta planning) does
  not conflict with this library. A trace of a new encoder's output works
  unchanged as long as the format stays the same.
- **The reader is checked against production.** `ParsePack` reconstructs
  every module and compares it with `arixv_pack_decode`. This check found a
  bug in the reader itself during development: stage-1 blocks after the
  first were given a shared view. The production comparison failed on ANGLE
  and Sascha GLSL at P=8, and a synthetic test case now covers that layout.

**Exact model costs.** Each command symbol is stored with its cost:
-log2 of the probability the adaptive model assigned to the coded bit, before
the update. Direct bits count as 1. The per-symbol cost is the
`kModelBits` label. Summed over a block, it falls short of the
range-coded command bytes only by the flush and rounding: 4–7 bytes per pack
for the ten corpus packs at P=8.

**Records are rebuilt on load.** An `.arxt` file stores the following:

- metadata (JSON): source, encoder options and input paths;
- the pack bytes;
- optional oracle data.

`Deserialize` reparses the pack, so the records cannot drift from the bytes.
Loading and running every experiment on Wicked (P=1, 21.7 MB of modules)
takes 0.4 s and 120 MB.

## Usage

```bash
cmake -S . -B build/research -DCMAKE_BUILD_TYPE=RelWithDebInfo -DARIXV_BUILD_RESEARCH_PACK=ON
cmake --build build/research -j --target arixv_arxp_trace arxp_trace_test arxp_trace_oracle_test
T=build/research/arixv_arxp_trace

# Capture: public arixv_pack_encode with BULK_ONLY (byte-identical to
# `arixv pack --format=v2`), or --initial-layout for the internal encoder's
# first layout without the bounded search. --oracle=standalone adds
# arixv_encode sizes; --oracle=inst also adds per-instruction costs.
$T capture -o build/traces/0ad-p8.arxt --parallelism 8 --oracle=inst -- @corpus/packs/0ad.list
$T capture -o build/traces/x.arxt --pack some.arxp          # an existing v2 pack

$T report  build/traces/0ad-p8.arxt                         # accounting + reconciliation
$T replay  build/traces/0ad-p8.arxt [--exp patch-learned,fields] [--json]
$T jsonl   build/traces/0ad-p8.arxt > build/traces/0ad.jsonl  # records for Python
$T extract build/traces/0ad-p8.arxt out.arxp                # the traced pack

for P in 1 8 16; do for l in corpus/packs/*.list; do
  $T capture -o build/traces/$(basename $l .list)-p$P.arxt --parallelism $P --oracle=inst -- @$l
done; done
for t in build/traces/*.arxt; do echo "# $t"; $T replay "$t" --json; done > build/traces/replay.jsonl
python3 scripts/bench/arxp_trace_summary.py build/traces/replay.jsonl
```

The corpus lists are relative to the checkout. A worktree can symlink
`corpus/spv` and `corpus/packs` from the main checkout; Git ignores both.
`--oracle=inst` sets `ARIXV_STATS`, so the model's statistics dump appears on
stderr at exit. Keep traces under `build/` and out of commits.

## What a trace holds

Except for `Oracle`, everything below is available to the decoder once the
corresponding item has been decoded. The records themselves are offline data
with full lookahead; predictors never see them directly (see
[Replay](#replay)).

| Record | Fields |
|---|---|
| `Block` | stage, stored, shared members visible (`ns`), raw bytes; framing: payload, command-length varint, command stream, residual stream and ARX2 stream bytes; residual words and bound; per-field model bits |
| `Member` | module index, block, coding position, global index `g`, size, kind (empty, dup, delta, arx2, stored), dup source, ARX2 stream bytes, command model bits; for delta members: bases, spans, header and bound choices, copied and literal words, patches; for every structural member: the ID positions it has as a copy base (§6.2: derived for delta members, otherwise scanned), `max_id` and instruction starts |
| `Base` | base member, `g`, shared (stage-1) or in-block, remap table (runs and overrides) and its bits, map size |
| `Span` | copy or literal; slot, source, destination `at`, length, source-was-expected; the base ID positions `[ib, ie)` it inherits; residual offset for literals; model bits |
| `Patch` | offset, base word, remapped word (the copy's prediction), actual word, delta, same-delta flag, at a base ID position (`at_id`), at a target ID operand (`target_id`, known only after the member is decoded), position bits, value bits |
| `Symbol` | every coded command value in stream order: field, value as coded, member, model bits |
| `residuals` | each block's residual words (literal spans in coding order) |
| `Oracle` (optional) | standalone `arixv_encode` size of each module; per-instruction encoder bits of each structural module and of each block's synthetic residual module, with a count of the streams whose payload these encodes reproduce byte for byte |

Context-split models are separate fields (`span_is_copy_after_literal` and
`_after_copy`, `span_len_literal` and `_copy`). As a result, a symbol log can
be re-encoded with no other state.

### Cost labels

Every report row carries one of these labels:

| Label | Meaning |
|---|---|
| `actual` | Bytes counted in the pack. |
| `model` | The exact symbol cost under the real model (sums of `Symbol::bits`, or encoder bits for streams that `EncodeModuleInstCosts` reproduced). |
| `estimate` | A hypothetical causal model replayed on the trace. |
| `oracle` | Uses information a decoder would not have, such as whole-pack statistics or costs measured in a context the decoder does not reproduce. |
| `count` | A plain count. |

### Accounting and reconciliation

The `accounting` experiment checks this identity:

```text
pack = container_header + stored_payloads
     + Σ coded blocks (cmd_length_varint + cmd_stream + residual_stream + arx2_streams)
```

`Reconcile` re-encodes every block's symbol log with fresh models and a real
`RangeEncoder`. The resulting bytes must equal the pack's command stream, and
each symbol's cost must repeat exactly. This holds for all 30 captured corpus
traces and for every test case. A mutated pack can decode to the same symbols
while its command bytes differ in the range coder's slack: 12 of 749 accepted
mutations in the test. For such packs, only the accounting and the costs are
required to hold.

## Replay

- **`ForEachIdSite(trace, f)`** visits every inherited ID position of every
  copy span in decode order. For each position, it reports the base
  instruction's opcode and word index, the base value, the remapped value,
  the final value and the patch index (if any). It is an offline analysis
  helper with full access to the trace, not a predictor interface.
- **`PatchPredictor`** is the interface for patch-value experiments. It is
  causal by construction: no callback receives the `Trace`, a record index
  into it or oracle data, only value types that `ScorePatchValues` builds
  from decoder-available state. Block, member and base numbers are opaque
  keys. The calls, in decode order, are:
  - `BeginBlock(block)` for each coded block;
  - `BeginMember(MemberStart)` for each delta member, with the keys of its
    bases;
  - `Predict(PatchContext)` for each patch value, which returns ranked
    candidates. The context holds what the decoder has when it reads the
    value: the coded patch position, the base and remapped words, the slot's
    last delta, and the base instruction's opcode and operand word;
  - `Learn(ctx, actual)` right after `Predict`, which reveals the value;
  - `ObserveSpan(SpanObservation)` after a copy span's last patch, with the
    span's inherited ID positions as (base value, final value) pairs.

  Anything else a predictor uses has to come from what it was given and
  learned earlier. The test suite's lookahead check records every predictor
  input. It then changes, in a copy of the trace, everything the decoder has
  not seen when it reads patch k: that value and all later ones, the rest of
  its member, every later member and the oracle. The check requires every
  input up to and including `Predict(k)` to be unchanged, at three cut
  points per trace. A deliberately injected leak (the actual delta in
  `PatchContext::pdelta`, or a span observation sent before its patches)
  fails it.
- **`ScorePatchValues(trace, predictor, PatchScoreOptions)`** codes each
  patch value as an adaptive unary rank among the candidates, with fresh
  models per block. On a miss, it escapes to the baseline coding (same-delta
  flag, then zig-zag delta, with the baseline's models). It keeps two
  results apart:
  - **The coding comparison.** `baseline_bits` (`model`) is the cost of the
    replaced fields in the pack, and `replay_bits` (`estimate`) is their cost
    under the experiment's coding; `coding_saving_bytes` is the difference.
    `baseline_reproduced` is true when no candidate was offered and every
    patch's replayed cost equals its coded cost exactly. Both costs are
    summed from zero over the same bits, so the check needs no tolerance.
  - **Hypothetical format overhead.** This applies only with
    `as_format_option` (the default). It adds one mode bit per coded block
    with patches (`mode_signal_bits`) and the change in command-length
    varints (`framing_bytes`). `net_bytes` is the coding saving minus both.
    Without the option, both are zero and `net_bytes` equals the coding
    saving.

The `patch-null` experiment is baseline reconciliation. It runs the null
predictor without the format option and reports `baseline_reproduced` (1),
`coding_saving` (0) and no hypothetical rows. Proposals such as
`patch-learned` report `coding_saving`, `hypothetical.mode_signal`,
`hypothetical.framing_change` and `net_saving_if_adopted` (the first minus
the other two), in text and `--json` output alike. The tests assert these
identities, exact baseline reproduction and the absence of hypothetical rows
in the reconciliation.

To add a predictor, subclass `PatchPredictor`:

```cpp
class MyPredictor : public arixv_trace::PatchPredictor {
 public:
  const char* Name() const override { return "mine"; }
  void BeginMember(const arixv_trace::MemberStart&) override { seen_.clear(); }
  size_t Predict(const arixv_trace::PatchContext& c, uint32_t* out, size_t max) override {
    size_t n = 0;
    const auto it = seen_.find(c.base_value);  // learned from finished spans
    if (it != seen_.end() && n < max) out[n++] = it->second;
    if (n < max) out[n++] = c.mapped + c.pdelta;  // the baseline's "same delta"
    return n;
  }
  void ObserveSpan(const arixv_trace::SpanObservation& o) override {
    for (size_t i = 0; i < o.num_pairs; ++i) seen_[o.pairs[i].base_value] = o.pairs[i].final_value;
  }

 private:
  std::unordered_map<uint32_t, uint32_t> seen_;
};
// arixv_trace::ScorePatchValues(trace, predictor) -> PatchScore
```

A new entropy experiment over the other fields can walk `trace.symbols` with
its own models. The `CodeField` helpers in `arxp_trace.cpp` show how the real
models are replayed. Such experiments have full access to the trace, so they
must keep causality themselves.

### Experiments

| Name | What it reports |
|---|---|
| `accounting` | Byte identity and reconciliation; command model bits by group (block, kind, bases, header, remap, spans, patch positions, patch values); member kinds; `oracle` standalone ARX2 totals by kind. |
| `fields` | For each field: count, model bits, and the static order-0 entropy of its values (`oracle`: it ignores the cost of sending the distribution). |
| `patch-null` | Baseline reconciliation: the null predictor replays the pack's patch-value coding exactly (`baseline_reproduced`, `coding_saving` = 0, no hypothetical overhead). |
| `patch-learned` | The example predictor, described in [Findings](#findings), scored as a format option: `coding_saving`, `hypothetical.*` overhead, `net_saving_if_adopted`. |
| `id-sites` | Inherited ID positions: how many are remapped, changed or patched; patches not at base ID positions; patches at target ID operands; counts by operand word. |
| `residual-context` | The residual's instruction costs (`model` when every stream reproduced) against the same instructions' costs in a standalone encode of their own module (`oracle`), plus residual framing. Needs `--oracle=inst`. |

## Findings

Unless stated otherwise, the numbers below use the public encoder at P=8,
the library default. All values are shares of the whole pack.

**The library independently reproduces earlier measurements**
([pack-algorithm-next-steps.md](pack-algorithm-next-steps.md)). P=1 pack
sizes equal the single-block v2 table (0 A.D. 31,384 B, Wicked 483,185 B).
At P=1:

| Measurement | Earlier note | Trace |
|---|---|---|
| ID mismatches in copies (`sites_patched`): 0 A.D., Skia, Xenia, Wicked | 689, 7,063, 11,484, 93,584 | identical |
| Patched words that are ID operands (`target_id`): 0 A.D., Skia, Xenia, Wicked | 84%, 97%, 99%, 97% | 84%, 95%, 99%, 97% |
| Literal instructions coded in context, change in pack: 0 A.D., Skia, Wicked, Sascha slang | −2.8%, −6.1%, −7.3%, +3.5% | −2.80%, −6.07%, −7.29%, +3.57% |

The in-context comparison here excludes the residual streams' framing
(header, bound and flush), which any residual coding keeps. Quake3e gives
−0.52% against the earlier −0.7%.

**Where bytes go at P=8:**

| Pack | Commands | Remap | Spans | Patch positions | Patch values | Residual | ARX2 members |
|---|---:|---:|---:|---:|---:|---:|---:|
| 0 A.D. | 44.4% | 20.0% | 15.2% | 4.3% | 2.9% | 18.9% | 33.2% |
| Lumos | 9.7% | 3.3% | 2.5% | 1.3% | 2.4% | 9.4% | 80.6% |
| Skia | 33.3% | 11.0% | 9.1% | 5.7% | 6.5% | 30.1% | 34.5% |
| Wicked | 42.8% | 13.4% | 7.4% | 10.6% | 11.1% | 38.5% | 18.4% |
| Xenia | 48.1% | 6.5% | 6.7% | 9.6% | 25.0% | 16.1% | 35.1% |

**The example predictor works but gains little except on Xenia.**
`patch-learned` ranks three candidates:

1. the value learned from what this member has copied so far, per base and
   base value (only at ID positions);
2. the baseline's same delta;
3. one past the previous patched value.

`net_saving_if_adopted`, after the hypothetical mode bits and framing, at
P=1, P=8 and P=16:

| Pack | P=1 | P=8 | P=16 |
|---|---:|---:|---:|
| Xenia | 5.23% | 5.94% | 2.81% |
| Wicked | 0.47% | 0.59% | 0.60% |
| Skia | 0.58% | 0.50% | 0.41% |
| Lumos | 0.32% | 0.17% | 0.05% |
| 0 A.D. | 0.15% | 0.09% | 0.08% |

The other five packs save between 0.12% and 0.52%. On Wicked at P=8, 104,263
of 163,485 patch values hit at rank 0. Patch positions, which this predictor
leaves unchanged, cost about as much as patch values on most packs. They are
the next target for the same interface.

**Static entropy suggests modest headroom in the command fields.** On
nine of the ten packs, the static order-0 entropy of field values, summed
over all fields, is 1.1–6.1% of the pack below the adaptive model cost. This
excludes the cost of sending the distribution, so it is not a bound. On
Wicked, the adaptive models are already 1.3% of the pack better than static
coding.

## Validation

- `arxp_trace_test` (production library configuration) and
  `arxp_trace_oracle_test` (the per-instruction cost library) cover:
  - golden v2 packs 09–13 (stored and stage-1-chain blocks among them);
  - synthetic variant families at P=1/4/8, with stage-1 chains, including two
    stage-1 blocks with delta members;
  - an exact duplicate, an empty module and a non-SPIR-V module.

  Each case checks the following:
  - the reader agrees with `arixv_pack_decode`;
  - `Reconcile` (byte-identical command streams, exact symbol costs, exact
    byte accounting) passes, and fails when a symbol value or cost is
    changed;
  - costs partition by field, member and block;
  - spans tile members, literal spans match the residual, and patches
    reproduce the final words;
  - ID sites agree with patch records;
  - the null predictor reproduces the baseline;
  - two encodes give identical trace files;
  - serialization round-trips and rejects truncated files.
- **Differential mutation test.** Byte flips in the payloads of goldens 10
  and 13 (2,812 mutated packs) check that the reader accepts exactly the
  packs that `arixv_pack_decode` accepts, and then agrees with its output.
- **Corpus.** All ten corpus packs were captured at P=1, 8 and 16 (30
  traces) with `--oracle=inst`. Every trace reconciled, every pack was
  decoded identically by the reader, every pack was byte-identical to
  `arixv pack --format=v2` at P=8, and every residual stream was reproduced
  by `EncodeModuleInstCosts`. Wicked P=8 capture with oracle took 4.9 s and
  180 MB, and its trace file is 9.9 MB (mostly per-instruction costs).
- **Sanitizers.** The tests and captures of 0 A.D., Xenia and Skia at P=16
  run clean under ASan/UBSan. The ASan traces are byte-identical to the
  RelWithDebInfo traces.
- `ctest` passes in the research and default builds, except
  `check_generated`. That test fails because this worktree's `grammar-deps`
  checkout differs from the pinned revision. The generator check passes
  against the main checkout's pinned copy, and the failure is unrelated to
  this change.
- `fuzz-smoke` was not run. Its trigger is a change to the model, the tracker
  or the pack code, and none of them changed.

## Limitations and gaps

- **v2 only.** v1 packs are rejected. The reader mirrors §6 and must be
  updated with any v2 format change. The production comparison and the
  re-encode check fail loudly if they drift.
- **No encoder-internal estimates.** The planner's milli-byte estimates, the
  similarity parents, candidate scores and the cost estimates of rejected
  layouts are not captured, because they are not in the pack. If needed, a
  compile-time gated hook in `EncodeBlock` could follow the `BlockProfile`
  pattern: record per coded block, keep only final blocks, and swap with the
  winning candidate. That would touch `pack_bulk_encode.cpp`, which this
  change avoids.
- **Approximate signalling and framing.** Proposals add one direct bit per
  block with patches and recompute varints from estimated stream sizes. The
  mode is always on: the scorer does not pick, per block, the cheaper of the
  baseline and the proposal, which a real encoder could. A real format
  change might signal per pack or per member. The range coder's flush is
  assumed unchanged.
- **Causality is enforced only for patch-value predictors.** `ForEachIdSite`,
  the `fields` experiment and custom walks of `trace.symbols` read the whole
  trace. The opaque keys in predictor inputs are decode-order record numbers.
  A predictor cannot use them to reach the trace, but it can tell that a
  member is later in the block.
- **Oracle contexts.** The `residual-context` oracle uses standalone ARX2
  model state. That state trained on the copied instructions, which no v2
  decoder does. Treat it as an upper bound on what a context model could
  reach, not a design.
- **Example predictors only.** No predictor search was run. The learned map
  resets per member and keys on (base, base value) only.
- **Platform assumptions.** The reader assumes a little-endian host and
  reads module bodies through `uint32_t` pointers into byte vectors. It uses
  `setenv`, so it targets POSIX. Oracle costs are doubles from `log2`. They
  were deterministic across the builds tested, but cross-host equality is
  not guaranteed.

## Repricing ID overrides after span selection

The opt-in `remap-trade` experiment asks whether a base ID should have a
point override or be patched at its uses. The production planner constructs
remaps before refining copy spans. Replay holds the final spans, base slots,
runs, layout, roots and literal streams fixed. It rebuilds three complete
ARXP v2 packs. For each, the trace reader and the production decoder must
reproduce the original modules byte for byte. The command streams, length
varints and container header are re-encoded, so savings include framing.

- **Runs only** removes every point override, adding patches as needed.
- **Modal** sets each ID to its most frequent target word among inherited
  sites in that member and base slot. Ties favor the run prediction, then
  the lowest target word. This minimizes ID patch count for those spans
  under a single mapping per slot. It can spend more bytes on overrides.
- **Selected** prices the original member, runs only, and modal overrides
  that remove at least 1, 2 or 3 patches relative to the run prediction.
  Each candidate uses a copy of the current adaptive command models. The
  cheapest member advances them. Later costs can change, so for each block
  the replay keeps the shortest actual payload among this greedy result,
  runs only, modal and the original. Ties favor the original. The choices
  are already expressible in v2 and require no new signalling.

Run from the repository root after building the research CLI. These are
public bulk-only encodes with the default latency budget. The instruction
oracle is for the separate residual-context comparison only.

```bash
set -e
T=build/research/arixv_arxp_trace
D=build/budget-71039d5
mkdir -p "$D"
for p in 1 8 16; do
  for list in corpus/packs/*.list; do
    f="$D/$(basename "$list" .list)-p$p"
    "$T" capture --parallelism "$p" --oracle=inst -o "$f.arxt" -- "@$list"
    "$T" replay "$f.arxt" --json \
      --exp accounting,patch-learned,residual-context,remap-trade > "$f.jsonl"
  done
done
python3 scripts/bench/arxp_budget.py "$D"/*.jsonl > "$D/budget.csv"
```

### Ten-pack results on 71039d5

Totals weight packs by bytes. Positive numbers in the last three columns
are actual bytes saved against the same frozen baseline.

| P | Baseline bytes | Runs only | Modal | Selected |
|---:|---:|---:|---:|---:|
| 1 | 931,488 | −92,326 | 8,590 | 10,807 (1.16%) |
| 8 | 1,082,995 | −93,307 | 10,775 | 13,664 (1.26%) |
| 16 | 1,161,844 | −89,229 | 9,108 | 11,144 (0.96%) |

At P=8, roots and residuals account for 28.47% and 32.08% of actual bytes.
The adaptive command model assigns 12.15% to remaps, 7.64% to span commands,
8.63% to patch positions (including presence and counts) and 9.31% to patch
values. The remaining 1.71% includes base selection, headers, member kinds,
block metadata, length fields and range-coder flush/rounding. The CSV groups
these under `other`. Stored bytes are counted separately.

Only 306 of 34,095 overrides had no final uses. The larger opportunity is
changing which IDs receive overrides. At P=8, Xenia grows from 1,210 to
3,519 overrides and saves 3,073 bytes. Wicked drops from 19,453 to 17,848
and saves 8,440 bytes. Replaying `patch-learned` after selection reduces
its estimated incremental saving from 7,000 to 3,354 bytes across the corpus.
Score combined predictors on the rebuilt commands before adding savings.

### Mapping scope and limits

At P=8, 166,831 of 182,484 inherited-site patches are unavoidable given
one target per base ID per slot, even with free mappings. Giving each copy
span a free independent mapping reduces that count to 13,330. This is an
oracle bound on counts, with no charge for signalling the new maps.
A causal check starts from the transmitted table and predicts each ID
using its last decoded occurrence in an earlier span of the same slot.
It fixes 3,147 misses but breaks 76,411 previously correct predictions.
Many departures from the usual mapping are temporary. A local predictor
needs a way to recognize an exception before replacing a stable mapping.
The [span-local mapping experiment](arxp-span-local-map.md) finds the
exceptions strictly span-local. A one-span temporary map with deviation
contexts saves 1.07% of whole-pack bytes against rich-local, with real
round trips. Most of the oracle gap is the cost of signalling each new
span delta.

This is an offline search over frozen decisions. It repeats sorting and
command coding, and does not measure production bake time, decode latency
or changes to layout choice. The next encoder experiment should compare a
single modal refit with the bounded search and remeasure layout decisions.

### Combining a refit with another experiment

`refit` exports the verified selected pack as a new trace with the original
metadata nested under `parent`. It drops oracle records. Keep the original
and refitted sets in separate directories with matching filenames.

```bash
R=build/refit-71039d5
mkdir -p "$R"
for f in "$D"/*.arxt; do
  "$T" refit "$f" "$R/${f##*/}"
done
# POS is the patch-position research executable from 9cd1071.
"$POS" --roundtrip "$D"/*.arxt > "$R/before.jsonl"
"$POS" --roundtrip "$R"/*.arxt > "$R/after.jsonl"
```

Summing the same 30 cases across widths, the refit reduces actual bytes
from 3,176,327 to 3,140,712. For each position scheme, sum the replay's
`always_net_bytes` on the refitted traces, add the 35,615 actual bytes saved
by refitting and divide by the original total. These are estimates for a
hypothetical position coding. All decodable position schemes round-trip
in isolation and the baseline reproduces the position fields on both sets.

| Position coding | Estimated saving before refit (B) | After refit (B) | Combined vs original | Position binary decisions vs refitted v2 |
|---|---:|---:|---:|---:|
| `idskip` | 30,890 | 31,055 | 2.10% | 0.85× |
| `hybrid/3+has:hm,prev,remap` | 60,486 | 59,804 | 3.00% | 0.84× |
| `flags+has:hm,prev,remap,tgt` | 68,271 | 67,726 | 3.25% | 3.37× |

The hybrid's incremental estimate stays positive on every refitted trace.
Combined savings are 1.30% on Skia and Sascha HLSL (held out by the position
study) and 1.00% across all eight packs other than Wicked and Xenia.
The hybrid requires history updates and site classification. Counts of
binary decisions alone cannot predict runtime.

### Combining position and value estimates

Use the position files above and the value study executable from `b863c58`.
The paired summary requires Python 3.9+ and checks that the programs agree
on pack sizes, patch counts and ID patch counts, as well as checking their
round-trip results and the position baseline.

```bash
"$VAL" --json --verify-roundtrip "$D"/*.arxt > "$R/value-before.jsonl"
"$VAL" --json --verify-roundtrip "$R"/*.arxt > "$R/value-after.jsonl"
python3 scripts/bench/arxp_patch_joint.py "$R" > "$R/joint.csv"
```

For a combined design, decode positions first and merge ID and non-ID
positions into word order. Decode values at those offsets, processing
intervening unpatched ID sites in order. Publish position history for the
next span only after the current span is complete. The two studies price
distinct symbols, use separate probability models and see the same final
words. Both alternatives charge their own mode bits. The following sums
use independent estimates of command-length varint changes. A combined
range stream could round differently or cross a different length boundary.

| Value predictor | Value savings before refit (B) | After refit (B) | Refit + hybrid positions + values | Skia and Sascha HLSL |
|---|---:|---:|---:|---:|
| No cache | 74,123 | 66,639 | 5.10% | 1.65% |
| Patch-only cache | 103,807 | 88,595 | 5.79% | 2.12% |
| Tier 1 | 111,413 | 93,427 | 5.95% | 2.45% |
| Tier 2 | 113,263 | 95,014 | 6.00% | 2.31% |

Percentages divide total savings by original bytes. The Tier 1 combination
estimates 5.71%, 6.98% and 5.17% at P=1, 8 and 16. Across the eight packs
excluding Wicked and Xenia it estimates 1.80%. Tier 1 avoids Tier 2's
literal history but writes the value cache for copied ID sites. The
patch-only variant avoids those cache writes while still tracking literal
IDs and visiting copied sites. Compare actual decoder costs before choosing.
Only the refit was measured as a complete pack. The two experimental
coders round-tripped separately and the planner did not see their prices.

### Adding residual context

Use the residual study executable from `6ffe105` as `CTX`. Recompute
instruction costs on the refitted packs because the export omits oracle
data. The following commands use the trace CLI in `T` and the paired
results in `R` from the sections above.

```bash
mkdir -p "$R/inst"
for f in "$R"/*.arxt; do
  out="$R/inst/${f##*/}"
  "$T" extract "$f" "$out.pack"
  "$T" capture -o "$out" --oracle=inst --pack "$out.pack"
done
"$CTX" --policies bwindow1,bwindow4,decl-dedup+bwindow8 \
  --orders member --no-oracle "$R"/inst/*.arxt > "$R/residual.jsonl"
python3 scripts/bench/arxp_joint_context.py "$R" > "$R/context.csv"
```

Member order requires the decoder to finish the member's copies before
resuming its literals. Hybrid position history uses earlier copies. Tier 1
uses copied sites and patches in word order, with no literal history.
The no-cache, patch-only and Tier 2 value experiments use earlier literal
IDs, which may still be unavailable. Exclude those combinations until a
different schedule or an ablation is tested.

| Context before a literal | Additional estimated bytes saved | Combined | Skia and Sascha HLSL | Excluding Wicked and Xenia | Observed / baseline ARX2 instructions |
|---|---:|---:|---:|---:|---:|
| Last copied instruction | 73,620 | 8.26% | 5.65% | 4.02% | 4.6% |
| Last four | 131,394 | 10.08% | 8.23% | 5.89% | 17.0% |
| Deduplicated declarations and last eight | 225,018 | 13.03% | 11.85% | 8.02% | 60.3% |

The combined column sums the exact refit saving and the net estimates for
hybrid positions, Tier 1 values and residual context on the same refitted
trace, divided by original bytes across all 30 cases. All 90 context
replays reproduced the baseline costs without dropped or rejected context
or parse mismatches. Only the refit is a complete pack. Separate framing
estimates can disagree at length boundaries. The instruction ratio excludes
header walks, history updates and other scheduling costs. It does not
measure latency. A real decoder must support suspending the residual stream
and keeping its model state alive across members.

### Remap coding and non-ID patch lookups

The sparse remap schemes in `0f7dfae` preserve inherited ID lookups. Tier 1
also probes the table for a patched non-ID word whose base value fits the
table. An unused entry can change a candidate or its escape anchor.
For the joint estimate, add each such base word to the slot's active set
in `CollectMemberSpans` before sorting. Use this set only in the encoder and
for post-decode verification. Keeping the original ID-only rank alphabet
with this stronger contract failed a real range-coder round trip on 23 of
30 refitted traces. This failure concerns the new contract.

Two alternatives passed all 30 cases for both sparse schemes. Disabling
base ranks costs about 0.19 percentage points for the one-candidate prior.
Instead, in `ComputeBaseDistinct`, scan every word of the already decoded
base body, keeping distinct values below `max_id + 1`. This covers every
possible probe without revealing future patch positions. It increases
words scanned from 10.27M to 18.86M. The two full-table schemes require
neither change.

The integrated research executable provides both variants. Use the
refitted traces and the paired files generated above.

```bash
RM=build/research/arixv_arxp_remap_exp
for dir in remap wide; do
  mkdir -p "$R/$dir"
  tool=$RM
  modes=remap-local-exact,remap-prior-exact-block
  if [ "$dir" = wide ]; then
    modes=remap-prior-s1s2-rmonly-wide,remap-prior-s1s2-1cand-wide
  fi
  for f in "$R"/*.arxt; do
    dest="$R/$dir/${f##*/}"
    "$tool" replay "$f" --exp "$modes" --json > "$dest.jsonl"
    "$tool" roundtrip "$f" --exp "$modes" > "$dest.log" 2>&1
  done
done
python3 scripts/bench/arxp_joint_remap.py "$R" > "$R/combined.csv"
```

| Remap option | Additional estimated bytes saved | Combined, four instructions | Combined, declarations + eight |
|---|---:|---:|---:|
| Local exact | 10,503 | 10.41% | 13.36% |
| Block prior exact | 17,472 | 10.63% | 13.58% |
| Wide ranks, remap history | 34,742 | 11.18% | 14.12% |
| Wide ranks, one candidate | 38,654 | 11.30% | 14.25% |

The last row estimates 8.85% and 12.46% respectively on Skia and Sascha
HLSL. Excluding Wicked and Xenia gives 6.78% and 8.90%. These are additive
model estimates on identical frozen decisions with independent framing
charges. They do not measure a joint bitstream or wall-clock performance.
For a first prototype, local exact avoids graph history and stage-1
publication. Compare its actual cost with the wide-rank prior separately.
