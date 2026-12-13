# ARXP v2 patch positions: causal prediction (research)

A research-only study of the patch-position fields of ARXP v2 delta members
(`has_patches`, `num_patches`, `patch_skip`; `format-arxp.md` §6.3). It
replays frozen [decision traces](arxp-trace.md) with alternative position
codings that a decoder could run. The question is how much of the
patch-position cost goes away when a decoder predicts positions from the
base's ID positions and from earlier patches, instead of coding word skips.

Nothing here changes the codec, the format, the encoder or the public API.
The code builds only with `ARIXV_BUILD_RESEARCH_PACK=ON`:

- `tools/research/arxp_patch_pos.{h,cpp}`: the library;
- `tools/research/arxp_patch_pos_main.cpp`: the CLI (`arixv_arxp_patch_pos`);
- `tests/arxp_patch_pos_test.cpp`: the test (`arxp_patch_pos_test`, in CTest);
- `scripts/bench/arxp_patch_pos_summary.py`: aggregation.

## Summary

- **Patch positions are 7.8% of the summed pack bytes** over the 30 traces
  (0.7–12.3% per trace). 85% of patches sit on base ID positions.
  The baseline spends 3.42 bits per patch.
- **Practical estimate, history hybrid** (`hybrid/3+has:hm,prev,remap`):
  2.58 bits per patch. The net whole-pack saving, after the mode bit
  and framing, is **1.91% aggregate** (2.11% on the tuning packs, 0.54% on
  the held-out packs). The unweighted mean per trace is 0.84%, the median
  0.33%. No trace regresses. It codes 16% fewer binary symbols than the
  baseline. It adds a per-member byte table indexed by base ID value
  (≤ 176 KB here) and a store per inherited ID site.
- **Cheapest option, ID-index skips** (`idskip`): it codes the skips in the
  span's ID-site index space instead of word space. It needs no new state
  or walks. It saves **0.98%** aggregate (0.36% on held-out packs) and
  codes 14% fewer symbols. One trace regresses by 0.02%.
- **Per-site flags** (`flags+has:hm,prev,remap,tgt`) save **2.15%**
  aggregate (0.88% on held-out packs). They code **3.3× the baseline's
  binary symbols**: one adaptive flag per ID site in every patched span.
  Adding the base opcode and operand role (`…role…`) reaches 2.36%, but it
  needs base instruction framing and regresses six small traces by up to
  1.22%.
- **Optimistic bounds:** free patch positions give 7.80%. Free positions at
  ID sites only (`oracle-id`, with the other patches still coded) give
  5.57%. The practical schemes capture a third of the ID-site headroom.
- Almost all of the aggregate saving comes from **Wicked** (2.7–3.8%) and
  **Xenia** (1.3–2.8%). On the other eight packs the hybrid saves
  0.04–0.99%.

## What a decoder knows

When a decoder reaches a copy span's patch positions, it has already
decoded the span command (slot, source, length) and the slot's remap table.
It also knows the base member's ID positions (§6.2). The base's positions
inside `[src, src + len)` are the span's **ID sites**. For each site, the
decoder knows the base value and the remapped value. With extra work, it
also knows the base instruction's opcode and operand word (the **role**).
For that, it needs the base's instruction framing, or a role byte stored
with every ID position. Earlier spans and members of the block are fully
decoded, including their patch values.

`pos::ForEachSpan` is the only code that reads the trace for the coders. It
builds a `SpanInput` per copy span from exactly that state. Each coder
(`PosCoder`) is created fresh per block, like the command models. Its only
inputs are the `SpanInput`s and the positions and final words of spans it
has already coded.

## Schemes

Every scheme keeps the `has_patches` gate per copy span. With `+has`, the
gate's model takes a context: the span's site count (6 buckets) and whether
any site is hot.

| Spec | Coding after `has_patches` |
|---|---|
| `base` | The pack's coding: γ count, γ0 word skips. |
| `idskip` | γ0 count of ID-site patches; γ0 skips in **site index** space. Then the other patches: a count (γ, i.e. at least one, when no site was patched) and skips over the span's **non-site** words. |
| `flags` | An adaptive flag per ID site, then the other patches as in `idskip`. `/k` codes the ID-patch count first and stops flagging once it is reached. |
| `hybrid` | Flags only at **hot** sites, where the member's last occurrence of this base value was patched. The cold sites use `idskip` coding. `/3` keeps one skip list per cold class (unseen, unpatched last time); with `remap`, the lists also split by whether the remap table renumbered the site. |
| `oracle-id` | Bound, not decodable: ID-site patches are free, and the other patches are coded as in `idskip`. |

The flag contexts are:

- `hm`: member history of the base value per slot (unseen, unpatched last
  time, patched last time);
