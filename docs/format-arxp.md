# ARXP Format Specification (v1, v2)

`ARXP` is ARIX-V's multi-module shader-pack container. It holds an ordered
set of separate modules (SPIR-V or arbitrary bytes) and decodes them in at
most two stages of independent blocks, scheduled by the caller's job
system. It is additive to the frozen single-module [`ARX2`](format-arx2.md)
format.

**Status: v1 is locked; v2 is provisional (library 1.1).** Both versions share the container
(§2) and the two-stage decoding model (§4). They differ only in how a
coded block is coded:
- **v1** (§3) codes every block with the ARX2 model, with instruction copies
  that train the model through;
- **v2, "bulk"** (§6) rebuilds related modules by copying and patching
  earlier ones and codes the rest as ARX2 streams. It decodes several times
  faster and is usually much smaller on packs of closely related shaders.

**Stability.**
- **v1 is locked.** Its layout, its decoder and the bytes the v1 encoder
  produces for given inputs and options are fixed; `tests/golden/pack/` holds
  the vectors, and `ARIXV_PACK_ENCODE_V1` / `arixv pack --format=v1` reproduce
  them exactly.
- **v2 is provisional** until the remaining investigation is finished. It is
  implemented, golden-tested and fuzzed, but its layout (§6), its encoder
  output and its golden vectors may still change, possibly incompatibly with
  packs written by earlier 1.1 builds. Do not archive v2 packs you cannot
  regenerate. Its golden vectors record current behavior; they are not a
  format freeze.

The reference implementation is:
- [`src/arixv_pack.cpp`](../src/arixv_pack.cpp) for the container and the
  two-stage decode;
- [`src/pack_block.inc`](../src/pack_block.inc) for v1 block coding;
- [`src/pack_bulk.cpp`](../src/pack_bulk.cpp) and
  [`src/pack_bulk.h`](../src/pack_bulk.h) for v2 block decoding and the
  normative ID scan;
- [`src/arixv_pack_encode.cpp`](../src/arixv_pack_encode.cpp) and
  [`src/pack_bulk_encode.cpp`](../src/pack_bulk_encode.cpp) for the
  encoders' layout policy and the version choice (§6.8).

The public API is `arixv_pack_*` in
[`include/arixv/arixv.h`](../include/arixv/arixv.h); its design record is
[`docs/development/multi-module-pack-api.md`](development/multi-module-pack-api.md).

## 1. Format identity and freeze boundary

An `ARXP` v1 or v2 stream is normatively defined by:

1. the container layout and block-coding structure in this document;
2. the reference implementation above;
3. the frozen `ARX2` model, entropy coders, wire constants, grammar tables
   and string primer, exactly as listed in [`format-arx2.md`](format-arx2.md)
   §1. ARXP block coding reuses that model unchanged. It is driven through
   `CodeModule`'s hook interface in [`src/model.cpp`](../src/model.cpp),
   whose default (`NoModuleHook`) is the ARX2 coder itself; the block hook
   is in [`src/pack_block.inc`](../src/pack_block.inc).

v2 additionally uses the frozen ARX2 grammar tables for its ID scan (§6.2)
and embeds complete ARX2 streams, decoded with `arixv_decode`.

Any change that alters how pack bits are interpreted needs a new version
byte (§2). A change to the shared ARX2 model also needs a new ARX2 magic,
so it cannot alter ARXP v1 or v2 silently.

## 2. Container layout

```text
offset 0   4 B   magic         "ARXP" (0x41 0x52 0x58 0x50)
       4   1 B   version       1 or 2
       5   1 B   pack_flags    bit 0: implicit coding order; bits 1-7: 0
       6   1 B   codec_flags   v1: bit 0: WARM; bit 1: FAST_DECODE; bits 2-7: 0
                               v2: 0
       7   1 B   reserved      0
       8   var   module_count  M
           var   stage1_blocks S1
           var   stage2_blocks S2
           M x   { var size, var block }           original module order
           M x   { var position }                  only if bit 0 of pack_flags is 0
     (S1+S2) x   { var (payload_length << 1 | stored) }   block order
           8 B   checksum      FNV-1a 64 of all preceding bytes, little-endian
           ...   payloads      one per block, in block order, contiguous
```

