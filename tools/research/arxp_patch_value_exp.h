// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: Causal ARXP v2 patch-value prediction and coding experiments
// built on top of tools/research/arxp_trace.h without modifying production
// codec sources or the v2 bitstream format.
//
// See docs/development/arxp-patch-value-experiment.md.

#ifndef ARIXV_TOOLS_RESEARCH_ARXP_PATCH_VALUE_EXP_H_
#define ARIXV_TOOLS_RESEARCH_ARXP_PATCH_VALUE_EXP_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "arxp_trace.h"

namespace arixv_trace {
namespace patch_exp {

// Richer causal PatchPredictor compatible with unmodified
// arixv_trace::ScorePatchValues (isolates predictor gains from coder gains).
std::unique_ptr<PatchPredictor> MakeRichTracePredictor();

// Practical decoder-available causal modes (all strictly causal, zero base
// instruction framing, bounded O(1) per-patch state, fresh models per block).
enum class PracticalMode : uint8_t {
  // Zero learned cache: !at_id remap lookup + recent offsets + base-slot
  // linear history + neighbor/literal IDs + clean per-source/signed-escape
  // coding. (~1 KiB stack state per member.)
  kNoCache,
  // 1024-entry direct-mapped cache (12 KiB per block, O(1) generation clear)
  // updated ONLY on patches (zero extra work on unpatched copied IDs), plus
  // full Tier-1/Tier-2 causal predictors and clean coding.
  kPatchOnly,
  // 1024-entry direct-mapped cache updated on copied IDs and patches,
  // Tier-1 only (!at_id remap, agreement/dynamic-order learned vs same-delta,
  // base-neighbor +-4 interpolation) + interpolation-anchored signed escape.
  // No Tier-2 candidate list, no literal-span ID tracking.
  kTier1,
  // 1024-entry direct-mapped cache updated on copied IDs and patches,
  // Tier-1 (+-8 base-neighbor interpolation) + compact Tier-2 (up to 12
  // candidates: recent slot/member offsets, base-slot raw delta, neighboring
  // and literal-span IDs) + anchored signed escape. Always-on per block.
  kTier2,
  // Same decoder as kTier2, with encoder-side per-block mode selection using
  // the already-charged 1-bit block flag (falls back to baseline coding on
  // any block where baseline is cheaper).
  kTier2BlockOpt,
};

const char* PracticalModeName(PracticalMode mode);

// Optional observer called strictly in decode order to verify causality
// (lookahead-mutation regression tests).
struct CausalDecision {
  uint32_t block = 0;
  uint32_t member = 0;
  uint32_t slot = 0;
  uint32_t dst = 0;
  uint32_t base_word = 0;
  uint32_t mapped = 0;
  bool at_id = false;
  uint32_t num_t1 = 0;
  uint32_t t1_vals[8] = {};
  uint8_t t1_srcs[8] = {};
  uint32_t num_t2 = 0;
  uint32_t t2_vals[16] = {};
  uint32_t escape_anchor = 0;
};

class CausalObserver {
 public:
  virtual ~CausalObserver() = default;
  virtual void OnPredict(const CausalDecision& d) = 0;
  virtual void OnAfterPatch(uint32_t actual, double bits) = 0;
};

struct PracticalScore {
  std::string name;
  PracticalMode mode = PracticalMode::kTier2;
  uint64_t patches = 0;
  uint64_t id_patches = 0;
  uint64_t t1_hits = 0;
  uint64_t t2_hits = 0;
  uint64_t escapes = 0;
  uint64_t copied_id_updates = 0;  // cache updates on unpatched copied IDs
  uint64_t literal_id_updates = 0; // neighbor updates from literal spans
  uint32_t blocks_with_patches = 0;
  uint32_t blocks_using_new = 0;
  uint32_t blocks_regressed = 0;       // blocks where net saving < 0
  double worst_block_net_bytes = 0.0;  // minimum per-block net saving (bytes)

  // Coding comparison (no format overhead):
  double baseline_bits = 0.0;       // kModelBits (exact pack patch-value cost)
  double replay_bits = 0.0;         // kEstimate (causal model cost)
  double coding_saving_bytes = 0.0; // (baseline_bits - replay_bits) / 8

  // Hypothetical format overhead (always charged for practical proposals):
  double mode_signal_bits = 0.0;  // 1 bit per coded block with patches
  int64_t framing_bytes = 0;      // change in command-length varints
  double net_bytes = 0.0;         // coding_saving_bytes - signal/8 - framing

  // Optional real RangeEncoder + RangeDecoder lossless verification:
  bool roundtrip_checked = false;
  bool roundtrip_ok = false;
  uint64_t encoded_patch_stream_bytes = 0;
};

PracticalScore ScorePracticalPatchValues(const Trace& t, PracticalMode mode,
                                         bool verify_roundtrip = false,
                                         CausalObserver* observer = nullptr);

// Optimistic bounds (strictly CostKind::kOracle; never comparable directly
// to decoder-available estimates without noting their oracle assumptions).
struct OptimisticBounds {
  uint64_t patches = 0;
  double baseline_bits = 0.0;

  // Bound 1: Hard ceiling if every patch value cost 0 bits (framing-adjusted).
  int64_t zero_val_framing_bytes = 0;
  double zero_val_net_bytes = 0.0;

  // Bound 2: Unbounded per-member + block maps + base instruction (opcode,
  // word_in_inst) context + wide Tier-1/Tier-2/next-remapped candidates,
  // scored with whole-pack static order-0 empirical entropy (no table cost,
  // oracle per-block best-of-two, no mode bit).
  uint64_t rich_hits = 0;
  uint64_t rich_escapes = 0;
  double rich_static_bits = 0.0;
  int64_t rich_static_framing_bytes = 0;
  double rich_static_net_bytes = 0.0;
};

OptimisticBounds ScoreOptimisticBounds(const Trace& t);

// Runs the full experiment suite on `t` and emits Reports compatible with
// arxp_trace::ReportText / arxp_trace::ReportJson:
//   - patch-null (baseline reconciliation)
//   - patch-learned (existing reference predictor)
//   - patch-rich-trace (richer PatchPredictor on unmodified ScorePatchValues)
//   - practical-nocache, practical-patchonly, practical-tier1,
//     practical-tier2, practical-tier2-blkopt
//   - oracle-bounds (strictly kOracle)
std::vector<Report> RunPatchValueSuite(const Trace& t,
                                       bool verify_roundtrip = false);

}  // namespace patch_exp
}  // namespace arixv_trace

#endif  // ARIXV_TOOLS_RESEARCH_ARXP_PATCH_VALUE_EXP_H_
