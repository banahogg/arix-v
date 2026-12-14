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
//              bit 3 capped string history (kCodecStrCap, V1.5c), bits 4-5
//              age policy (0 carry, 1 reset, 2 mid)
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
// V1.5c: ARXQ plus ID-restoration semantics. Same layout with one more
// header byte after byte 8: the ID mode (nonzero). A distinct magic, so
// neither production nor an ARXQ reader accepts it.
inline constexpr uint8_t kMagicC[4] = {'A', 'R', 'X', 'C'};

// Codec-byte flag (byte 6, bit 3; docs/development/arxp-v15c.md): the
// string-history family (warm_root::kFamStringHist) carries at most kStrCap
// bytes of match history and kStrCap bytes of recent strings into a member
// or snapshot. Changes the stream once a cap is reached, so readers that
// predate it (any ARXQ/ARXC decoder before V1.5c's final experiments)
// reject the flag.
inline constexpr uint8_t kCodecStrCap = 8;
inline constexpr size_t kStrCap = 64 * 1024;

// Selector policy of the encoder (not on the wire).
enum : uint8_t {
  kSelHub = 0,      // stage-1 block most copied from in the block's plan
  kSelAll = 1,      // smallest payload over none and every snapshot
  kSelHubNone = 2,  // smaller of kSelHub and none
  kSelFirst = 3,    // stage-1 block 0
};

// V1.5c (docs/development/arxp-v15c.md): encoder-side accounting of copy
// and ID restoration bits, for the analysis (not on the wire).
struct IdStats {
  // [role 1/2][outcome 0 map, 1 delta, 2 fresh, 3 near, 4 explicit]
  uint64_t n[3][5] = {};
  // Q16 bits by decision: 0 map bit, 1 delta bit, 2 fresh bit, 3 near bit,
  // 4 explicit gamma.
  int64_t bits[3][5] = {};
  // Copy signalling outside IDs: 0 start flags (copy starts only),
  // 1 rep, 2 base distance, 3 position, 4 length.
  int64_t copy_bits[5] = {};
  uint64_t copies = 0, copied_insts = 0, copied_words = 0;
  // Diagnostics over v1 outcomes, per role:
  //   wasted delta bits (map entry == b + d, map missed)
  int64_t wasted_delta[3] = {};
  uint64_t has_entry[3] = {}, agree[3] = {}, agree_hit[3] = {};
  // Explicit (v1) cases that another predictor would hit:
  // 0 fresh F, 1 m(b-1)+1, 2 m(b+1)-1, 3 role delta, 4 last def + 1
  uint64_t would[3][5] = {};
  uint64_t explicit_small[3] = {};  // |residual| <= 2
};

struct QConfig {
  uint8_t block_fams = 7;  // within-block families (7 = the v1 families)
  uint8_t s1_fams = 0;     // stage-1 snapshot families; 0 = none
  uint8_t age = 0;         // warm_root::AgePolicy
  uint8_t select = kSelHub;
  // V1.5c ID restoration mode (arxp_v15c_ids.inc kId* bits); 0 = v1. A
  // nonzero mode writes the ARXC container (see below).
  uint8_t id_mode = 0;
  IdStats* id_stats = nullptr;  // optional encoder accounting
  uint8_t str_cap = 0;  // 1: kCodecStrCap semantics
};

// Process-wide string-history transfer counters (encoder and decoder):
// transfers of the family, bytes deep-copied (history, pool), history bytes
// moved by trimming, transfers that trimmed history, pool strings dropped,
// and the largest history / pool carried into a member or snapshot.
struct StrStats {
  uint64_t transfers = 0, hist_copied = 0, hist_moved = 0, pool_copied = 0,
           trims = 0, pool_drops = 0, max_hist = 0, max_pool = 0;
};
StrStats GetStrStats();
void ResetStrStats();

struct QStats {
  uint32_t stage2_coded = 0;
  uint32_t selected = 0;     // stage-2 blocks warmed from a snapshot
  uint32_t snapshots = 0;    // stage-1 blocks publishing one
  uint64_t block_encodes = 0;  // block encodes attempted (all candidates)
  uint32_t s1_blocks = 0, s2_blocks = 0, stored_blocks = 0;
  // Wall time inside the block coder (every candidate encode) and its
  // stage-1 decodes; the rest of EncodeQ is layout, cost passes and plans.
  double code_ms = 0, s1_decode_ms = 0;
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