- `hb`: block history per (base member, base value);
- `role`: opcode class × operand word, 32 values;
- `prev`: whether the previous site in the span was patched;
- `remap`: whether the remap table renumbered the site;
- `gap`: the distance from the previous base ID position;
- `tgt`: whether the mapped value was produced by an earlier patch in this
  member.

**Termination and unpatched words.** Every flag is charged, including
those at unpatched sites. Flags end at the span end. The last flag is free
when it is forced: the span has patches, no other word, and no flag set so
far. With `/k`, flags stop once the count is reached, and the remaining
flags are forced when the count equals the remaining sites. Patches outside
ID sites (15%) always cost a count and skips. That count is γ, i.e. at
least one, when nothing else in the span was patched. Mapping a non-site
index to a word offset only merges against the site list. No scheme scans
the words of a span.

**Values are unchanged.** Patch values are still coded in word order with
the baseline models, so their cost does not change. A history updates after
its span, once that span's values are known.

## Accounting

- **Baseline (`model`).** This is the pack's exact
  `has_patches` + `num_patches` + `patch_skip` symbol cost. The `base`
  scheme replays it with fresh models per block and reproduces every
  block's three field costs **bit for bit** on all 30 traces and in every
  test case (`baseline_reproduced`).
- **Scheme cost (`estimate`).** These are exact costs of the adaptive
  models. Every decodable scheme is also **round-tripped** through a real
  `RangeEncoder`/`RangeDecoder`: the decoder gets only `SpanInput`s and the
  final words of spans it has already decoded, and it must reproduce every
  offset (30/30 traces, all schemes).
- **Practical net (`always`).** Coding saving − one mode bit per coded block
  with delta members − the change in command-length varints. The mode bit
  is charged to every block that has delta members, not only to those with
  patches. `sel` lets the encoder pick the cheaper coding per block; it
  pays the same bit. With the mode bit already charged, `sel` gains little
  over `always`.
- **Oracle references.** `free` makes all positions free. `oracle-id` makes
  only ID-site patches free. `blk-static` codes the flags with static
  per-context probabilities fitted to each block, without charging for the
  parameters. Adaptive coding **beats** whole-pack static on every flag
  scheme, and per-block static on most: the density drifts within a block.
  The static references are therefore not bounds. The real bounds are
  `free` and `oracle-id`.

## Protocol

The input is the frozen traces at
`/home/esw/dev/arix-v/build/budget-71039d5/*-p{1,8,16}.arxt`: 10 packs ×
P = 1, 8, 16, the main encoder at 71039d5, `--oracle=inst`. **Skia and
Sascha HLSL were held out.** All ablations (about 30 specs) ran on the
other eight packs only, and the reported schemes were frozen from those
results before the held-out traces were scored.

On the tuning packs:
- `hm` was the core context;
- `prev` and `remap` each helped;
- `hb` added nothing over `hm`;
- `tgt` and `gap` were small;
- `role` helped large packs but regressed small ones (many contexts, short
  blocks);
- `/k` cut flag work by about 40% and cost about 0.1 pp.

`idskip` and `idskip+has` are within 0.01 pp, so the cheaper `idskip` is the
one recommended.

## Results

Net whole-pack saving of the hypothetical format option, as a share of the
summed pack bytes:

| Scheme | Tune | Held out | P=1 | P=8 | P=16 | `sel`, all | Mean per trace | Worst | Regressions | Symbols vs base |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `idskip` | 1.06% | 0.36% | 0.88% | 1.15% | 0.88% | 0.98% | 0.38% | −0.02% | 1/30 | 0.86× |
| `idskip+has` | 1.07% | 0.39% | 0.90% | 1.16% | 0.89% | 0.99% | 0.39% | −0.03% | 1/30 | 0.86× |
| `hybrid/3+has:hm,prev,remap` | 2.11% | 0.54% | 1.72% | 2.22% | 1.76% | 1.91% | 0.84% | +0.04% | 0/30 | 0.84× |
| `flags+has:hm,prev,remap,tgt` | 2.34% | 0.88% | 1.94% | 2.47% | 2.02% | 2.15% | 1.05% | +0.03% | 0/30 | 3.27× |
| `flags+has:hm,role,prev,remap,gap` | 2.52% | 1.02% | 2.29% | 2.60% | 2.08% | 2.36% | 0.97% | −1.22% | 6/30 | 3.27× |
| `oracle-id` (bound) | 5.79% | 4.12% | 5.58% | 6.04% | 5.13% | 5.57% | 3.89% | +0.56% | 0/30 | — |
| free positions (bound) | | | | | | 7.80% | | | | |

Per pack and width, always-on net:

| Pack | P | Pack bytes | Positions | `idskip` | Hybrid | Flags | Flags + role | `oracle-id` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 0ad | 1 | 31,080 | 5.98% | +0.16% | +0.20% | +0.18% | +0.17% | +1.99% |
|  | 8 | 39,668 | 5.14% | +0.07% | +0.09% | +0.07% | −0.52% | +1.82% |
|  | 16 | 43,233 | 5.20% | +0.02% | +0.04% | +0.03% | −0.78% | +2.00% |
| angle | 1 | 17,109 | 5.96% | +0.09% | +0.44% | +0.56% | +0.48% | +3.90% |
|  | 8 | 19,079 | 5.02% | +0.06% | +0.30% | +0.38% | −0.40% | +3.25% |
|  | 16 | 20,607 | 5.31% | −0.02% | +0.23% | +0.26% | −1.22% | +3.21% |
| lumos | 1 | 84,131 | 2.04% | +0.20% | +0.30% | +0.41% | +0.36% | +1.62% |
|  | 8 | 107,868 | 1.16% | +0.09% | +0.13% | +0.21% | +0.07% | +0.91% |
|  | 16 | 139,370 | 0.74% | +0.06% | +0.09% | +0.15% | +0.12% | +0.56% |
| quake3e | 1 | 8,442 | 5.33% | +0.55% | +0.78% | +0.84% | +1.09% | +3.99% |
|  | 8 | 13,350 | 3.76% | +0.19% | +0.33% | +0.47% | −0.17% | +2.65% |
|  | 16 | 15,226 | 3.81% | +0.27% | +0.33% | +0.49% | −0.09% | +2.90% |
| sascha_glsl | 1 | 69,705 | 4.52% | +0.19% | +0.29% | +0.50% | +0.72% | +2.91% |
|  | 8 | 74,394 | 3.89% | +0.11% | +0.16% | +0.35% | +0.34% | +2.42% |
|  | 16 | 77,294 | 4.09% | +0.13% | +0.19% | +0.44% | +0.35% | +2.62% |
| **sascha_hlsl** (held out) | 1 | 62,064 | 6.00% | +0.14% | +0.27% | +0.68% | +0.88% | +4.03% |
|  | 8 | 68,065 | 5.47% | +0.06% | +0.14% | +0.53% | +0.53% | +3.56% |
|  | 16 | 71,272 | 5.18% | +0.06% | +0.11% | +0.53% | +0.42% | +3.40% |
| sascha_slang | 1 | 65,744 | 5.88% | +0.27% | +0.68% | +0.86% | +1.23% | +3.89% |
|  | 8 | 72,100 | 4.73% | +0.16% | +0.48% | +0.65% | +0.81% | +3.15% |
|  | 16 | 76,150 | 4.42% | +0.13% | +0.39% | +0.59% | +0.61% | +2.95% |
| **skia** (held out) | 1 | 68,497 | 6.44% | +0.69% | +0.99% | +1.27% | +1.71% | +4.86% |
|  | 8 | 71,623 | 6.02% | +0.60% | +0.87% | +1.13% | +1.41% | +4.51% |
|  | 16 | 73,777 | 5.74% | +0.60% | +0.82% | +1.13% | +1.18% | +4.31% |
| wicked | 1 | 469,657 | 10.33% | +1.42% | +2.68% | +2.88% | +3.39% | +7.16% |
|  | 8 | 554,594 | 12.32% | +2.02% | +3.76% | +4.03% | +4.37% | +8.54% |
|  | 16 | 534,138 | 10.62% | +1.74% | +3.30% | +3.63% | +3.97% | +8.11% |
| xenia | 1 | 55,059 | 9.70% | +0.65% | +2.71% | +3.30% | +3.38% | +8.99% |
|  | 8 | 62,254 | 9.80% | +0.66% | +2.79% | +3.35% | +3.24% | +9.01% |
|  | 16 | 110,777 | 3.68% | +0.13% | +1.27% | +1.50% | +1.38% | +3.37% |

