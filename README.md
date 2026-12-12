# ARIX-V — SPIR-V Arithmetic Compressor

ARIX-V (*Arithmetic Reduction Intermediate Transform - V*) is a standalone,
purely adaptive SPIR-V compressor with a thin C99/C11 public API, zero
third-party dependencies, and a lean decoder-only target (~136–189 KB) designed
for direct engine and Vulkan runtime integration.

No corpus-trained probability tables are shipped: all shipped knowledge is
derived structurally from the pinned Khronos SPIR-V specification grammars plus
a small audited set of scalar constants (`src/tuning.h`).

## Benchmarks

**Results** (2026-11-21, `scripts/bench/benchmark_spv_compressors.py`,
1,070-file decode-verified intersection of the 1,080-file corpus where all
compared tools succeed, 20 decode iterations per file, single core of an AMD
Ryzen 9 5950X; `total = Σout / Σin`; decode is MiB/s of uncompressed SPIR-V
output):

| Tool | Mean | Median | Total | Single-Core Decode |
|---|---:|---:|---:|---:|
| smol-v | 0.3865 | 0.3831 | 0.3715 | 1249.77 MiB/s |
| yari-v | 0.3395 | 0.3373 | 0.3367 | 731.30 MiB/s |
| zstd -19 | 0.3438 | 0.3330 | 0.2756 | 619.94 MiB/s |
| smol-v + zstd -19 | 0.2647 | 0.2534 | 0.1950 | 591.29 MiB/s |
| **ARIX-V (`ARX2`)** | **0.1561** | **0.1539** | **0.1249** | **73.88 MiB/s** |

*(Across the full 1,080-file corpus including big-endian modules rejected by
other tools, ARIX-V achieves `0.1252` total ratio and ~72–77 MiB/s single-core
decode via `arixv_decode_bench`.)*

- **SIMD & multi-core scaling:** rANS symbol updates use x86_64 SSE2 and
  AArch64 NEON with a portable scalar fallback (`-DARIXV_NO_SIMD`). Because
  `arixv_decode` is stateless and thread-safe, decoding a shader pack scales
  across worker threads without shared mutable state.
- **Full lossless coverage:** ARIX-V round-trips all 1,080 corpus shaders
  (including big-endian modules rejected by other tools), arbitrary non-SPIR-V
  byte streams (byte-coded or stored fallback), and SPIR-V modules using
  opcodes or enumerants from newer SPIR-V revisions.
- **Hardened decoder:** Validated container framing, bounded internal
  reservations against untrusted headers, local libFuzzer coverage-guided
  smoke harnesses (`fuzz-smoke`, `tools/fuzz/`), and CI ASan/UBSan/TSan
  verification.
- Development logs covering ratio and CPU optimization live in
  [`docs/development/performance.md`](docs/development/performance.md),
  [`docs/development/ratio.md`](docs/development/ratio.md), and
  [`docs/development/perf-post-ratio.md`](docs/development/perf-post-ratio.md).

## Integration (CMake & Source Copy)

The intended workflow is asymmetric: compress shaders offline at build time
with the `arixv` CLI (or `arixv::encoder`), and link only the lean
`arixv::decoder` target into your runtime application.

### CMake (`FetchContent` or `find_package`)

ARIX-V requires CMake ≥ 3.21 and exposes two namespaced targets:

- `arixv::decoder` — runtime decoder (`arixv_version`, `arixv_status_string`,
  `arixv_inspect`, `arixv_decode`). Built by default (`ARIXV_BUILD_ENCODER`
  defaults to `OFF` when consumed as a subproject).
- `arixv::encoder` — adds `arixv_encode_bound` and `arixv_encode` (enable with
  `-DARIXV_BUILD_ENCODER=ON`).

```cmake
include(FetchContent)
FetchContent_Declare(
  arixv
  GIT_REPOSITORY https://github.com/banahogg/arix-v.git
  GIT_TAG        v1.0.0
)
FetchContent_MakeAvailable(arixv)

target_link_libraries(my_engine PRIVATE arixv::decoder)
```

