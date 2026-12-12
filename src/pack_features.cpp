// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// Feature-coverage counters (src/pack_features.h). Empty unless
// ARIXV_PACK_FEATURES=1.

#include "pack_features.h"

#if ARIXV_PACK_FEATURES_ON

#include <atomic>
#include <string>
#include <vector>

namespace arixv {
inline namespace v1 {
namespace pack {
namespace features {
namespace {

// Atomics: the two-stage API may decode blocks on several threads.
std::atomic<uint8_t> g_hits[kCount];

std::vector<std::string> MakeNames() {
  static const char* const kKinds[kNumKinds] = {"empty", "dup", "delta",
                                                "arx2", "stored"};
  static const char* const kGroups[] = {
      "member.stage1.", "member.stage2.", "base.in-block.", "base.shared.",
      "dup-source.in-block.", "dup-source.shared."};
  std::vector<std::string> n(kCount);
  for (uint32_t g = 0; g < 6; ++g) {
    for (uint32_t k = 0; k < kNumKinds; ++k) {
      n[g * kNumKinds + k] = std::string(kGroups[g]) + kKinds[k];
    }
  }
  n[kBaseNotScanInBlock] = "base.in-block.positions-not-scan";
  n[kBaseNotScanShared] = "base.shared.positions-not-scan";
  n[kPositionsDecideInBlock] = "base.in-block.positions-decide-output";
  n[kPositionsDecideShared] = "base.shared.positions-decide-output";
  n[kResidual] = "residual";
  n[kMultiBase] = "delta.multi-base";
  n[kRepeatedBase] = "delta.repeated-base";
  n[kSwitchBase] = "delta.switch-base";
  n[kExplicitHeader] = "delta.explicit-header";
  n[kBoundDelta] = "delta.bound-delta";
  n[kRemap] = "delta.remap";
  n[kNoRemap] = "delta.no-remap";
  n[kRemapRuns] = "delta.remap-runs";
  n[kRemapOverrides] = "delta.remap-overrides";
  n[kLiteralSpan] = "delta.literal-span";
  n[kCopyAfterCopy] = "delta.copy-after-copy";
  n[kSourceOffset] = "delta.source-offset";
  n[kPatch] = "delta.patch";
  n[kPatchSameDelta] = "delta.patch-same-delta";
  return n;
}

}  // namespace

void Hit(uint32_t f) {
  if (f < kCount) g_hits[f].store(1, std::memory_order_relaxed);
}

void Take(uint8_t* out) {
  for (uint32_t f = 0; f < kCount; ++f) {
    const uint8_t v = g_hits[f].exchange(0, std::memory_order_relaxed);
    if (out) out[f] = v;
  }
}

const char* Name(uint32_t f) {
  static const std::vector<std::string> names = MakeNames();
  return f < kCount ? names[f].c_str() : nullptr;
}

}  // namespace features
}  // namespace pack
}  // namespace v1
}  // namespace arixv

#endif  // ARIXV_PACK_FEATURES_ON
