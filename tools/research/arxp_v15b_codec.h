// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY (docs/development/arxp-v15b.md): ARXQ, a private research
// container for extended warm-statistics transfer in the ARXP v1
// instruction-copy architecture. Production decoders reject it: the magic
// "ARXQ" is not "ARXP" (BAD_CONTAINER from the pack API, UNSUPPORTED_FORMAT
// from arixv_decode). Trusted local inputs only.
//
// ARXQ is the ARXP v1 container with:
//   bytes 0-3  "ARXQ"
//   byte  4    1
//   byte  5    pack_flags (as v1)
//   byte  6    bit 0 WARM (always set), bit 2 stage-2 snapshot selectors,
//              bits 4-5 age policy (0 carry, 1 reset, 2 mid)
//   byte  7    within-block transfer families (warm_root::kFam* mask)
//   byte  8    stage-1 snapshot families (0: no stage-1 -> stage-2 transfer)
//   then the v1 counts, tables, block lengths and checksum (FNV-1a 64 over
//   every preceding byte), and the payloads.
// A coded block is a v1 block stream (format-arxp.md §3) except that each
// structural member after the first starts from the previous structural
// member's model through the byte-7 families (v1: opcode, count, enum), and
// the first may start from a stage-1 snapshot. With selectors, every coded
// stage-2 block payload starts with a varint: 0 fresh, i + 1 the snapshot of
// stage-1 block i (its last structural member's final model, stripped to the
// byte-8 families; a stored or byte-only stage-1 block publishes none).
#ifndef ARIXV_TOOLS_RESEARCH_ARXP_V15B_CODEC_H_
#define ARIXV_TOOLS_RESEARCH_ARXP_V15B_CODEC_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "pack.h"

namespace arixv_v15b {

inline constexpr uint8_t kMagic[4] = {'A', 'R', 'X', 'Q'};

// Selector policy of the encoder (not on the wire).
enum : uint8_t {
  kSelHub = 0,      // stage-1 block most copied from in the block's plan
  kSelAll = 1,      // smallest payload over none and every snapshot
  kSelHubNone = 2,  // smaller of kSelHub and none
  kSelFirst = 3,    // stage-1 block 0
};

struct QConfig {
  uint8_t block_fams = 7;  // within-block families (7 = the v1 families)
  uint8_t s1_fams = 0;     // stage-1 snapshot families; 0 = none
  uint8_t age = 0;         // warm_root::AgePolicy
  uint8_t select = kSelHub;
};

struct QStats {
  uint32_t stage2_coded = 0;
  uint32_t selected = 0;     // stage-2 blocks warmed from a snapshot
  uint32_t snapshots = 0;    // stage-1 blocks publishing one
  uint64_t block_encodes = 0;  // block encodes attempted (all candidates)
  uint32_t s1_blocks = 0, s2_blocks = 0, stored_blocks = 0;
};

// The ARXQ pack for `tuning`'s v1 layout and plans at parallelism `par`.
bool EncodeQ(const arixv::pack::ModuleView* modules, size_t count,
             uint32_t par, const arixv::pack::V1Tuning& tuning,
             const QConfig& q, std::vector<uint8_t>* out,
             QStats* stats = nullptr);

// fn(i) for every i < n, possibly concurrently; returns after all finish.
using ParallelFor =
    std::function<void(uint32_t n, const std::function<void(uint32_t)>& fn)>;

// Decodes an ARXQ pack: stage-1 blocks independently, then stage-2 blocks
// independently. `outs` gets one buffer per module, original order (kept
// when it already has the right count and sizes).
// `snapshot_bytes` (optional) gets the estimated size of the published
// stage-1 snapshots.
bool DecodeQ(const uint8_t* in, size_t size,
             std::vector<std::vector<uint8_t>>* outs, const ParallelFor& pf,
             size_t* snapshot_bytes = nullptr);

// Serial convenience.
bool DecodeQ(const uint8_t* in, size_t size,
             std::vector<std::vector<uint8_t>>* outs);

}  // namespace arixv_v15b

#endif  // ARIXV_TOOLS_RESEARCH_ARXP_V15B_CODEC_H_