Or against an installed package (`cmake --install ...`), with optional
`COMPONENTS` verification:

```cmake
find_package(arixv REQUIRED COMPONENTS decoder)
target_link_libraries(my_engine PRIVATE arixv::decoder)
# Optional (when installed with ARIXV_BUILD_ENCODER=ON):
# find_package(arixv REQUIRED COMPONENTS decoder encoder)
# target_link_libraries(my_tool PRIVATE arixv::encoder)
```

Pure-C CMake projects (`project(app LANGUAGES C)`) work out of the box for both
`find_package(arixv)` and `FetchContent` (static and `BUILD_SHARED_LIBS=ON`):
CMake automatically propagates the C++ runtime linkage required by ARIX-V's
internal C++17 implementation (and shared installed packages do not require a
C++ compiler in a pure-C consumer). If a parent project installs its own static
library that links `arixv::decoder` via `FetchContent`, configure with
`-DARIXV_INSTALL=ON` (or consume an installed `find_package(arixv)` package).

### Direct Source-Copy Integration (No Build System Required)

Copy `include/arixv/arixv.h` and `src/` into your project and compile the six
decoder translation units with C++17 (`-Iinclude -Isrc`):

- `src/arixv.cpp`
- `src/arixv_pack.cpp`
- `src/model.cpp`
- `src/tracker.cpp`
- `src/operand_cursor.cpp`
- `src/grammar_tables.cpp`

`ARIXV_ENCODER` defaults to `0` (opt-in), so decoder-only builds need no extra
`-D` flags and only expose the decoder declarations in `arixv/arixv.h`. To
include the encoder as well, also compile `src/arixv_encode.cpp` and
`src/arixv_pack_encode.cpp` and define `-DARIXV_ENCODER=1`. To leave out
shader packs, skip both `arixv_pack*.cpp` files and define `-DARIXV_PACK=0`. Do **not** compile `src/grammar_names.cpp` into runtime
binaries — it contains diagnostic-only name tables for tests and analysis tools.

When linking static ARIX-V object files into a pure-C executable outside CMake,
link the platform C++ runtime (`-lstdc++` on GCC/libstdc++, `-lc++` on
Clang/libc++ or macOS).

## Public C API (`include/arixv/arixv.h`)

The public header is pure C99/C11 and C++ compatible, and shared builds export
strictly the `arixv_*` C symbols.

### Vulkan Zero-Copy Decode (Two-Call Pattern)

`arixv_decode` decodes directly into caller-owned memory with no extra copy.
Pass `uint32_t`-aligned storage when forwarding the result to
`VkShaderModuleCreateInfo`:

```c
#include <arixv/arixv.h>
#include <stdlib.h>

/* 1. O(1) size query from the untrusted container header. */
size_t spirv_bytes = 0;
arixv_status st = arixv_decode(blob, blob_size, NULL, &spirv_bytes, NULL);
if (st != ARIXV_STATUS_OK) {
  return handle_codec_error(st);
}
if (spirv_bytes == 0 || spirv_bytes > MAX_SHADER_BYTES ||
    (spirv_bytes % 4) != 0) {
  return handle_invalid_shader_size(spirv_bytes);
}

/* 2. Allocate uint32_t-aligned output and decode directly into it. */
uint32_t* spirv = (uint32_t*)malloc(spirv_bytes);
if (!spirv) {
  return handle_oom();
}
size_t out_size = spirv_bytes;
st = arixv_decode(blob, blob_size, spirv, &out_size, NULL);
if (st != ARIXV_STATUS_OK) {
  free(spirv);
  return handle_codec_error(st);
}

VkShaderModuleCreateInfo ci = {
  .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
  .codeSize = out_size,
  .pCode = spirv,
};
```

For hot shader-loading loops, you can also decode optimistically in a single
call into a reusable scratch buffer: if `arixv_decode` returns
`ARIXV_STATUS_BUFFER_TOO_SMALL`, `*out_size` is updated to the exact required
size without modifying the buffer, ready for a resize-and-retry.

### Encoding (`arixv::encoder`)

