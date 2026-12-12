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
  validation are shared with v1. v2 scratch is never larger than v1's.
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
feed them pass `V1`. The default costs the v1 encode plus the v2 encode. v2
encodes 2–5× faster than v1. In the tables below, "v1 default" means the v1
encoder without `FAST_DECODE`, i.e. `--v1` in the bench.

## Measurements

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
  for mode in --profile-blocks --two-pass; do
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
Encode time is approximate. The baseline times the public encoder and
the candidate times the internal two-pass encode with profiling after
a public encode, so cache state and wrapper overhead differ.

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
