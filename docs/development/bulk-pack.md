# Bulk shader packs (ARXP v2): integration record

ARXP v2 (normative spec: [`format-arxp.md` §6](../format-arxp.md#6-bulk-blocks-v2))
is the production version of the cross-module copy-and-patch prototype
(`build/algorithm-review/experiments/bulk/bulk_bench.cpp`, not checked in).
This note records:
- which prototype mechanisms were kept;
- how the encoder chooses between v1 and v2;
- the measurements on real packs.

## Mechanism

Kept from the prototype:
- **ID-remap copies:** per-base run and override tables, plus additive
  patches.
- **A range-coded command stream** (ARX2's range coder, adaptive bit and γ
  models).
- **One shared ARX2-coded literal residual per block.**
- **ARX2 streams for standalone members.**

Dropped:
- **Raw-patch copies:** 3.3× larger and 4.3× slower on Wicked.
- **Varint commands:** 18–26% larger for ~10% faster decode.
- **Per-module residuals:** larger.

Changes from the prototype:
- **Exact input.** Every member's bytes are reproduced, including
  non-SPIR-V, byte-swapped and misframed modules, which become ARX2 members
  or stored blocks. Every block falls back to stored when coding does not
  shrink it.
- **Normative ID positions** (§6.2):
  - standalone members use a full grammar-driven scan, with a
    fixed-word-count fast path that is checked against the operand walk;
  - delta members derive their positions from range scans of literal
    spans plus positions inherited from their bases.

  Rescanning every base cost ~3.6 ms of 0 A.D.'s 6.5 ms decode;
  inheritance brought decode to 4.1 ms. The prototype did the same.
- **Container reuse.** v2 is version byte 2 of the ARXP container. The
  header, module table, stored blocks, two-stage API, scratch protocol and
  validation are shared with v1. For identical stage-1 layouts, v2 uses at most as much scratch as v1.
- **Bounds.** At most 16 bases per member, remap tables only for IDs below
  `2^18`, and every loop is bounded by declared sizes. Malformed payloads
  fail with `BAD_CONTAINER`/`TRUNCATED` (`pack_test` `TestBulkMalformed`,
  the bit-flip sweep, and the `pack-dec` fuzz harness).

## Version choice

| Flags | Emitted |
|---|---|
| none (`NULL` or zeroed options) / `BULK` | the smaller of v1 (same options, `FAST_DECODE` included) and v2; v2 on ties |
| `BULK_ONLY` (also with `BULK`) | v2 |
| `V1` | v1, byte-identical to the pre-v2 encoder (v1 goldens reproduce) |

Auto is the default; `V1` combined with `BULK` or `BULK_ONLY` is
`INVALID_ARGUMENT`. In the CLI these are `--format=auto|v1|v2`
(`--bulk` = auto, `--bulk-only` = v2). v1 is locked and v2 is provisional:
decoders built before v2 reject it as `UNSUPPORTED_FORMAT`, so callers that
feed them pass `V1`. The default costs the v1 encode plus the v2 encode.
In the historical tables below, "v1 default" means the v1 encoder without `FAST_DECODE`, i.e. `--v1` in the bench.

## Bounded v2 planner

For bulk encoding, the planner first writes the independent-hub layout.
It stops there if the effective width P is below eight, the budget is
100%, or there are no shared bases. Otherwise it tries three more layouts.
The input analysis, similarity order and independent ARX2 encodes are
shared. The caller still chooses the grouping, width and latency budget.

| Layout | Hub target | Chain target | Stage-2 cut weight | Stage-2 target |
|---|---:|---:|---|---:|
| Initial | P/2 | Independent | Raw bytes | P |
| 1 | P/2 | 1 | Raw bytes | P |
| 2 | P/2 | 2 | Trial work | P |
| 3 | P | 4 | Trial work | P + floor(P/2) |

The initial layout uses the existing raw-byte allowance for stage 1.
For alternatives, the memory guard replaces this allowance. A chain may
grow up to twice the initial largest raw block. The caller's nonzero
`max_block_bytes` still limits both stages, apart from indivisible modules.
Each candidate must fit within twice the original largest raw block and
twice the original scratch requirement from `arixv_pack_inspect`. These
are limits on the chosen layout. They do not bound encoder allocations
or the decoder's per-job private heap.

For each final block, count raw bytes plus 15 times the ARX2 root and
residual bytes before entropy coding. Simulate list scheduling with a
barrier at 1, 4, floor(P/2) and P workers. Compare the worst ratio to
the initial layout across those widths, rounded up to whole percent.
Try largest-raw-block-first and largest-work-first stage-2 dispatch.
Write the better order to the pack, keeping raw order on ties.

Keep the smallest eligible pack, retaining the earlier choice on ties.
A candidate saving at least 5% may use the full `latency_budget_pct`
relative to the initial layout. Below 5%, scale the extra allowance
linearly, rounding savings down to tenths of a percent and allowance
down to whole percentage points. At the default 150%, a 1% saving
allows up to 10% more estimated work. This heuristic avoids spending
the full allowance on a few bytes. In an early test without this rule,
one SPIRV-Tools pack saved 12 bytes for 47.5% more estimated work.
Timing never participates in selection.

### Comparing initial and selected layouts

```bash
for list in corpus/packs/*.list; do
  for mode in --initial-layout --profile-blocks; do
    taskset -c 0-15 build/release-lto/arixv_pack_api_bench \
      --bulk-only "$mode" --parallelism 8,16 --workers 4,8,16 --runs 7 \
      --id "$(basename "$list" .list)" -- @"$list" || exit 1
  done
done > build/planner-pairs.jsonl
python3 scripts/bench/pack_partition.py --planner build/planner-pairs.jsonl
```

The script independently checks size, scratch, largest block and work
limits from the JSON counters. Its work and slowest-job columns describe
stage 2. Worker timings include both stages. The initial timing uses the
internal encoder with counters. The production timing uses the public
encoder followed by an untimed replay that must reproduce the bytes.

### Production comparison

At the default 150% setting, seven passes per layout, the public encoder
and the forced initial layout both round-tripped in all 56 cases on each
host. Pack fingerprints (FNV-1a), block counters, scratch and largest
block matched across CPUs. The first ten packs are the sweep corpus.
For an additional check, group `corpus/manifest.tsv` by source in file
order, excluding SHA-256 hashes present in any of the ten packs. This
leaves 142 smol-v, 353 SPIRV-Database, 88 SPIRV-Tools and 491 Vulkan
Samples modules. Those groups informed the proportional savings guard,
so they are no longer an independent test of the final policy.

| Packs | P | Smaller | Total bytes | Ryzen encode | Jetson encode |
|---|---:|---:|---:|---:|---:|
| Original ten | 8 | 7/10 | −1.33% | 2.70× | 2.55× |
| Original ten | 16 | 4/10 | −7.83% | 2.99× | 3.03× |
| Additional four | 8 | 1/4 | −0.66% | 3.13× | 2.64× |
| Additional four | 16 | 0/4 | unchanged | 3.54× | 3.49× |

These are ratios of summed bytes and summed encode times. Decode times
are the best of seven runs on each host. At P=16, median full decode
time on the original ten changed by +0.2% on 16 Ryzen workers and −0.7%
on four Jetson workers. Individual tradeoffs were larger. Wicked went
from 639,247 to 551,238 bytes with 31.5% more time on 16 Ryzen workers
and 0.5% more on four Jetson workers. ANGLE saved 11.5% but took 47.6%
longer on eight Ryzen workers. Short timings vary even for unchanged
outputs. The search costs bake time even when the original layout wins.

## Time-weighted post-remap span planning

After `BuildRemap` builds each base's ID remap table, `Matcher::Plan` refines
the greedy copy spans against the exact post-remap differences on target
instruction boundaries:

1. **Edge extension:** extend each copy span forward and backward across
   adjacent literal instructions while the cumulative gain stays within a
   bounded drawdown.
2. **Gap bridging:** coalesce touching same-base copy spans and merge
   equal-word-count literal gaps between two same-base copy spans when patching
   the gap is cheaper than cutting and restarting the copy span.
3. **Cut DP:** run a two-state dynamic program over each patched copy span to
   cut dense-patch instructions into the shared ARX2 residual when residual
   coding beats patching, pruning any base slots whose spans are all cut.

Every decision uses deterministic integer arithmetic in milli-bytes plus a
time-weight term derived from `latency_budget_pct` (`time_w = 0` for budgets
`>= 200`, scaling linearly to `4` at the default `150` and `8` at `100`).
Each avoided residual word saves `max(550, bpw * 135 / 100)` milli-bytes plus
`60 * time_w` work units (matching the 16:1 block work model), while each
patch pays an estimated range-coded byte cost (`PatchBytesMb`) plus
`PatchWork * time_w` (`25` units for a repeated delta, `60` for small deltas,
rising with bit width for larger deltas). No format, decoder or public API
changes are required.

### Comparing legacy and refined span planning

```bash
for list in corpus/packs/*.list; do
  for mode in legacy auto; do
    taskset -c 0-15 build/release-lto/arixv_pack_api_bench \
      --bulk-only --initial-layout --span-plan "$mode" \
      --parallelism 1,8,16 --workers 1,4,8,16 --runs 9 \
      --id "$(basename "$list" .list)" -- @"$list" || exit 1
  done
done > build/span-plan-pairs.jsonl
```

Across the ten corpus packs (Ryzen 9 5950X, Release + LTO, median of three
alternating nine-run passes), isolating span planning (`--initial-layout`)
against the legacy greedy planner (`--span-plan legacy`, byte-identical to
parent commit `3038fd2`) gave:

| Mode | P | Smaller | Total bytes | Sum encode | Median w1 | Median w4 | Median w8 | Median w16 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Isolated (`--initial-layout`) | 1 | 9/10 | −2.04% | +1.5% | −2.4% | −2.4% | −2.5% | −2.3% |
| Isolated (`--initial-layout`) | 8 | 9/10 | −1.73% | +1.2% | −3.2% | −1.6% | −2.7% | −2.9% |
| Isolated (`--initial-layout`) | 16 | 10/10 | −1.25% | +0.8% | −1.8% | −1.6% | −1.5% | −2.2% |
| Production (`--profile-blocks`) | 1 | 9/10 | −2.04% | +1.4% | −1.2% | −2.4% | −2.5% | −2.7% |
| Production (`--profile-blocks`) | 8 | 9/10 | −2.51% | +2.5% | −1.6% | −1.3% | +3.6% | +1.0% |
| Production (`--profile-blocks`) | 16 | 10/10 | −1.77% | +1.7% | −4.1% | −1.9% | +0.9% | +0.7% |

On Wicked at `P = 16` production, full pack size fell from 551,238 to 536,305
bytes (−2.71%) with 16-worker decode improving from 16.48 to 15.28 ms (−7.3%).
At `P = 8` production, Wicked's smaller chained candidate entered the 150%
latency allowance (`4/8 -> 1/8`), reducing size from 578,907 to 556,667 bytes
(−3.84%) with 1-worker decode −10.5% and 8/16-worker decode +7.5%/+10.2%.
The only size increase across all 30 isolated pack×P cases was `quake3e`
(+6 B at `P = 1`, +24 B at `P = 8`; −50 B at `P = 16`).

## Measurements before the bounded planner

Conditions:
- AMD Ryzen 9 5950X (16C/32T), Linux 7.0.0-44;
- `amd-pstate-epp` with the `powersave` governor and boost on;
- `release` preset (Release + LTO);
- `arixv_pack_api_bench`, run under an exclusive
  `flock /tmp/arixv-neon-experiments-perf.lock`;
- packs from `corpus/packs/*.list`.

Every row decodes byte-exact through both the two-stage and single-call
paths (`verified: true`). Sizes are complete pack bytes. Times are medians
(11 runs; Wicked 7).

### Single core

These runs are pinned to CPU 2 (`taskset -c 2`) with `parallelism 1` and
one worker. "Decode" is the two-stage API path; single-call
`arixv_pack_decode` is within 1%.

| Pack | Raw | v1 default | v1 FAST_DECODE | v2 | `BULK` picks | v1 decode | FAST decode | v2 decode | ARX2 per module |
|---|---:|---:|---:|---:|---|---:|---:|---:|---:|
| 0ad | 1,720,380 | 59,525 | 60,060 | **31,384** | v2 (−47.3%) | 35.08 ms | 23.62 ms | **3.62 ms** | 24.74 ms |
| wicked | 21,655,344 | 762,086 | 777,662 | **483,185** | v2 (−36.6%) | 433.4 ms | 319.8 ms | **61.2 ms** | 330.6 ms |
| angle | 449,396 | 20,333 | 20,556 | **17,295** | v2 (−14.9%) | 9.55 ms | 7.36 ms | 1.74 ms | 7.63 ms |
| quake3e | 238,516 | 8,744 | 8,968 | **8,433** | v2 (−3.6%) | 4.54 ms | 3.61 ms | 0.90 ms | 4.57 ms |
| sascha_slang | 929,376 | 67,587 | 69,031 | **66,050** | v2 (−2.3%) | 20.58 ms | 17.16 ms | 6.53 ms | 15.75 ms |
| sascha_hlsl | 774,056 | **58,234** | 59,430 | 62,815 | v1 | 17.91 ms | 15.07 ms | 6.66 ms | 13.30 ms |
| sascha_glsl | 877,720 | **64,487** | 65,840 | 70,019 | v1 | 20.46 ms | 17.42 ms | 7.51 ms | 15.23 ms |
| lumos | 1,227,204 | **80,111** | 81,356 | 85,665 | v1 | 23.22 ms | 19.18 ms | 10.36 ms | 18.84 ms |
| skia | 912,104 | **59,584** | 60,895 | 69,547 | v1 | 21.29 ms | 17.91 ms | 8.08 ms | 14.65 ms |
| xenia | 1,168,876 | **45,164** | 45,270 | 59,078 | v1 | 22.57 ms | 15.49 ms | 4.95 ms | 21.00 ms |

- **0 A.D. and Wicked:** v2 is 47% and 37% smaller than default v1. It
  decodes 6.5× and 5.2× faster than FAST_DECODE on one core, and 6.8× and
  5.4× faster than ARX2 per module. Both match the prototype: 31,363 B and
  483,608 B.
- **Size regressions** (Xenia +31% the worst, then Skia, sascha_glsl/hlsl
  and Lumos): `BULK` keeps v1 for these packs, at v1 size and speed.
  `BULK_ONLY` still decodes 2–3× faster than FAST_DECODE there, for
  callers who prefer speed.
- **Encode, single thread:**

  | Pack | v1 | v2 | `BULK` |
  |---|---:|---:|---:|
  | 0ad | 170 ms | 70 ms | 222 ms |
  | Wicked | 4.29 s | 0.90 s | 5.17 s |

### Multi-worker

These runs use physical cores 0–15 (`taskset -c 0-15`, SMT siblings idle).
A pool runs the two-stage schedule: reset, stage-1 jobs, join, stage-2
jobs. "ARX2 per module" decodes every module as an independent job on the
same pool.

| Pack | Mode | P | Pack bytes | S1/S2 blocks | 1 worker | 4 workers | 8 workers | 16 workers | ARX2 per module, 16 workers |
|---|---|---:|---:|---|---:|---:|---:|---:|---:|
| 0ad | v1 FAST | 8 | 62,345 | 4/16 | 22.53 | 7.32 | 3.86 | 3.69 | 2.53 |
| 0ad | v2 | 1 | 31,384 | 0/1 | 3.65 | 3.66 | 3.65 | 3.66 | 2.34 |
| 0ad | v2 | 8 | 43,025 | 4/8 | 5.14 | 2.04 | 1.78 | 2.08 | 2.34 |
| 0ad | v2 | 16 | 50,852 | 8/16 | 6.19 | 2.01 | 1.48 | **1.40** | 2.34 |
| wicked | v1 default | 8 | 808,249 | 4/16 | 410.9 | 122.0 | 66.6 | 38.1 | 25.2 |
| wicked | v1 FAST | 8 | 825,943 | 4/16 | 303.3 | 89.7 | 50.4 | 39.0 | 30.0 |
| wicked | v2 | 1 | 483,185 | 0/1 | 64.7 | 67.3 | 67.2 | 65.9 | 30.8 |
| wicked | v2 | 8 | 578,907 | 4/8 | 66.9 | 25.5 | 19.3 | 20.0 | 30.8 |
| wicked | v2 | 16 | 639,247 | 8/16 | 80.8 | 26.8 | 16.9 | **15.8** | 30.8 |
| xenia | v1 FAST | 8 | 73,533 | 4/17 | 18.52 | 5.25 | 3.39 | 3.04 | 2.44 |
| xenia | v2 | 8 | 73,708 | 4/8 | 6.26 | 2.49 | 2.36 | 2.65 | 2.06 |
| xenia | v2 | 16 | 114,494 | 8/16 | 11.62 | 3.40 | 2.11 | 2.15 | 2.06 |

All times are in ms.

- **v2 scales with workers through the real two-stage API.** On Wicked at
  `P = 16`, v2 decodes in 15.8 ms on 16 workers against 39 ms for v1
  FAST_DECODE, and is 24% smaller. On 0 A.D. it takes 1.4 ms against
  3.7 ms.
- **The cost of parallel layout:**
  - splitting blocks removes copy sources, so a v2 pack grows with `P`:
    0 A.D. goes from 31 KB to 51 KB, which is still smaller than any v1
    pack;
  - latency is bounded by the slowest stage-1 job plus the slowest
    stage-2 job. For Wicked v2 those are 3.9 + 13.2 ms at `P = 8` and
    4.9 + 7.7 ms at `P = 16`.

  On Xenia at `P = 8`, v1 and v2 are within 0.8%, and `BULK` keeps v1
  (73,100 B).
- **The `P` trade-off.** One-worker latency rises with `P`, because of
  stage-1 publication into scratch and smaller blocks. A caller that
  decodes on one thread should encode with `parallelism 1`.

## Reproduction

```bash
cmake --preset release && cmake --build --preset release -j
cd /path/to/arix-v   # the corpus lists are relative to the checkout
B=build/release/arixv_pack_api_bench   # from the worktree under test
# single core
flock -x /tmp/arixv-neon-experiments-perf.lock \
  taskset -c 2 $B --id 0ad --parallelism 1 --workers 1 --runs 11 --bulk \
  -- @corpus/packs/0ad.list
# multi-worker
flock -x /tmp/arixv-neon-experiments-perf.lock \
  taskset -c 0-15 $B --id wicked --parallelism 1,8,16 --workers 1,4,8,16 \
  --runs 7 --bulk-only -- @corpus/packs/wicked.list
```

Flags: `--v1` (forced v1), `--fast-decode`, `--bulk` or `--bulk-only`; with
none of `--v1`/`--bulk`/`--bulk-only` the library default (auto) applies.
Measurements before the default changed used no flag for v1; use `--v1` now.

### Block cost profiles

Run from the checkout root after building `arixv_pack_api_bench` with
`cmake --preset release-lto && cmake --build --preset release-lto --target arixv_pack_api_bench -j`:

```bash
for list in corpus/packs/*.list; do
  taskset -c 0-15 build/release-lto/arixv_pack_api_bench \
    --profile-blocks --bulk-only --parallelism 1,8,16 --workers 1,4,8,16 \
    --runs 5 --id "$(basename "$list" .list)" -- @"$list" || exit 1
done > build/block-profile.jsonl
```

`--profile-blocks` is a benchmark option, not an encoder setting. It requires
`--bulk-only`. An untimed internal replay must match the public encode byte for
byte. Its block counters follow container order, including the stage-2 sort.
`header_bytes` plus all `payload_bytes` equals `pack_bytes`. Coded payloads
include framing in addition to compressed root, command and residual bytes.
`root_raw_bytes` counts whole ARX2 inputs, `residual_words` excludes the
synthetic header and `copy_bytes` counts delta copy spans, not duplicates.
Stored blocks report no discarded coding work.

`serial_ms` is the minimum public decode time for that block over `--runs`
serial passes. The scheduling model uses those minima, not concurrent job
times. For each worker count, `reset_ms`, `stage1_ms` and `stage2_ms` come
from the same fastest full run, including dispatch and joins. Use an idle
machine for latency comparisons; do not tune against a single pilot run.

`python3 scripts/bench/pack_work.py build/block-profile.jsonl` (NumPy)
fits nonnegative costs for entropy words (`root_raw_bytes / 4 + residual_words`),
all other output words (including duplicates and stored data), and a fixed
cost per block. Add `--test build/profile-jetson.jsonl` to score the same
layouts on another machine. Each prediction excludes the entire pack from
training. Fixed ratios fit only a time scale. Repeated profiles use the
median of the per-run minima.

On 10 packs at P = 1, 8, 16 (369 blocks, one worker pinned to CPU 2,
seven passes), the Ryzen 9 5950X SIMD fit transferred as follows. Compare
blocks within a stage, pack and P only when the slower took >1.1 times as
long. Peak hits count stages where the predicted slowest block took at
least 90% of the true maximum, excluding single-block stages.

| Target | Raw words | Ryzen fit | Fixed 16:1 | Peak hits (16:1) |
| --- | ---: | ---: | ---: | ---: |
| Ryzen SIMD | 63.2% | 98.0% | 98.0% | 37/40 |
| Ryzen scalar | 62.5% | 98.7% | 98.7% | 38/40 |
| Jetson AGX ARM64 | 62.5% | 98.0% | 98.0% | 38/40 |

The post-hoc 16:1 score is `raw_words + 15 * entropy_words`. Ratios from
8:1 to 32:1 changed pair accuracy by less than 0.4 percentage points.
Do not treat the Ryzen fit as a timer: absolute errors summed to 70% of
total measured time on Jetson. These are serial rankings of existing
blocks, not evidence of parallel speedup after repartitioning.

### Two-pass stage-2 experiment

The benchmark's `--two-pass` implies `--profile-blocks` and requires
`--bulk-only`. It keeps stage 1 and its published bases, walks the same
similarity order, and uses the same largest-raw-block-first dispatch order.
The first stage-2 encode scores each member as raw bytes plus 15 times its
ARX2 root or residual bytes. Stored blocks revert to raw bytes. The second
pass applies the usual greedy cuts to these costs, still enforcing the raw
byte cap. P is a target. For example, 0 A.D. at P=16 went from 16 blocks
to 13. The final encode reuses cached ARX2 blobs and recomputes deltas
with the new base availability. Only final blocks enter the profile.

```bash
for list in corpus/packs/*.list; do
  for mode in --initial-layout --two-pass; do
    taskset -c 0-15 build/release-lto/arixv_pack_api_bench "$mode" \
      --bulk-only --parallelism 8,16 --workers 4,8,16 --runs 7 \
      --id "$(basename "$list" .list)" -- @"$list" || exit 1
  done
done > build/part-ryzen.jsonl
python3 scripts/bench/pack_partition.py build/part-ryzen.jsonl
```

Supply additional files from the same host as extra arguments for repeated
runs. The script takes the median per layout before computing percentage
changes. Negative means smaller or faster. Work and slowest serial job
refer to stage 2. Worker columns include the complete two-stage decode.
Peak is private heap for the largest allocation peak of any one job.
Encode time is approximate. The original experiment timed the public baseline and
an internal two-pass encode. The reproduction command now uses the
internal encoder for both layouts to isolate the cut policy.

On 10 packs at P=8 and 16, all profiles verified and both machines
agreed on pack sizes and block counters. Ryzen 5950X ran twice in opposite
mode orders, Jetson AGX once on CPUs 0–3 with four workers. Each entry
below is a median change across 20 paired layouts, using the fastest of
seven full decodes per run.

| Host | Encode | Slowest stage-2 job | 4 workers | 8 workers | 16 workers |
|---|---:|---:|---:|---:|---:|
| Ryzen | +31.0% | −25.6% | −8.5% | −14.5% | −16.6% |
| Jetson | +14.8% | −30.0% | −10.9% | — | — |

Median pack size fell 0.7%. Total estimated stage-2 work rose 0.2%
while the heaviest block's estimated work fell 29.2%. At four workers
17 of 20 layouts ran faster on each host. There are important exceptions.

- Lumos P=8 gained a block with 129,824 root bytes and 6,176 residual
  words. Maximum work rose 38%, pack size rose 8.9%, and four-worker
  latency rose 12.5% on Ryzen and 6.9% on Jetson.
- Wicked P=16 saved 0.5% in bytes and 15.5% in Ryzen 16-worker latency,
  but peak private heap for one job rose from 2,077,010 to 3,942,066 bytes.

A separate contention probe repeated Wicked, 0 A.D., Xenia and Skia
once per mode with a busy loop pinned to each even CPU in the benchmark
affinity mask. Four-worker median latency fell 5.8% on Ryzen and 2.6%
on Jetson. On Jetson, 0 A.D. P=8 took 25.5% longer despite its slowest
serial stage-2 job taking 63.5% less time. Treat these single runs as
sensitivity checks. A static cost model cannot predict descheduling.

Keep the baseline as a candidate. Requiring both a smaller or equal pack
and lower maximum final stage-2 work would select 14 of 20 candidates.
Of those, 13 improved four-worker latency on Ryzen and 12 on Jetson.
This retrospective check still misses regressions. Evaluate final block
scheduling across worker counts and check memory before adopting a policy.

### Stage-1 chain sweep and candidate evaluation

`--sweep` is an offline benchmark mode for `--bulk-only`. A row is one
verified encode, with the independent-hub layout first. At P=16 the sweep
tries 38 layouts. It varies the hub target (0, P/2, P, 2P), independent
roots or 1, 2, 4, 8 target chains, and raw or two-pass stage-2 cuts. It
skips chain targets at least as large as the hub target. For independent
P/2 hubs and P hubs in four chains it also tries 1.5P and 2P stage-2
blocks. This is a bounded sample of the search space. Support, the
quarter-of-members limit and the stage-1 byte limit still apply. Consult
the actual block counts. Different requests can produce identical layouts.

The benchmark measures index order and descending final stage-2 work
(`work_ms`) on the same pack. It alternates which order runs first and
checks the decoded bytes for both orders on the first pass. Stage 1 always
runs in index order. A job system can dispatch by work in this experiment
because the benchmark has the encoder profile. A production encoder could
write the stage-2 blocks in that order. No new public options or pack
fields are needed.

```bash
for list in corpus/packs/*.list; do
  taskset -c 0-15 build/release-lto/arixv_pack_api_bench \
    --bulk-only --sweep --parallelism 16,8 --workers 4,8,16 --runs 5 \
    --id "$(basename "$list" .list)" -- @"$list" || exit 1
done > build/sweep-ryzen.jsonl
python3 scripts/bench/pack_frontier.py build/sweep-ryzen.jsonl > build/frontier.jsonl
python3 scripts/bench/pack_frontier.py build/sweep-ryzen.jsonl --summary
python3 -m unittest tests/pack_frontier_test.py
```

The evaluator also accepts one paired two-pass profile file. Use a separate
input file for each host, repetition and encoder budget. For each pack and
P it reports all candidates, predicted and observed size/latency frontiers,
and the smallest eligible candidate at each budget. The baseline is always
available. Selection uses only counters from the final encode.

- Score each block in bytes as above. List-schedule both stages separately
  on 1, 4, P/2 and P workers (clamped to P), then sum the stage times.
  Take the worst ratio to the baseline across widths. The evaluator's
  `--budgets 100 110 125 150` allow 0%, 10%, 25% and 50% predicted slowdown.
  These are relative to baseline work, separate from the encoder's
  `--budget` parameter that limits raw stage-1 bytes.
- The experimental `--memory-pct 200` guard limits largest raw block and
  scratch separately to twice baseline. With zero baseline scratch this
  excludes shared hubs. Neither measure bounds all private allocations.
  Report measured per-job peak separately and never use it for selection.
- The observed frontier uses the worst full-decode ratio across measured
  worker counts on that host. A miss means the selected layout exceeded
  the budget at any measured width. The observed minimum (`oracle_bytes`)
  is optimistic because it picks among many noisy timings. It only covers
  tested layouts. The work model omits dispatch costs, cache interference
  and contention.

#### Sweep results

The default sweep covered ten packs with 34 requests at P=8 and 38 at
P=16 on Ryzen 5950X (five passes, 4/8/16 workers), plus P=16 on Jetson
AGX (three passes, four workers). At the default 2× memory guard, the
following percentages compare total pack bytes and median decode times
against each pack's public bulk baseline. Miss counts use all measured
widths, including 16 workers for P=8.

| Ryzen P | Allowed slowdown | Total bytes | 4 workers | 8 workers | 16 workers | Misses |
|---:|---:|---:|---:|---:|---:|---:|
| 8 | 0% | −0.98% | −3.6% | −11.3% | −8.1% | 2/10 |
| 8 | 10% | −1.44% | −3.6% | −4.9% | −4.4% | 3/10 |
| 8 | 25% | −1.56% | −2.8% | −0.3% | −1.4% | 0/10 |
| 16 | 0% | −1.31% | −1.2% | 0.0% | −1.4% | 2/10 |
| 16 | 10% | −1.38% | −0.5% | 0.0% | −3.4% | 1/10 |
| 16 | 25% | −5.34% | −1.6% | +3.6% | +0.6% | 1/10 |

All 380 P=16 profiles matched between hosts on pack size, block counters,
scratch and largest block. All 40 layout and dispatch choices matched.
On Jetson at 0%, 10% and 25% allowed slowdown, median four-worker time
changed by 0.0%, −1.7% and −2.0% with 2, 0 and 0 misses respectively.

Xenia P=16 shows the risk of interpreting these budgets as guarantees.
The 25% choice predicted +1.3% worst slowdown. At 16 workers it measured
+38.8%, then −8.9% on a repeat with 11 passes. The repeat's worst case
was +13.2% at eight workers. Keep the baseline available and validate
decisions with repeated runs before shipping a selector.

A retrospective `--shortlist` scores four existing rows per pack. These
are the baseline, P/2 hubs in one target chain with raw cuts, P/2 hubs
in two target chains with work cuts, and P hubs in four chains with
work cuts targeting 1.5P blocks. At 25% it saved 5.22% at P=16 and
1.20% at P=8. Summed encode timings were 4.72× and 4.76× baseline
respectively, before sharing any work across candidates. This is a subset
chosen after viewing results on these packs. It needs independent validation.

#### Stage-1 byte limit

A separate Ryzen run used `--budget 400 --parallelism 16` on Wicked,
0 A.D., Xenia and Skia. On Wicked the default 150% encoder budget split
16 hubs targeting four chains into six blocks (611,819 bytes with raw
cuts). At 400% the same request gave four blocks and 574,136 bytes.
The earlier temporary rescan experiment reported 558,548 bytes. Treat
that historical number as a reference because the encoder has also changed.

With `--memory-pct 250 --budgets 110`, the relaxed sweep selected eight
Wicked hubs in a single chain with work cuts. Size fell from 639,247 to
545,090 bytes (−14.7%). Full decode changed by −6.0%, +2.6% and +7.9%
at 4, 8 and 16 workers respectively. Scratch stayed near 2.92 MB, but
largest block grew from 1.34 to 3.07 MB and peak private heap from
2.08 to 3.94 MB. The 2× guard correctly excludes this candidate.
Across those four packs the 2.5× guard saved 15.21% in total at 10%
allowed slowdown, with one miss (Skia at +11.0%). This smaller sample
and looser resource limit should be evaluated separately from the main
sweep.

### Post-remap span planning and calibration

After `BuildRemap` fixes each base slot's ID remap table (keeping the
pre-remap greedy matcher unchanged so remaps are not polluted by noisy
matches), `Matcher::Plan` refines the chosen copy spans in three focused
helpers (`src/pack_bulk_encode.cpp`):

1. `ExtendCopySpanEdges`: extends each copy span forward and backward on
   target instruction boundaries when patching beats ARX2 residual coding,
   tracking true leftward inter-patch skips in backward extension (not a
   fixed `skip = 1`).
2. `BridgeAndCoalesceSpans`: coalesces touching same-base spans and bridges
   equal-word gaps between same-base spans when patching the gap beats
   interior framing (`split_cost`) plus residual words.
3. `CutDensePatchSpans`: runs a 3-state instruction-boundary DP (`P` prefix
   cut, `C` kept copy, `I` interior/suffix cut) that decouples kept-span
   patch state from cut instructions, resets patch `skip` at fresh copy
   spans (`P->C`, `I->C`), and carries per-base-slot `pdelta` across spans.
   `PruneUnusedBases` then drops any base slot whose spans were all cut.

#### Calibration with `arxp_trace`

`scripts/bench/arxp_span_calibration.py` compares the planner's deterministic
integer milli-byte estimates (`PatchPosBytesMb`, `PatchValBytesMb`,
`MakeSpanPricing`) against traced command-stream adaptive model bits
(`model`, decoder-available) and emitted pack bytes (`actual`), keeping the
standalone-ARX2 `bpw` residual estimate (`oracle`) separate from
decoder-available quantities:

```bash
# Build arixv_arxp_trace with research support enabled
cmake -S . -B build/research -DCMAKE_BUILD_TYPE=Release -DARIXV_BUILD_RESEARCH_PACK=ON
cmake --build build/research --target arixv_arxp_trace -j
# Run from the checkout containing corpus/packs/*.list (or point B/OUT at your worktree)
mkdir -p build/traces_cal2
for p in 0ad angle lumos quake3e sascha_glsl sascha_hlsl sascha_slang skia wicked xenia; do
  for m in legacy size tw4; do
    build/research/arixv_arxp_trace capture --parallelism 1 --span-plan "$m" \
      --oracle=standalone -o "build/traces_cal2/${p}-p1-${m}.arxt" \
      -- "@corpus/packs/${p}.list" || exit 1
  done
done
python3 scripts/bench/arxp_span_calibration.py \
  --trace-bin build/research/arixv_arxp_trace --model calibrated \
  build/traces_cal2/*-p1-size.arxt
```

Across all 10 packs at `P = 1` (`164k` patches under calibrated `size`):

| Quantity | Uncalibrated (`2844237`) | Calibrated | Traced `model` / `actual` |
|---|---:|---:|---:|
| Total patch mean (mB/patch) | 1,100 (+246 bias) | 882 (+9 bias) | 873 (`model`) |
| Total patch MAE (mB/patch) | 352 | 220 (−38%) | — |
| `skip = 0` / `1..3` / `4..15` / `64+` (mB) | 250 / 525 / 692 / 1,279 | 180 / 337 / 706 / 1,648 | 182 / 281 / 719 / 1,655 |
| `same_delta` / `diff_delta` value (mB) | 125 / 1,396 | 65 / 1,094 | 67 / 1,129 |
| Interior split framing (`lit + copy_off`, mB) | 3,200 | 3,950 | 3,974 (`model`) |
| Residual cost (`wicked` / `0ad` / `lumos`, mB/word) | 684 / 694 / 726 (`oracle`) | 633 / 643 / 672 (`oracle`) | 626 / 657 / 670 (`actual`) |

First-in-span `pdelta` carryover from earlier spans of the same base slot hits
`same_delta` on 4.9% of spans overall (up to 8.0% on `sascha_hlsl` and 6.9% on
`angle`). Tracking actual leftward skips in backward extension avoids the
fixed-`skip = 1` bias (275 mB vs 719–1,655 mB for `skip >= 4`).

Known approximation limitations:
- Static cost curves cannot capture per-block range-coder adaptation (`skip
  1..3` remains +56 mB high; rare 17..31-bit deltas at <1% frequency remain
  −356 mB low).
- The `bpw` residual estimate is an encoder-side oracle based on standalone
  ARX2 compression; shared-block residual coding differs from standalone ARX2
  (+11–18% overestimate on Sascha/Xenia, −9..−21% underestimate on Quake3e/ANGLE).

#### Separating post-remap refinement from time weighting

Three cyclic-rotated passes (`legacy`, `size` [`time_w = 0`], `tw4`
[`time_w = 4`, `delta_time = false`], all holding the layout budget at the
default `150%`, 9 decode runs per point, Release+LTO pinned to cores 0–15)
across all 10 packs at `P = 1, 8, 16` isolate post-remap refinement from time
weighting under both `--initial-layout` (fixed layout) and `--profile-blocks`
(production 4-layout planner):

```bash
cmake --preset release-lto && cmake --build --preset release-lto --target arixv_pack_api_bench -j
mkdir -p build/bench_cmp2
B=build/release-lto/arixv_pack_api_bench
for mode_flag in --initial-layout --profile-blocks; do
  tag=$([ "$mode_flag" = --initial-layout ] && echo iso || echo prod)
  for r in 1 2 3; do
    case "$r" in
      1) order="legacy size tw4" ;;
      2) order="size tw4 legacy" ;;
      3) order="tw4 legacy size" ;;
    esac
    for m in $order; do
      for list in corpus/packs/*.list; do
        flock -x /tmp/arixv-neon-experiments-perf.lock \
          taskset -c 0-15 "$B" "$mode_flag" --bulk-only --span-plan "$m" \
          --parallelism 1,8,16 --workers 1,4,8,16 --runs 9 \
          --id "$(basename "$list" .list)" -- "@$list" || exit 1
      done > "build/bench_cmp2/${tag}_${m}_r${r}.jsonl"
    done
  done
done
```

All 540 encodes verified byte-exact and deterministic across repetitions:

| Scope & P | `legacy` bytes | `size` (`tw=0`) | `tw4` (`tw=4`) | `size` vs `tw4` | `size` enc | `size` med dec (w=P) | `size` vs `tw4` med dec |
|---|---:|---:|---:|---:|---:|---:|---:|
| Isolated `P=1` | 953,471 | 931,488 (−2.31%, 9/10) | 935,326 (−1.90%, 9/10) | −0.41% (10/10) | +1.4% | −1.86% | +0.41% |
| Isolated `P=8` | 1,129,128 | 1,105,926 (−2.05%, 9/10) | 1,109,640 (−1.73%, 9/10) | −0.33% (9/10) | +4.2% | −1.76% | −1.17% |
| Isolated `P=16` | 1,286,361 | 1,267,398 (−1.47%, 10/10) | 1,271,394 (−1.16%, 8/10) | −0.31% (9/10) | −1.5% | −5.08% | −1.35% |
| Production `P=1` | 953,471 | 931,488 (−2.31%, 9/10) | 935,326 (−1.90%, 9/10) | −0.41% (10/10) | −0.5% | −2.14% | +0.44% |
| Production `P=8` | 1,114,141 | 1,082,995 (−2.80%, 8/10) | 1,087,066 (−2.43%, 8/10) | −0.37% (9/10) | +13.2% | −0.89% | −0.17% |
| Production `P=16` | 1,185,582 | 1,161,844 (−2.00%, 10/10) | 1,168,499 (−1.44%, 8/10) | −0.57% (9/10) | +9.1% | −0.21% | +0.10% |

Key findings behind the production default:
- Almost all of the decode speedup over `legacy` (−1.4% to −5.1% across
  workers in isolated mode) comes from post-remap span refinement itself, not
  from `time_w = 4`.
- Once costs are calibrated, `size` (`time_w = 0`) beats `tw4` on 28/30
  isolated cases and 28/30 production cases, with median decode time within
  noise (±0.1–0.5% vs 3–14% inter-rep turbo jitter).
- Production layout switches vs `legacy`: on `wicked P=8`, both `size`
  (−4.20%, 554,594 B) and `tw4` (−4.03%, 555,591 B) switch `4/8 -> 1/8`
  within the 150% budget (+10.9% at 8 workers, while isolated `4/8` is
  −1.97% faster). On `sascha_glsl`, `size` preserves `2/8` (−1.05%) and
  `2/16` (−0.38%), whereas `tw4` falls back to `4/8` (+0.54%) and `8/16`
  (+3.56%). On `sascha_hlsl P=8`, `size` falls back to `4/8` (+0.17%, +117 B)
  while `tw4` keeps `2/8` (−0.18%). High single-pack spreads (e.g., `lumos`
  P=1 bimodal 9.55/10.75 ms and `wicked` P=16 14.3% spread) reflect host
  frequency jitter rather than layout or span regressions.
- **Production default (`kSpanPlanAuto`):** uses `time_w = 0` at default
  `latency_budget_pct = 150` and above (maximum compression at bounded bake
  cost, faster decode than `legacy`), and scales `time_w` linearly from `0`
  at `150` to `8` at `100` (`(150 - max(100, budget)) * 8 / 50`) when a
  caller explicitly tightens `latency_budget_pct < 150`.

## Limitations

- **Inherited ID positions.** A delta member's ID positions (§6.2) are
  derived, not rescanned, so they can differ from a full scan. Examples: a
  literal span that starts mid-instruction, or a copied word whose value
  crosses `2^18`. This is normative and exact, but it means an ID that was
  missed is copied verbatim and patched rather than remapped. Stage-1 delta
  members publish their derived positions to stage 2 as well.
- **No overlapping outputs.** Outputs must not overlap each other or the
  input, because v2 reads earlier members back from their outputs.
- **`BULK` encode cost.** `BULK` runs both encoders. An encoder-side
  estimate could skip the losing one; it does not yet.
- **Coded block size.** The encoder stores any block above `2^31` raw
  bytes, because v2 lengths are 32-bit γ codes.
- **Hosts.** As with v1, the implementation requires a little-endian host.