```c
#include <arixv/arixv.h>
#include <stdlib.h>

size_t bound = arixv_encode_bound(spirv_bytes, NULL);
if (bound == 0) {
  return handle_too_large();
}
void* out = malloc(bound);
if (!out) {
  return handle_oom();
}
size_t out_size = bound;
arixv_status st = arixv_encode(spirv, spirv_bytes, out, &out_size, NULL);
if (st != ARIXV_STATUS_OK) {
  free(out);
  return handle_codec_error(st);
}
/* On ARIXV_STATUS_OK, `out_size` bytes were written to `out`. */
```

### O(1) Header Inspection

```c
arixv_header_info info = {0};
info.struct_size = sizeof(info);
if (arixv_inspect(blob, blob_size, &info) == ARIXV_STATUS_OK) {
  /* info.magic, info.mode (ARIXV_MODE_*), info.uncompressed_size */
}
```

### Shader Packs (1.1)

A pack (`ARXP`, [`docs/format-arxp.md`](docs/format-arxp.md)) codes many
modules together so they can borrow from each other: much smaller than one
blob per shader for sets of related shaders. It decodes in at most two stages
of independent blocks that your job system schedules; the library starts no
threads and every call is stateless.

```c
arixv_pack_info info = {0};
info.struct_size = sizeof(info);
if (arixv_pack_inspect(pack, pack_size, &info) != ARIXV_STATUS_OK) return fail();
/* Budget info.module_count, info.total_output_size and info.scratch_size. */
arixv_pack_module_info* mods = malloc(info.module_count * sizeof *mods);
arixv_pack_inspect_modules(pack, pack_size, mods, info.module_count);
/* outs[i] = uint32_t-aligned storage of mods[i].size bytes; caps[i] = mods[i].size */
arixv_pack_outputs outputs = {sizeof(outputs), info.module_count, outs, caps};

/* Single thread: */
arixv_status st = arixv_pack_decode(pack, pack_size, &outputs, NULL);

/* Or on a job system: reset scratch, run every stage-1 block, then every
 * stage-2 block; blocks within a stage are independent jobs. */
arixv_pack_reset_scratch(pack, pack_size, scratch, info.scratch_size);
/* job b: arixv_pack_decode_stage1(pack, pack_size, b, &outputs, scratch, info.scratch_size, NULL) */
/* then job b: arixv_pack_decode_stage2(pack, pack_size, b, &outputs, scratch, info.scratch_size, NULL) */
```

`mods[i].stage` and `mods[i].block_index` say which job produces module `i`.
Encoding takes the modules in order plus a decode-width hint (`parallelism`)
and an optional size/latency dial (`latency_budget_pct`); see
`arixv_pack_encode` in the header and the integration notes in
[`docs/development/multi-module-pack-api.md`](docs/development/multi-module-pack-api.md).