- **`var`** is canonical unsigned LEB128: 7 bits per byte, least
  significant group first, high bit set on every byte but the last, at
  most 64 bits, and the shortest form only. A non-minimal or overflowing
  encoding is `BAD_CONTAINER`; input ending inside one is `TRUNCATED`.
- **Blocks** are numbered globally: `[0, S1)` are stage 1 and `[S1, S1+S2)`
  are stage 2. The API addresses them by stage and index within the stage.
- **`block`** is the module's global block number. **`position`** is its
  coding position within that block. With implicit order, positions are the
  ascending order of original module indices within each block.
- **`stored`** is bit 0 of the length field. A stored block's payload is
  its modules' bytes concatenated in coding order. A coded block's payload
  is one block-coder stream: v1 §3, v2 §6.
- **Payload offsets** are the header length plus the prefix sums of the
  payload lengths. The last payload ends exactly at the end of the input.

### 2.1 Validation

Every decode call validates the whole header before using it, in this
order:

1. **Magic and version:**
   - fewer than 4 bytes, or a first 4 bytes other than `"ARXP"` (an ARX2
     blob included) → `BAD_CONTAINER`;
   - `"ARXP"` with no version byte → `TRUNCATED`;
   - version ∉ {1, 2} → `UNSUPPORTED_FORMAT`;
   - fewer than 8 bytes → `TRUNCATED`.
2. **Flags and reserved byte:** reserved bits must be 0 (in v2, all of
   `codec_flags`) and byte 7 must be 0 → `BAD_CONTAINER`.
3. **Counts:**
   - `1 ≤ M ≤ 2^20`, `S2 ≥ 1`, `S1 + S2 ≤ M` → `BAD_CONTAINER`;
   - the input must hold every mandatory header byte (two varints per
     module, three with explicit order, one per block, and the checksum)
     before any table is allocated → `TRUNCATED`.
4. **Module table:**
   - `block < S1 + S2`, and `size ≤ 2^32 − 1` → `BAD_CONTAINER`;
   - every block owns at least one module;
   - explicit positions must be in range and not repeated, so ownership is
     a partition.
5. **Checksum** → `BAD_CONTAINER`. It detects header corruption only; it is
   not an identity or authentication mechanism.
6. **Payloads:**
   - lengths must fit the input → `TRUNCATED`;
   - a stored payload must equal its modules' total size → `BAD_CONTAINER`;
   - the payloads must end exactly at the input end → `BAD_CONTAINER`.

The frozen `ARX2` decoder (`arixv_decode`) reports an ARXP stream as
`UNSUPPORTED_FORMAT`, because `"ARX?"` is reserved for successor formats
(`format-arx2.md` §2.1).

## 3. Block coding (v1)

Each coded block is one continuous ARX2 dual stream: the forward range
coder and backward rANS, as in `format-arx2.md` §3. The stream must be
consumed exactly. The block's modules are coded in coding order.

### 3.1 Member index space

Within a block, members are addressed by a global index `g`:

- **Stage-1 blocks** have no shared members. Their own modules are
  `g = 0, 1, …` in coding order.
- **Stage-2 blocks** first see every stage-1 module as a shared member:
  stage-1 blocks in block order, each block's modules in coding order.
  With `N` stage-1 modules, a stage-2 block's own modules are
  `g = N, N + 1, …`. Shared members are read-only, and each stage-2 block
  decodes independently of the others.

A member is a **copy source** if all of these hold:

- it was coded with the structural model, not as a duplicate or with the
  byte model;
- it is not byte-swapped;
- it has at least one instruction.

Modules of stored blocks are never copy sources. Any member, shared or
local, can be an **exact-duplicate source**.

### 3.2 Per member

For member `g`:

1. **Duplicate flag** (if `g > 0`). If set, an Elias-γ distance
   `d ∈ [1, g]` follows (§3.4), and the module is a byte copy of member
   `g − d`, whose size must equal its declared size.
2. **Otherwise, a structural flag.** If it is clear, the module is coded
   with the ARX2 mode-1 byte model (`CodeBytePayload`). If it is set, the
   declared size must be at least 20 and a multiple of 4, and the module is
   coded with the ARX2 structural model (§3.3).

