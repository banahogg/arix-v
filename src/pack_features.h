// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// Format-feature coverage of ARXP v2 decoding
// (docs/development/pack-feature-coverage.md): which combinations of the
// layout choices that docs/format-arxp.md §6 allows a decode exercised.
// Line coverage cannot see these. The stage-1 publish bug, where a stage-1
// delta member was used as a stage-2 base, only needed lines that other
// layouts already ran.
//
// The decoder records features only in builds with ARIXV_PACK_FEATURES=1
// (pack_feature_gate and the libFuzzer harnesses). Elsewhere Hit() compiles
// to nothing.

#ifndef ARIXV_PACK_FEATURES_H_
#define ARIXV_PACK_FEATURES_H_

#include <cstddef>
#include <cstdint>

#if defined(ARIXV_PACK_FEATURES) && (ARIXV_PACK_FEATURES != 0)
#define ARIXV_PACK_FEATURES_ON 1
#else
#define ARIXV_PACK_FEATURES_ON 0
#endif

namespace arixv {
inline namespace v1 {
namespace pack {
namespace features {

// Member kinds (§6.3). kStored is a non-empty member of a stored block.
enum Kind : uint8_t { kEmpty, kDup, kDelta, kArx2, kStored, kNumKinds };

enum Feature : uint32_t {
  // A member of each kind, in a stage-1 or a stage-2 block (+ Kind).
  kMemberStage1 = 0,
  kMemberStage2 = kMemberStage1 + kNumKinds,
  // A delta base of each kind (+ Kind): an earlier member of the same
  // block, or a stage-1 member used by a stage-2 block.
  kBaseInBlock = kMemberStage2 + kNumKinds,
  kBaseShared = kBaseInBlock + kNumKinds,
  // The source of a duplicate, likewise (+ Kind).
  kDupInBlock = kBaseShared + kNumKinds,
  kDupShared = kDupInBlock + kNumKinds,
  // A base whose ID positions (§6.2) differ from a full scan of its bytes.
  kBaseNotScanInBlock = kDupShared + kNumKinds,
  kBaseNotScanShared,
  // ...and a remapped copy from it whose output depends on that: a word
  // where the two position lists disagree and the remap is not the
  // identity. Only these layouts tell the two rules apart.
  kPositionsDecideInBlock,
  kPositionsDecideShared,
  // Command-stream choices (§6.3).
  kResidual,
  kMultiBase,
  kRepeatedBase,     // one member in two slots
  kSwitchBase,
  kExplicitHeader,   // same_hdr clear
  kBoundDelta,       // bound differs from slot 0's
  kRemap,
  kNoRemap,
  kRemapRuns,
  kRemapOverrides,
  kLiteralSpan,
  kCopyAfterCopy,    // copy-flag context 1
  kSourceOffset,     // a copy not at the slot's expected position
  kPatch,
  kPatchSameDelta,
  kCount
};

#if ARIXV_PACK_FEATURES_ON
void Hit(uint32_t f);
// Copies the features hit since the last call into out[kCount] (1 if hit)
// and clears them. `out` may be null. Callers that verify a round trip
// take the features before decoding and again after the bytes match.
void Take(uint8_t* out);
// "member.stage1.delta" and so on; nullptr for f >= kCount.
const char* Name(uint32_t f);
#else
inline void Hit(uint32_t) {}
#endif

}  // namespace features
}  // namespace pack
}  // namespace v1
}  // namespace arixv

#endif  // ARIXV_PACK_FEATURES_H_