At decode widths of eight or more, the [bulk planner](docs/development/bulk-pack.md#bounded-v2-planner)
can try up to four layouts at bake time. It keeps the smallest one within
its estimated decode-work and memory limits. A budget of 100 disables
shared bases and the extra search.

By default the encoder builds both the locked v1 pack and the provisional
bulk format (`ARXP` v2), which rebuilds related modules by copying and
patching earlier ones, and keeps whichever is smaller (v2 on ties). On packs
of closely related shaders v2 is often much smaller and decodes 5–6× faster
than `FAST_DECODE` ([measurements](docs/development/bulk-pack.md)).
`ARIXV_PACK_ENCODE_V1` (CLI: `--format=v1`) forces v1: the frozen format that
every ARXP decoder reads, and the only one whose bytes are guaranteed stable.
`ARIXV_PACK_ENCODE_BULK_ONLY` (`--format=v2`) always writes v2. `FAST_DECODE`
only shapes v1: with `V1` it always applies; in the default mode a smaller v2
pack wins and carries no such flag. v2 is provisional (its layout may still
change) and unreadable by pre-v2 decoders. The decode API is the same for
both versions, except that outputs must not overlap each other or the input.

## CLI Usage

Build the CLI with the `release` preset (or `release-lto` for an LTO build) and
use it as an offline build step. On POSIX single-config generators the binary is
`build/release/arixv`; on Windows MSVC multi-config generators it is
`build/release/bin/Release/arixv.exe`:

```bash
cmake --preset release
cmake --build --preset release --target arixv_cli -j

# Single-file compress / decompress (use '-' for binary stdin/stdout)
build/release/arixv c -v shader.spv shader.arixv
build/release/arixv d shader.arixv shader.spv
build/release/arixv d --max-size 67108864 shader.arixv shader.spv
cat shader.spv | build/release/arixv c - - | build/release/arixv d - shader.spv

# Batch compress a directory of shaders into out/ (<filename>.arixv)
build/release/arixv c --out-dir build/shaders shaders/*.spv

# O(1) header inspection (reads only the first 16 bytes of regular files;
# streams stdin/FIFOs with constant memory)
build/release/arixv info build/shaders/*.arixv

# Round-trip verification and version info
build/release/arixv roundtrip shaders/*.spv
build/release/arixv --version

# Shader packs: code many modules together, then unpack them in order
# (<dir>/00000.spv, 00001.spv, ...); info reports blocks and sizes.
build/release/arixv pack -v build/shaders.arxp shaders/*.spv
build/release/arixv pack --parallelism 1 build/solid.arxp shaders/*.spv
# Default: the smaller of the locked v1 and the provisional v2 pack. Force the
# frozen v1 (any ARXP decoder reads it; --fast-decode then always applies):
build/release/arixv pack --format=v1 --fast-decode build/v1.arxp shaders/*.spv
build/release/arixv unpack build/shaders.arxp build/unpacked
build/release/arixv info build/shaders.arxp
```

By default `d` / `decompress` caps decoded output at 512 MiB (`--max-size 0`
raises the cap to the platform maximum). Exit codes: `0` success, `1`
runtime/codec/I/O error, `2` CLI usage error.

## Decoder Binary Footprint

`arixv::decoder` carries zero unused grammar name strings (diagnostic names
live in the separate test-only `src/grammar_names.cpp`) and stores all SPIR-V
grammar tables as pure position-independent `.rodata` with zero `.data.rel.ro`
entries.

Measured on Linux x86_64 (`g++` 15.2.0, `ARIXV_BUILD_ENCODER=OFF`,
`BUILD_SHARED_LIBS=ON`, `size` / `size -A` / `strip`, decimal KB = 1,000 B):

| Build | `.text` | `.rodata` | `.data` | `.data.rel.ro` | Total (`size`) | Stripped `.so` |
|---|---:|---:|---:|---:|---:|---:|
| Shared `-O3` (`Release`) | 93.4 KB | 83.9 KB | 24 B | 0 B | 189.2 KB | 199.1 KB |
| Shared `-O3` + LTO | 89.5 KB | 84.0 KB | 32 B | 0 B | 183.2 KB | 190.9 KB |
| Shared `-Os` (`MinSizeRel`) | 44.5 KB | 84.1 KB | 24 B | 0 B | 142.4 KB | 149.9 KB |
| Shared `-Os` + LTO | 40.5 KB | 84.0 KB | 32 B | 0 B | 135.6 KB | 145.8 KB |

Static links with `-Wl,--gc-sections` against `arixv::decoder` achieve a
comparable footprint even when configured with `ARIXV_BUILD_ENCODER=ON`.

The table is for 1.0. The 1.1 pack decoder adds about 109 KB of `.text`
(shared `-O3`: 94.7 KB → 204.0 KB; stripped `.so` 199.1 KB → 322.0 KB),
mostly a second and third instantiation of the model step for copied
instructions. Static links that never call `arixv_pack_*` drop it with
`--gc-sections`; shared builds that don't need packs can configure
`-DARIXV_BUILD_PACK=OFF`, which restores the 1.0 decoder exactly (94.7 KB
`.text`, the 1.0 export set) and hides the `arixv_pack_*` declarations from
consumers (`ARIXV_PACK=0` is propagated).

## Portability, Exceptions & Format Stability

- **Internal implementation:** C++17 internally behind a stable C99/C11 ABI
  (`include/arixv/arixv.h`), verified across Linux (GCC/Clang), macOS (AArch64
  NEON), and Windows (MSVC x64).
- **Exceptions & OOM contract:** Compiles cleanly with `-fno-exceptions
  -fno-rtti` (GCC/Clang) and `/EHs-c- /D_HAS_EXCEPTIONS=0 /GR-` (MSVC). When
  built with C++ exceptions enabled, internal allocation failures are caught at
  the C boundary and returned as `ARIXV_STATUS_OUT_OF_MEMORY`. When built with
  exceptions disabled, internal OOM aborts the process in v1.0.
- **32-bit & 64-bit support:** Tested on both 64-bit (`LP64`/`LLP64`, up to
  `UINT32_MAX` uncompressed bytes) and 32-bit (`ILP32`, framing limit
  `PTRDIFF_MAX - 16` bytes; valid larger blobs return `ARIXV_STATUS_TOO_LARGE`
  from `arixv_decode` while `arixv_inspect` still reports the full 64-bit size;
  generic non-SPIR-V byte-coded mode-1 inputs above ~256 MiB on ILP32 fall back
  directly to stored mode).
- **Format stability (`ARX2`):** The `ARX2` format is frozen for v1.0,
  including the pinned `SPIRV-Headers` revision (`02c0394e…`) and all wire
  constants, backed by an immutable cross-architecture golden fixture suite in
  `tests/golden/`. See [`docs/format-arx2.md`](docs/format-arx2.md) for the
  full specification.
- **Format stability (`ARXP`):** The pack container is versioned
  independently (`ARXP` v1 and the bulk v2,
  [`docs/format-arxp.md`](docs/format-arxp.md)), reuses the frozen ARX2
  model unchanged, and has its own golden vectors in `tests/golden/pack/`.
  v1 is locked; v2 is provisional, and its vectors record current behavior
  without freezing it. Encoder layout choices may change between releases;
  every pack decodes with every decoder of its format version.

## Repository Layout

- `include/arixv/arixv.h` — Public C99/C11 + C++ header.
- `src/` — ARIX-V library implementation and checked-in generated grammar tables.
- `cli/` — `arixv` command-line tool.
- `tests/` — Unit, golden-vector, CLI, and strict C11/C++17 consumer smoke tests.
- `tools/bench/` and `tools/fuzz/` — Benchmarks, diagnostics, and fuzz harnesses.
- `scripts/` — Grammar table generator, corpus builder, and benchmark runners.
- `docs/` — [`format-arx2.md`](docs/format-arx2.md), [`format-arxp.md`](docs/format-arxp.md), corpus docs, and development notes.
- `deps/` — Pinned upstream source lockfiles (fetched inputs are gitignored).

## Building and Testing

```bash
# Configure, build, and run CTest with CMake presets
cmake --preset release && cmake --build --preset release -j && ctest --preset release
cmake --preset decoder-only && cmake --build --preset decoder-only -j && ctest --preset decoder-only
cmake --preset asan && cmake --build --preset asan -j && ctest --preset asan
cmake --preset tsan && cmake --build --preset tsan -j && ctest --preset tsan
```

To verify that the checked-in grammar tables match the pinned Khronos JSON
grammars:

```bash
python3 scripts/fetch_pinned_repos.py \
  --lock deps/grammar-sources.lock.json --dest grammar-deps
python3 scripts/gen_grammar_tables.py \
  --grammar-dir grammar-deps/spirv-headers/include/spirv/unified1 --check
```

## Corpus and Benchmarking

The benchmark corpus is generated locally and is not distributed with ARIX-V;
see [`docs/benchmark-corpus.md`](docs/benchmark-corpus.md) before fetching
upstream sources:

```bash
python3 scripts/fetch_pinned_repos.py
python3 scripts/build_spv_corpus.py
python3 scripts/bench/benchmark_spv_compressors.py
```

To measure ARIX-V decode throughput standalone:

```bash
cmake --preset release && cmake --build --preset release --target arixv_decode_bench -j
./build/release/arixv_decode_bench --iters=20 corpus/spv/*.spv
```