### 3.3 Structural members

A structural member starts from a fresh model. With **WARM**, it instead
starts from the previous structurally coded member of the same block,
carrying the allowlisted statistics families:
- opcode models;
- word-count models;
- value- and bit-enum models.

The values and adaptation ages carry over; everything else starts fresh
(`pack_transfer::NextModel` in `src/pack_block.inc`). Duplicate and
byte-model members don't break the chain, and the first structural member
of each block always starts fresh.

The module is then coded by `CodeModule` with the block hook, in four
steps:

1. **Header.** The module header is coded as in ARX2.
2. **Copy signalling.** Before each instruction, and only when the target
   is not byte-swapped and some member `[0, g)` is a copy source, one copy
   flag follows. It has two contexts, chosen by whether the previous
   instruction of this module was copied. If the flag is clear, the
   instruction is coded as in ARX2. If it is set, a copy follows:
   - **Base and position:** if the previous copy of this module left a
     base with a next instruction, a **rep** flag says whether to continue
     there. Otherwise, or if the flag is clear, an Elias-γ distance gives
     base `g − d`, which must be a copy source. Then `BitWidth(n − 1)`
     direct bits give the start instruction `pos < n`, where `n` is the
     base's instruction count.
   - **Length:** Elias-γ, with separate models for rep and new copies,
     `1 ≤ len ≤ n − pos`.
   - **Words:** each copied instruction takes the base instruction's
     words. Every ID word (role 1, a result ID; or role 2, an ID use, as
     the model's operand categories classify it) is restored through that
     target–base pair's correspondence map and running delta:
     - **map hit:** if the map has the base ID, a role-specific bit says
       whether to reuse the mapped target ID;
     - **delta hit:** otherwise, a bit (by role and whether a map entry
       existed) says whether the target ID is the base ID plus the running
       delta;
     - **explicit:** otherwise, an Elias-γ zigzag offset from that
       prediction follows (role-specific models).

     The map and the delta are then updated. They start empty and zero
     for each target module.
   - **Train-through:** each copied instruction then advances the model as
     if it had been coded, using the encoder path on the known words.
     Normally this updates probabilities and all tracker state. With
     **FAST_DECODE** it updates tracker and ID state only, leaving
     probability tables untouched. The instruction must frame to exactly
     the base instruction's word count.
3. **ID-role recording.** The coder records each ID word's role while
   coding, so later members can copy from this one.
4. **Tail.** The bound and the tail are coded as in ARX2.

### 3.4 Shared primitives

- **Elias-γ** for `v ≥ 1`:
  - the bit length `L` in unary: bit `i` (from 1) is 1 while `L > i`, one
    adaptive model per `i`, at most 32;
  - then the `L − 1` bits below the leading 1, most significant first. The
    first two use adaptive models per `(L, depth)`; the rest are direct
    bits.
- **Zigzag** maps `x` to `(x << 1) ^ (x >> 31)`, with arithmetic shift on
  the 32-bit two's complement value.
- **Signal models** are per block and start at the default initial state
  of the coder's adaptive bit and γ models:
  - duplicate and structural flags;
  - copy flag (2 contexts);
  - rep flag;
  - map hit (by role);
  - delta hit (by role × had-map-entry);
  - γ models for the duplicate distance, base distance, rep length, new
    length and explicit ID offsets (by role).

## 4. Decoding model and scratch

- **Order:** stage-1 blocks decode independently, then every stage-2 block
  decodes independently. Each stage-2 block needs all stage-1 modules and,
  in v1, their instruction frames and ID roles; in v2, their ID positions
  (§6.2).
- **Scratch:** how a decoder shares that data is an implementation matter,
  not part of the format. The reference decoder writes it into a
  caller-owned scratch buffer whose layout is derived from module sizes.
- **Partial decode:**
  - stage-1 modules need only their own blocks;
  - any stage-2 module needs all of stage 1 plus its own block.

## 5. Limits

| Limit | Value |
|---|---|
| Modules per pack | 1 … 2^20 |
| Module size | 0 … 2^32 − 1 bytes (and within the platform's addressable span, `PTRDIFF_MAX`) |
| Blocks | 1 … module count; stage 2 has at least one |
| Encoded size bound | sum of module sizes + 25 + 21 × module count (every block stored, worst-case header) |

Under these limits all header and scratch arithmetic fits in 64 bits. A
pack that exceeds the platform's addressable span decodes with
`TOO_LARGE` where the API applies, while inspection still reports the full
sizes.

## 6. Bulk blocks (v2)

A v2 pack has the same container, block layout, member index space (§3.1)
and stored blocks as v1. Each coded block is instead a **bulk payload**:
every module is rebuilt exactly, as one of:
- empty;
- a duplicate of an earlier member;
- a **delta** of up to 16 earlier members (its **bases**): copied word
  spans, with each base's IDs renumbered through a remap table, sparse
  additive word patches, and literal spans;
- a standalone ARX2 stream.

Decoding is mostly `memcpy` plus a pass over the copied ID positions, so
it runs at memory speed. The ARX2 coder is used only for the standalone
members and the block's shared literal residual.

### 6.1 Payload layout

```text
var    cmd_len        command-stream length
cmd_len B  commands   one range-coder stream (§6.4)
...    ARX2 streams   residual first (if any), then one per ARX2 member in
                      coding order; lengths come from the commands
```

The payload must end exactly after the last ARX2 stream.

The **residual** is one ARX2 stream that decodes to exactly
`20 + 4 × residual_words` bytes. Its first 5 words are ignored; the encoder
writes a SPIR-V header there so that ARX2 codes the words with its
structural model. The remaining `residual_words` words are the literal
spans of the block's delta members, concatenated in coding order. Each
literal span consumes the next words of the residual, and the block must
consume all of them.

### 6.2 ID positions

Delta members remap IDs at **ID positions**: ascending body-word indices
(body word 0 is module word 5) whose word is an ID operand with a value
below `2^18` (`kMaxMapId`). Larger values are not ID positions. They are
copied verbatim and, if they differ, patched.

The **scan** of a module (`ScanIds` in `src/pack_bulk.cpp`) is normative.
It applies to modules that are at least 20 bytes, a multiple of 4, start
with the native-order SPIR-V magic `0x07230203`, and whose instructions
frame exactly: a word count of at least 1 that ends within the module.
For other modules the scan fails, and such a module cannot be a base. The
scan walks the instructions in order, with the frozen ARX2 grammar tables:
- `OpExtInstImport` (opcode 11, at least 3 words): word 1 is an ID. The
  walk also records the set's name (up to the first NUL, within the
  instruction), for the first 16 imports.
- Other opcodes known to the grammar, with at least their minimum word
  count: the operands are walked with ARX2's `OperandCursor`. Every operand
  of an ID category (result, result type, ref, scope, memory semantics) is
  an ID. Literal strings span to their NUL word. A context-dependent
  literal number ends the walk of that instruction. The ID operand in slot
  2 of `OpExtInst` (opcode 12) selects that import's extended-instruction
  grammar for the rest of the instruction, or none if it is unknown.
- Unknown opcodes, and known ones below their minimum word count, have no
  IDs.

Core instructions with a fixed word count take a table-driven path in the
reference decoder. It lists exactly the same positions as the walk;
`pack_test` checks this on every module it sees, and on any list of
modules with `--scan-list`.

A **range scan** is the same walk over the body words `[a, a + n)` of a
module being decoded. It starts with no imports known, and it stops at an
instruction that does not fit the range.

Each member's ID positions depend only on how the member was coded, not
on its stage or on which block uses it:
- **Delta members:** derived while decoding, never rescanned:
  - each literal span contributes its range scan;
  - each copy span inherits its base's positions within the copied range,
    shifted to the target, and keeps those whose final word (after remap
    and patches) is below `2^18`.

  The result is ascending. It can differ from a full scan of the
  rebuilt module.
- **All other members** (ARX2, duplicate, and members of stored blocks):
  the scan of their bytes.

This applies to stage-1 members too. A stage-1 block publishes each
member's positions (§6.6): the scan for most members, but the derived
positions for a delta member. Stage-2 blocks remap at exactly those
positions.

A member **can be a base** if its scan succeeded, or if it is a delta
member. Its **`max_id`** is the largest word value at its ID positions (0
if there are none).

Debug and fuzz builds of the reference codec check every member's
positions and `max_id`, as derived, cached and published, against an
independent recomputation (`docs/development/pack-feature-coverage.md`).

### 6.3 Members

Members are coded in coding order, with global indices as in §3.1:
- stage-1 blocks have no shared members;
- stage-2 blocks first see every stage-1 module.

For a member `g` of declared size `S`:

1. **`S = 0`:** nothing is coded.
2. **Duplicate flag** (if `g > 0`). If set, a γ distance `d ∈ [1, g]`
   follows, and the module is a byte copy of member `g − d`, which must
   have size `S`.
3. **Delta flag**, only if `S ≥ 20` and `S` is a multiple of 4. If it is
   set, the member is a delta (below).
4. **Otherwise**, a γ length `L`: the member is the next `L` bytes of the
   payload as an ARX2 stream, which must decode to exactly `S` bytes.

A **delta member** is coded as:

1. **Bases:** a γ count `nb ∈ [1, min(16, g)]`, then `nb` γ distances
   `d ∈ [1, g]`. Base slot `i` is member `g − d_i`, which must be able to be
   a base (§6.2). The same member may fill several slots.
2. **Header:** word 0 is the magic. A `same_hdr` flag either copies words
   1, 2 and 4 from slot 0's base, or is followed by those three words as
   full 32-bit values. Word 3 (the bound) is slot 0's bound plus a zigzag
   full value, modulo `2^32`.
3. **Remap tables**, per slot in order. A `uses_remap` flag. If it is
   set, the slot's map has `max_id + 1` entries of its base, starting as
   the identity, and is followed by:
   - a γ0 run count. Each run gives a γ0 skip from the previous run's end
     (0 at first), a γ count, and a zigzag full value added to the
     previous run's delta (0 at first). It sets `map[x] = x + delta` over
     `count` entries. Runs must stay within the map.
   - a γ0 override count. Each override gives a γ0 skip (the ID itself
     at first, then the gap minus one), and a zigzag full value added to
     the previous override's delta. It sets `map[id] = id + delta`, so
     overrides win over runs. Overrides must stay within the map.
4. **Spans**, until the body (`S/4 − 5` words) is complete. Each span
   starts with a copy flag, whose context is whether the previous span
   was a copy.
   - **Literal:** a γ length; the next words of the residual.
   - **Copy:**
     - with several slots, a `switch` flag, then a γ0 slot index if set
       (the current slot starts at 0);
     - a γ length;
     - the source word: the slot's expected position (initially 0), unless
       a flag says it is followed by a zigzag full offset from it. The span
       must lie within the base body. The slot's expected position becomes
       the span's end.
     - the base's body words are copied; each base ID position in the span
       is replaced by `map[value]` if the slot has a remap table;
     - a `has_patches` flag, then a γ count and per patch a γ0 skip (the
       offset itself at first, then the gap minus one; offsets lie within
       the span). Each patch then has a `same` flag, else a zigzag full
       delta that becomes the slot's last patch delta (initially 0). That
       delta is added to the word modulo `2^32`.

   Spans must not run past the body.

Every count above is bounded by a size the decoder already knows: the
body, the base body, the map or `kMaxBases`. Decoding work is therefore
linear in the declared output size plus the payload size.

### 6.4 Command stream

The commands are one ARX2 forward range-coder stream (`format-arx2.md`
§3), consumed exactly: its consumed length must equal `cmd_len`. Each
block starts with all models at the default initial state (`struct Models`
in `src/pack_bulk.h`). Primitives:
- **γ** is Elias-γ as in §3.4, with 32 length models and two adaptive
  mantissa models per length.
- **γ0** codes `v ≥ 0` as `γ(v + 1)`.
- A **full value** is a zero flag. If it is clear, a high flag follows,
  then either `γ(v)` for `v < 2^31` or the 31 low bits as direct bits.
- **Zigzag** is as in §3.4.

Every field has its own model.

Order: a residual flag; if it is set, `γ(residual_words)` and `γ(stream
length)`. Then the members in coding order (§6.3).

### 6.5 Validation

All of the following are `BAD_CONTAINER`:
- a distance, slot, length, skip, run, override, patch offset or source
  position out of range;
- a base that cannot be a base (§6.2);
- a residual of more words than a quarter of the block's total declared
  size, or one whose words are not all used;
- an ARX2 stream that fails or decodes to the wrong size;
- a command stream that is exhausted or not consumed exactly;
- trailing payload bytes.

A command or ARX2 length that runs past the payload is `TRUNCATED`.

### 6.6 Decoding model and scratch

Decoding follows §4.
- **Stage 1:** each block writes its modules straight to their outputs.
  It then publishes, per module, the bytes and the ID positions (§6.2) in
  its scratch slice. Delta members keep the positions they were decoded
  with; the others are scanned.
- **Stage 2:** the shared members are read from scratch, so stage-2 jobs
  may run on any thread in any order.

The reference layout of a v2 slice entry is a 24-byte descriptor:
- `indexed`, the ID count, the size and `max_id`;
- then the bytes padded to 8;
- then room for one 32-bit position per body word, padded to 8.

Scratch is never larger than for v1. Stage 2 validates each descriptor
against the header before use (`DEPENDENCY_INCOMPLETE` otherwise).

The single-call `arixv_pack_decode` reads stage-1 modules and earlier
block members back from the caller's outputs, so v2 requires outputs that
overlap neither each other nor the input (the public header states this
for every pack).

### 6.7 Limits

| Limit | Value |
|---|---|
| Bases per delta member | 16 |
| ID values remapped | below `2^18` (remap table ≤ 1 MiB per slot) |
| Coded block (encoder) | at most `2^31` raw bytes, else stored |

### 6.8 Encoder: version choice and layout (not normative)

`arixv_pack_encode` (and `arixv pack`) choose the version from the flags:

| API flags | CLI | Emitted |
|---|---|---|
| none, `NULL` options, or `BULK` | default, `--format=auto`, `--bulk` | the smaller complete pack of v1 and v2 for the same options; v2 on ties |
| `BULK_ONLY` (or `BULK \| BULK_ONLY`) | `--format=v2`, `--bulk-only` | v2, even when larger |
| `V1` | `--format=v1` | v1 (the locked encoder) |

- **The default is auto.** Both encodes run, with the other options
  (`parallelism`, `latency_budget_pct`, `max_block_bytes`, FAST_DECODE)
  applied to the v1 candidate. This costs both encodes; v2 encodes
  several times faster than v1. `BULK` is only an explicit spelling of it.
- **`V1` is the compatibility switch.** It always writes v1, byte-identical
  to the encoder before v2 existed (including with FAST_DECODE), for callers
  that must feed pre-v2 decoders or need the locked bytes.
- **FAST_DECODE** is a v1 codec flag. With `V1` it always takes effect. In
  auto mode it shapes the v1 candidate only: when v2 wins, the pack is v2 and
  `arixv_pack_info::flags` has no FAST_DECODE. With `BULK_ONLY` it is ignored.
  Callers that need a fast-decode v1 pack ask for `V1`.
- **Conflicts are errors.** `V1` together with `BULK` or `BULK_ONLY` is
  `INVALID_ARGUMENT` (and `arixv_pack_encode_bound` returns 0). In the CLI,
  `--format=v1` combined with `--format=v2`, `--bulk-only` or an earlier v2
  request is a usage error (exit 2) that writes nothing. `auto` (`--bulk`,
  `--format=auto`) is the weakest request: an explicit v1 or v2 refines it.
- **Defaults.** Zero-initialized options (with `struct_size` set), options
  with a larger zero-tailed `struct_size`, and `NULL` options all mean auto.
  A caller upgrading from a pre-v2 build therefore may now receive a v2
  pack, which pre-v2 decoders reject with `UNSUPPORTED_FORMAT`; pass `V1`
  to keep emitting v1.

The v2 encoder:
1. **Similarity order:** a maximum spanning forest over shared 3-instruction
   n-grams. Each tree is grown Prim-style from the unvisited module of
   highest similarity degree, and exact duplicates follow their first
   occurrence.
2. **Stage 1** (`parallelism > 1`, at least 4 modules): the modules most
   copied from. At most `P/2` and a quarter of the set, one module per
   block, structural modules only, each within the v1 latency budget
   limit.
3. **Stage 2:** the rest in similarity order, cut into about `P` blocks of
   similar size within `max_block_bytes`. They are planned against the
   stage-1 members as the decoder publishes them: the encoder decodes each
   coded stage-1 block, checks it, and takes the published ID positions
   from the same function the decoder uses.
4. **Members:** each is a duplicate, a delta or an ARX2 stream. A delta is
   kept only when its estimated command and residual cost beats the ARX2
   stream by a margin.
5. **Stored blocks:** a block is stored when its payload is not smaller
   than its raw bytes. Modules that do not scan (byte-swapped, non-SPIR-V,
   misframed) are coded as ARX2 or stored.

The planner uses integer arithmetic only, so output is deterministic.

**Mechanism choice.** The research prototype
(`build/algorithm-review/experiments/bulk`) compared:
- ID-remap copies against raw word copies with patches only;
- range-coded commands against varint commands;
- a shared residual per block against one residual per module.

Raw patching lost badly when IDs are renumbered between related modules.
On Wicked it was 3.3× larger and 4.3× slower than ID remap, since most of
the body became residual. Varint commands were 18–26% larger for about 10%
faster decode. Per-module residuals were larger. v2 therefore uses ID
remap, range-coded commands and one residual per block.

**When v1 wins.** v2 trades the model's cross-module statistics for copy
speed. On packs whose modules share little verbatim structure (e.g. Xenia's
translated shaders), v1 is smaller, and the default (auto) keeps v1 there. Measured
results are in
[`docs/development/bulk-pack.md`](development/bulk-pack.md).

## 7. Compatibility and determinism

- **Decoding is deterministic.** Every valid ARXP v1 or v2 stream decodes
  to the same bytes on every supported platform, as ARX2 does.
- **Encoding is deterministic:** byte-identical output for the same
  inputs, options and library version on any host.
  - The planner and block assignment use integer arithmetic only.
  - Verified with gcc and clang, at -O0 and -O3, including
    `-march=native -ffast-math`.
- **The encoder's layout policy is not part of the format.** Block
  assignment, the latency budget and the parallelism default may change
  between library versions; streams from any version decode with any
  decoder of that format version. A decoder that predates v2 reports a v2
  pack as `UNSUPPORTED_FORMAT`; the encoder may emit v2 by default (it
  picks the smaller pack, §6.8), and `V1` keeps it on v1.
- **v1 is locked, v2 is provisional.** Re-encoding with the same library
  version is deterministic for both, but only v1 output is promised stable
  across releases; v2 output and layout may change until its investigation
  is finished.
- **Golden vectors:** [`tests/golden/pack/`](../tests/golden/pack/) holds
  twelve streams, with expectations in `expected.inc`. Eight are ARXP v1
  (the locked vectors, reproduced with `ARIXV_PACK_ENCODE_V1`):
  - solid;
  - two-stage;
  - plain blocks;
  - explicit coding order;
  - FAST_DECODE;
  - cold statistics;
  - mixed content with duplicates and header-only modules;
  - stored noise.

  Four are ARXP v2: solid, two-stage, mixed and stored noise (reproduced
  with `BULK_ONLY`). They snapshot the provisional v2's current behavior and
  may be regenerated when v2 changes; they do not freeze it. Together the
  v2 vectors cover every member kind and command feature (duplicates,
  ARX2 members, delta members with several bases, remap tables, patches,
  the residual, stored blocks and stage-2 copies from stage 1), which
  `pack_test` checks.

  `pack_test --golden-dir tests/golden` checks that each stream decodes
  through both the two-stage and convenience paths, and that re-encoding
  the deterministic inputs reproduces it byte for byte. `golden_test` also
  decodes every stream through the shipped library (including decoder-only
  and shared builds) and, with the encoder, re-encodes those expressible
  through the public options: v1 vectors with `V1`, v2 vectors with
  `BULK_ONLY`; `pack_test` also checks that the default is the smaller of
  the two.
- **Host requirement:** the reference implementation currently requires a
  little-endian host.
