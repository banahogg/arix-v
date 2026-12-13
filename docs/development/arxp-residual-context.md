# ARXP v2 residual context (research)

Research only. This changes no production code, format or encoder.
The traces are frozen captures of `main` at 71039d5: 10 packs at P=1, 8
and 16, captured with `--oracle=inst`
([arxp-trace.md](arxp-trace.md)). Skia and Sascha HLSL were held out from
all tuning.

## Summary

A v2 block codes the literal spans of all its delta members as one shared
ARX2 residual stream (`format-arxp.md` §6.1). That stream never sees the
copied instructions around its literals. References to types, constants
and values defined in copies are therefore coded with no context. The
residual is 31.5% of the 30 packs.

Context recovers most of that loss. In this design, the decoder lets the
residual model *observe* a few instructions it already has, without coding
them. The table gives net whole-pack savings after signalling and framing:

| Decode order | Policy (picked on tuning packs) | Tuning | Holdout | All 30 | Observed / residual instructions |
|---|---|---:|---:|---:|---:|
| member (residual resumed per member) | rich: `decl-dedup+bwindow8` | 6.74% | 9.40% | 7.08% | 1.51 |
| member | lean: `bwindow4` | 3.89% | 5.78% | 4.14% | 0.43 |
| upfront (today's schedule) | `decl+bwindow16` | 1.64% | 2.02% | 1.69% | 0.30 |
| member | reference: every copied instruction | 7.26% | 10.40% | 7.67% | 8.26 |

- **Every member-order result is positive.** All 30 pack/width
  combinations gain. The smallest gain is Lumos P=16 (rich +1.50%, lean
  +0.96%). The largest is Skia P=16 (rich +12.2%). The holdout packs gain
  more than the tuning packs.
- **Sparse context comes close to the full reference.** The rich policy
  observes 14% of the copied instructions and gets 92% of the
  every-copied-instruction gain. The lean policy observes 4% and gets 54%.
- **Upfront context helps only at P>1.** Today's schedule decodes the
  residual before any member. Only stage-1 (shared) bases are available,
  so P=1 gains nothing and pays the 1-byte selector (−1 B).
- **The cost is decoder CPU.** Each observed instruction runs through the
  ARX2 model. For Wicked, the estimated extra single-core work is about
  22 ms for the rich policy and 4–5 ms for the lean policy (see
  [CPU and memory](#cpu-and-memory)). These figures are estimates, not
  measurements.

## Method

**Observe, do not code.** The residual model's state is primed by context
instructions that it observes but does not code. A decoder would replay
each such instruction through the same model code, as an encoder does with
known words, updating every model and tracker state but reading no bits.
The estimate is exact for the model. Each block's residual is re-encoded
(`EncodeModuleInstCosts`) with the context instructions inserted at
residual instruction boundaries. Only the residual instructions, the
header and the tail (bound) are charged; the bits of the context
instructions are dropped. Placement rule: a policy names a literal span;
the context goes before the first residual instruction that starts at or
after that span, within the member's residual words, and is otherwise
dropped. No context was dropped or rejected on the corpus.

**Decode orders and stream order.** No bytes move in either order. Both
orders differ only in the decoder's schedule:

- **`upfront`:** today's order. The residual is decoded before any member.
  The decoder may first decode the command stream into a buffer, which is
  possible because commands never depend on the residual. It can then
  apply the copy spans whose base is a stage-1 (shared) member. Available
  context: shared bases, the copies taken from them, and all commands.
  In-block members are not available.
- **`member`:** the residual decoder is resumable. For each member, the
  decoder reads the member's commands, applies its copy spans and patches,
  and then resumes the residual for that member's literal words. A copy
  never depends on its own member's literals, so this is a valid order.
  Available context: every earlier member, every base, and the member's
  own copied words. An instruction that straddles a member boundary is
  decoded whole and buffered.

**Causality.** Policies implement `ContextPolicy` and receive only a
`MemberView`, never the `Trace`, the residual words or oracle data. The
view holds the following:

- the member's spans, from the commands;
- the copied words that are available under the order;
- the bases that are available, with their ID positions and remap tables.

Literal words are never in the view. `arxp_residual_ctx_test` checks this
by mutation. It hashes every policy input and output. It then scrambles,
in a copy of the trace, everything the decoder has not seen at member k
under the order: literal words, later members, non-shared members of
other blocks, all residual words and the oracle (and, for upfront, copies
from in-block bases). Policy inputs up to member k must be unchanged.
The test runs this at three cut points × four policies × both orders.
A deliberate leak (literal words in the views) is detected.

**Oracles are separate.** `ScoreOracleDefs` and `ScoreOracleStandalone`
are separate functions labelled `oracle`, and they share no code path
with the policies:

- **oracle-defs** reads the residual. Before each literal instruction, it
  injects the copied definitions of the IDs that instruction references.
- **oracle-standalone** is the trace's existing `residual-context`
  oracle: the literal instructions coded inside their own standalone
  module.

**Charging.** Per pack, a 1-byte policy selector is charged. Per block
with a residual, one mode bit is charged. The encoder uses context in a
block only if that block's saving exceeds the change in the γ-coded
residual length, so it never loses more than the mode bit. The change in
the command-length varint is recomputed. The model bits are converted to
bytes for the residual stream (estimate; the flush is assumed unchanged).

## Where the loss is

Residual model bytes are 31.5% of all 30 packs (6–42% per pack and
width). Two oracles bound the loss from different directions:

- **oracle-standalone** saves 5.28%. It is not an upper bound. Inside a
  block, the residual already shares statistics across members. Context
  added on top of those statistics beats a standalone encode, and
  copied-all reaches 7.67%. On Sascha GLSL and Slang at P=1, the
  standalone context is even *worse* than the shared residual.
- **oracle-defs** saves 6.04%. It injects only the copied definitions
  that the literals reference: 0.2 instructions per residual instruction
  on Wicked P=8. This oracle shows that most of the loss is missing
  definitions, not missing statistics. A causal decoder cannot know the
  references in advance. The declarations of the global section and the
  last few copied instructions are good stand-ins.

## Policies and tuning

Every policy is causal. "Walked" means instruction headers read (a load
and an add each) without model work.

| Policy | Context |
|---|---|
| `copied-all` | Every instruction of the copy spans before each literal span (reference). |
| `window<K>` | The last K of those; walks every copy span (reference). |
| `decl[-types][-dedup]` | The member's copied global declarations (ext-inst imports, types, constants, global variables; `-types` drops variables), walked from word 0 to the first `OpFunction`, before the first literal. `-dedup` skips one identical to the last injected for that result ID in the block. |
| `bwindow<K>` | The last K instructions of the copy span just before each literal. They are found through the base's instruction starts, which are walked once per base and block and cached, instead of by walking the member. |
| `base-decl` | Declarations of base slot 0, remapped. |
| `base-gap` | The remapped base words that each literal replaces. |
| `gap-defs` | The base's definitions of the IDs that the base gap references. |

The sweep covers 29 policies in both orders. The aggregate of the 8
tuning packs (24 traces) determined each pick:

| Policy (member order) | Net | Observed / residual | Estimated extra decode, 24 traces |
|---|---:|---:|---:|
| copied-all (reference) | 7.26% | 8.97 | 574 ms |
| decl+bwindow16 | 6.83% | 1.83 | 119 ms |
| **decl-dedup+bwindow8** (rich) | 6.74% | 1.46 | 96 ms |
| decl+bwindow4 | 6.52% | 1.36 | 89 ms |
| bwindow16 | 5.19% | 0.87 | 54 ms |
| bwindow8 | 4.62% | 0.62 | 38 ms |
| **bwindow4** (lean) | 3.89% | 0.39 | 24 ms |
| decl | 3.86% | 0.97 | 65 ms |
| gap-defs | 2.66% | 0.55 | 35 ms |
| bwindow1 | 2.19% | 0.10 | 6 ms |
| base-gap | 1.07% | 1.32 | 82 ms |

**Selection rule.** It was fixed before the holdout was looked at: the
best aggregate net among non-reference policies whose observed
instructions are at most 1.5× (rich) or 0.5× (lean) the residual's
instructions. The rule had a sweep before it:

- a first sweep picked `decl+bwindow4` (holdout 9.11%);
- adding the `-dedup` variants moved the pick to `decl-dedup+bwindow8`.

Neither change used the holdout. Base-derived contexts (`base-gap`,
`base-decl`, `gap-defs`) are weaker than the member's own copies: the base
words that a literal replaces predict it poorly.

## Results per pack and width

The table gives net whole-pack savings, with signalling and framing
charged. The `Residual` column is the residual's model bytes as a share
of the pack.

| Pack | P | Pack B | Residual % | Rich (member) | Lean (member) | Upfront | copied-all | oracle-defs | oracle-standalone |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 0 A.D. | 1 | 31,080 | 14.5 | 5.57 | 3.31 | −0.00 | 6.05 | 4.17 | 3.33 |
| 0 A.D. | 8 | 39,668 | 17.0 | 6.05 | 3.55 | 1.41 | 7.08 | 4.30 | 5.04 |
| 0 A.D. | 16 | 43,233 | 18.4 | 6.25 | 3.74 | 1.94 | 7.18 | 4.23 | 5.42 |
| ANGLE | 1 | 17,109 | 10.9 | 3.69 | 2.60 | −0.01 | 4.15 | 2.87 | 2.96 |
| ANGLE | 8 | 19,079 | 10.1 | 3.19 | 2.23 | 0.64 | 3.62 | 2.11 | 2.90 |
| ANGLE | 16 | 20,607 | 13.3 | 3.55 | 2.44 | 1.48 | 4.04 | 2.09 | 3.66 |
| Lumos | 1 | 84,131 | 19.6 | 3.97 | 3.01 | −0.00 | 5.15 | 3.58 | 2.41 |
| Lumos | 8 | 107,868 | 10.4 | 2.41 | 1.72 | 1.11 | 2.97 | 1.95 | 2.23 |
| Lumos | 16 | 139,370 | 6.0 | 1.50 | 0.96 | 0.64 | 1.74 | 1.15 | 1.34 |
| Quake3e | 1 | 8,442 | 13.5 | 4.93 | 3.01 | −0.01 | 5.52 | 3.07 | 1.94 |
| Quake3e | 8 | 13,350 | 15.1 | 3.93 | 2.86 | 0.58 | 4.25 | 1.87 | 2.38 |
| Quake3e | 16 | 15,226 | 23.1 | 7.05 | 4.13 | 6.39 | 8.24 | 4.13 | 7.07 |
| Sascha GLSL | 1 | 69,705 | 20.4 | 5.31 | 3.99 | −0.00 | 5.75 | 4.16 | −1.66 |
| Sascha GLSL | 8 | 74,394 | 21.6 | 5.55 | 4.01 | 0.65 | 6.08 | 3.77 | 0.77 |
| Sascha GLSL | 16 | 77,294 | 25.5 | 6.36 | 4.42 | 1.60 | 7.12 | 4.17 | 2.28 |
| Sascha Slang | 1 | 65,744 | 29.7 | 6.79 | 4.97 | −0.00 | 7.38 | 5.88 | −3.17 |
| Sascha Slang | 8 | 72,100 | 30.4 | 7.49 | 5.28 | 1.95 | 8.17 | 5.52 | −0.00 |
| Sascha Slang | 16 | 76,150 | 32.3 | 7.81 | 5.56 | 3.48 | 8.44 | 5.57 | 1.16 |
| Wicked | 1 | 469,657 | 37.6 | 7.42 | 3.93 | −0.00 | 7.55 | 7.34 | 6.79 |
| Wicked | 8 | 554,594 | 40.8 | 8.33 | 4.44 | 2.25 | 8.91 | 7.62 | 7.91 |
| Wicked | 16 | 534,138 | 42.4 | 8.57 | 4.58 | 2.65 | 9.34 | 7.50 | 8.10 |
| Xenia | 1 | 55,059 | 29.3 | 4.97 | 3.10 | −0.00 | 4.86 | 5.42 | 4.42 |
| Xenia | 8 | 62,254 | 31.2 | 6.04 | 3.83 | 4.83 | 6.52 | 6.13 | 5.78 |
| Xenia | 16 | 110,777 | 28.3 | 4.74 | 2.57 | 4.41 | 4.85 | 4.77 | 4.54 |
| *Sascha HLSL (holdout)* | 1 | 62,064 | 23.1 | 6.81 | 5.24 | −0.00 | 7.56 | 4.97 | 0.09 |
| *Sascha HLSL (holdout)* | 8 | 68,065 | 26.0 | 7.80 | 5.85 | 1.83 | 8.72 | 4.84 | 1.89 |
| *Sascha HLSL (holdout)* | 16 | 71,272 | 27.7 | 7.73 | 6.11 | 2.51 | 9.02 | 4.53 | 3.14 |
| *Skia (holdout)* | 1 | 68,497 | 29.1 | 9.81 | 5.16 | −0.00 | 10.67 | 8.10 | 6.22 |
| *Skia (holdout)* | 8 | 71,623 | 32.1 | 11.57 | 6.07 | 1.96 | 12.60 | 8.81 | 9.48 |
| *Skia (holdout)* | 16 | 73,777 | 33.3 | 12.16 | 6.15 | 5.38 | 13.27 | 8.94 | 10.84 |

| Aggregate | Pack B | Residual % | Rich | Lean | Upfront | copied-all | oracle-defs | oracle-standalone |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| P=1 | 931,488 | 30.5 | 6.74 | 4.00 | −0.00 | 7.13 | 6.22 | 4.20 |
| P=8 | 1,082,995 | 32.0 | 7.32 | 4.27 | 2.03 | 7.95 | 6.18 | 5.67 |
| P=16 | 1,161,844 | 31.8 | 7.14 | 4.13 | 2.73 | 7.83 | 5.78 | 5.78 |
| Tuning (8 packs) | 2,761,029 | 31.9 | 6.74 | 3.89 | 1.64 | 7.26 | 5.94 | 5.25 |
| Holdout (2 packs) | 415,298 | 28.7 | 9.40 | 5.78 | 2.02 | 10.40 | 6.76 | 5.45 |
| All 30 | 3,176,327 | 31.5 | 7.08 | 4.14 | 1.69 | 7.67 | 6.04 | 5.28 |

The net savings over all 30 traces are 225,018 B (rich), 131,394 B
(lean) and 53,653 B (upfront).

## Regressions

- **No pack loses in member order.** No block codes worse under the rich
  policy. Under the lean policy, 1 of 246 blocks codes worse (Xenia P=16);
  the encoder's per-block choice keeps it on the baseline. The fixed cost
  is 1 byte per pack and 1 bit per residual block (2.1 B on a 9-block
  pack).
- **Upfront loses at P=1.** All 10 P=1 packs lose 1 B, the selector,
  because nothing is available there. Three of 246 blocks code worse,
  and the per-block choice handles them.
- **The planner was not re-tuned.** Context makes literal words cheaper,
  so the planner's literal/copy costs (`pack_bulk_encode.cpp`) would be
  miscalibrated. Re-tuning them could change layouts. That effect is not
  measured, because the traces fix the layout.

## CPU and memory

No timing was run. The following counts come from the traces:

- **Observed instructions (decoder model work).**
  - Rich: 0.60 of all instructions the pack already ARX2-decodes
    (residual and ARX2 members), 14% of copied instructions, and 5.0
    words each.
  - Lean: 0.17 of ARX2-decoded instructions and 4% of copied
    instructions.
  - Estimate: assuming observing costs as much as decoding (the model
    updates dominate) at the documented ~80 MiB/s single-core ARX2 rate,
    the extra single-core work is:

    | Pack | Rich | Lean | Upfront |
    |---|---:|---:|---:|
    | Wicked | 22–23 ms | 4.3–5.1 ms | 0 / 4.7 / 7.6 ms at P=1 / 8 / 16 |
    | Skia | 2.4 ms | 0.9 ms | — |
    | 0 A.D. | 2.0–2.7 ms | 0.3–0.4 ms | — |

    For scale, Wicked's documented v2 P=1 decode is ~61 ms (357 MB/s,
    [bulk-residual-templates.md](bulk-residual-templates.md), earlier
    baseline). The rich policy is therefore roughly +35% of single-core
    decode work on Wicked, and the lean policy +7–8%. At P>1 the work
    spreads over the blocks; the critical-path effect depends on the
    layout and was not measured.
- **Walked headers.** `bwindow` walks each base once per block (1.4–1.8×
  the copied instruction count, because bases are re-walked per block).
  A decoder could record instruction starts in the same pass that scans
  or derives ID positions (§6.2), at the same cost model. `decl` walks the
  member's global section (0.43× the copied instructions).
- **Memory.**
  - The residual `ModelState` stays alive for the whole block instead of
    being freed before members are rebuilt.
  - Tracker state grows with the observed IDs (sparse, capped lists).
  - Base instruction starts need 4 B per base instruction per block.
  - The command buffer for upfront order is O(commands).
  - The research tool itself peaks at 225 MB on Wicked P=1.
- **Encoder.** The encoder runs at least one extra residual encode per
  block, plus the observed instructions, to make the per-block choice.

## Validation

- **`arxp_residual_ctx_test` (CTest, research build).** It runs on golden
  v2 packs 09–13 and on synthetic families at P=1/4/8 (with stage-1
  chains). It checks:
  - the baseline re-encode equals the trace's oracle residual costs;
  - the null policy reproduces the baseline in both orders;
  - every policy frames: the model parses exactly the injected
    instructions more, and nothing is rejected;
  - the net identity holds;
  - upfront at P=1 injects nothing;
  - determinism;
  - causality by mutation, and detection of a deliberate leak.
- **Corpus.** With `--trace`, the same suite passed on all 30 frozen
  traces (888 causality checks, 542 residual blocks). Every block
  framed, and the baseline matched in every block.
- **Sanitizers.** The suite (goldens, synthetic families, and the 0 A.D.
  P=16, Xenia P=16 and Skia P=8 traces) and the CLI run clean under
  ASan/UBSan. The CLI's output there is identical to the release sweep.
- **Production suites.** The research-build CTest passes (15 tests). The
  default preset passes except `check_generated`, which fails because
  this worktree's `grammar-deps` checkout differs from the pinned
  revision. The generator check passes against the main checkout's
  pinned copy. `fuzz-smoke` was not run: no model, tracker or pack code
  changed.
- **Cost rounding.** `EncodeModuleInstCosts` accumulates into a
  process-wide double, so block totals carry rounding noise. The noise
  grows with what the process has encoded before: about 1e-5 bits per
  block when a trace runs alone, and up to a fraction of a bit in long
  runs. Comparisons use a tolerance scaled to the accumulator (`Tol()`),
  so the output is exact to well below 1 byte.

## Limitations

- **Observation is assumed to equal encoding.** The model's
  `remaining_body` bound sees the longer injected stream. It only bounds
  word-count validity, so well-framed residual instructions code
  identically. A real observe path would also have to keep the
  `max_seen_id` used for the bound tail; the tail cost is charged as
  measured.
- **Byte sizes are estimates from model bits.** They assume the range
  coder's flush and the ARX2 stream prefix are unchanged.
- **Signalling is a hypothetical design.** It assumes a selector byte per
  pack and a mode bit per block. The policy parameters are fixed per
  pack; they are not chosen per block.
- **The layouts are fixed by the traces.** No joint re-planning was done
  with the cheaper literals.
- **The corpus is limited.** There are 10 packs, and only 2 of them are
  held out.

## Reproduce

```bash
cmake -S . -B build/research -DCMAKE_BUILD_TYPE=RelWithDebInfo -DARIXV_BUILD_RESEARCH_PACK=ON
cmake --build build/research -j4 --target arixv_arxp_residual_ctx arxp_residual_ctx_test
build/research/arxp_residual_ctx_test --golden-dir tests/golden
T=/home/esw/dev/arix-v/build/budget-71039d5   # or traces captured per arxp-trace.md
build/research/arixv_arxp_residual_ctx $T/*-p{1,8,16}.arxt > build/residual-ctx/sweep.jsonl
python3 scripts/bench/arxp_residual_ctx_summary.py build/residual-ctx/sweep.jsonl
# Optional: the full suite on the corpus traces (about 2 minutes)
build/research/arxp_residual_ctx_test $(for f in $T/*.arxt; do echo --trace $f; done)
```

The default policy list reproduces the sweep, which takes about 40 s
single-threaded for 30 traces. Use `--policies a,b+c` to select policies,
`--orders member|upfront` to select orders, and `--per-block` for
per-block rows.

The code is in the following files:

- `tools/research/arxp_residual_ctx.{h,cpp}` (library);
- `tools/research/arxp_residual_ctx_main.cpp` (CLI);
- `tests/arxp_residual_ctx_test.cpp`;
- `scripts/bench/arxp_residual_ctx_summary.py`.