**The held-out packs hold up.** On Skia, the hybrid saves 0.82–0.99%,
close to its mean on the comparable tuning packs. On Sascha HLSL, the
hybrid gives 0.11–0.27%, while flags give 0.53–0.68%. Flags gain relatively
more on the held-out packs (aggregate 0.88% against the hybrid's 0.54%).
History alone captures less there, and per-site flags with `prev`/`remap`
contexts capture more. Neither held-out pack regresses with any of the
three role-free schemes.

## CPU and memory

No timing was run. These are proxies.

| Scheme | Binary symbols vs base | Site walk | History stores | Extra state |
|---|---:|---|---|---|
| `idskip` | 0.86× | none (site index → offset is an array lookup) | none | none |
| `hybrid/3+has…` | 0.84× | every inherited site of every copy span | 1 per site | per member and slot: 1 byte per base ID value, ≤ 176 KB here (2 bits would do: ≤ 44 KB) |
| `flags+has…tgt` | 3.27× | same | same | + 32 KB `tgt` bitset per member |
| `flags…role…` | 3.27× | same | same | + a role byte per base ID position: up to 2.75 M positions in one Wicked block, about 25% on top of the 4-byte positions already held, or a per-instruction framing walk of every base |

- The decoder already walks every inherited ID site of every copy span in
  `InheritIds`, to build the member's derived positions. The site walk and
  the history store can share that loop. The store is a random-access byte
  write into a table of `max_id + 1` bytes. Over the 30 traces, that is 9.7 M
  stores against 2.3 M baseline position symbols. Only 4.7% of sites are in
  slots without a remap table, where the remap loop does not touch them
  already.
- The flag schemes put one range-decoder decision on each of 7.0 M sites in
  patched spans, against 2.3 M baseline symbols. That is a serial
  dependency on the decode path, which v2 otherwise keeps near memcpy speed
  (`format-arxp.md` §6). The hybrid and `idskip` code fewer symbols than the
  baseline.
- The encoder needs the same history and site lists. Coding costs nothing
  extra beyond that.

## Caveats

- **Planner interaction is not modelled.** The encoder chose spans, remap
  tables and patches under the baseline position costs. Cheaper ID-site
  patches would shift the trade-off between remap overrides and patches,
  and between span cuts and patches. The real gain could be larger or
  smaller.
- **The gain is concentrated.** Wicked accounts for most of the aggregate.
  The per-trace median for the hybrid is 0.33%.
- **Signalling is approximate.** One direct mode bit per block with delta
  members. The range coder's flush is assumed unchanged. A real format
  could make the coding unconditional and drop the bit (about 1 byte per
  pack).
- **Adaptation is the arixv `Prob` schedule only.** No mixing or two-rate
  models were tried.
- **Patch values are kept at baseline.** The [`patch-learned`](arxp-trace.md)
  value predictor keys on the same (member, base value) state, so a
  combined design would share the history table. The gains were not
  measured together.

## Reproduce

```bash
cmake -S . -B build/research -DCMAKE_BUILD_TYPE=RelWithDebInfo -DARIXV_BUILD_RESEARCH_PACK=ON
cmake --build build/research -j4 --target arixv_arxp_patch_pos arxp_patch_pos_test
build/research/arxp_patch_pos_test --golden-dir tests/golden
D=/home/esw/dev/arix-v/build/budget-71039d5   # frozen traces, read only
build/research/arixv_arxp_patch_pos --roundtrip $D/*.arxt > build/patch_pos.jsonl
python3 scripts/bench/arxp_patch_pos_summary.py build/patch_pos.jsonl --markdown
python3 scripts/bench/arxp_patch_pos_summary.py build/patch_pos.jsonl --per-trace
# Ablation on the tuning packs only:
build/research/arixv_arxp_patch_pos --schemes \
  "idskip;hybrid/3+has:hm,prev;flags+has:hm;flags+has:hm,prev,remap,gap;flags/k+has:hm,role,prev,remap,gap" \
  $(ls $D/*.arxt | grep -v -e /skia- -e /sascha_hlsl-) > build/patch_pos_tune.jsonl
```

The default scheme list is the reported set. The whole run of 30 traces ×
7 schemes, with round trips, takes about 20 s single-threaded.

## Validation

`arxp_patch_pos_test` runs in CTest in research builds. It covers the
golden v2 packs 09–13, synthetic variant families at P = 1, 4 and 8, and
any `--trace` files given. For every case it checks:

- **Baseline:** `base` reproduces the pack's three position fields exactly
  per block. Its decisions and bits equal the baseline's. The reference
  coder of every scheme also reproduces them.
- **Round trip:** all 12 test schemes, `/k`, `/3`, `+has` and all contexts
  among them, decode back from `SpanInput`s. The oracle scheme is refused
  and costs no more than `idskip`.
- **Causality:** for three cut spans k, the test changes:
  - span k's patches and every later patch (offsets and values);
  - the member's words from span k on;
  - every later member's bytes;
  - the oracle.

  Every `SpanInput` up to and including span k must stay the same. A
  deliberately leaky input, which reads the member's last word, must fail
  the same check, and it does.
- **Accounting identities:**
  - always-on net = coding saving − mode bits/8 − framing;
  - per-block costs sum to the totals;
  - `sel` ≥ always-on, framing aside;
  - `sel` ≥ −mode bits/8.
- **Spec parsing:** invalid specs are rejected.
