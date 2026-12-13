// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: Warm-root container prototype built on top of frozen
// rich-local (ARXK -> private ARXW tag). Preserves two-stage block-level
// parallel independence, charges all metadata, signalling, framing and
// per-block / whole-pack fallbacks.
#ifndef ARIXV_TOOLS_RESEARCH_ARXP_WARM_ROOT_H_
#define ARIXV_TOOLS_RESEARCH_ARXP_WARM_ROOT_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "arxp_live.h"
#include "arxp_trace.h"
#include "arxp_warm_root_stream.h"

namespace arixv_trace::warm_root {

namespace wr = ::arixv::warm_root;

// Pack-level codec_flags (container header byte 6, already present in ARXP).
inline constexpr uint8_t kPackNeedS1Model = 1u << 0;
inline constexpr uint8_t kPackNeedS1Bases = 1u << 1;
inline constexpr uint8_t kPackS1ExtFams = 1u << 2;
inline constexpr uint8_t kPackNeedS1DeltaBases = 1u << 3;
inline constexpr uint8_t kPackS1ModelFirstOnly = 1u << 4;

// Per-block mode byte layout (replaces ARXK's mode byte; bits 0..3 identical):
//   0x00: refitted v2 block fallback
//   bits 0..3: ARXK flags (1=exp cmds, 2=resumable res, 4=graph, 8=win8)
//   bits 4..6: wire root_mode (0..7):
//     0 = independent ARX2 roots (exact rich-local)
//     1 = cont-cold
//     2 = warm-v1  (opcode+count+enum, carry)
//     3 = warm-ext (kFamExtAll, carry)
//     4 = v1-fast  (kFamV1, adapt=false)
//     5 = v1       (kFamV1, adapt=true)
//     6 = v1-ext   (kFamExtAll, adapt=true)
//     7 = v1-fast-ext (kFamExtAll, adapt=false)
//   bit 7: has_root_meta (1 extra byte follows mode byte before cmd_len varint)
//     meta byte:
//       bits 0..4: s1_model_sel (0 = none, 1..31 = Stage-1 block index + 1)
//       bit 5:     use_s1_bases (Stage-2 v1 root stream sees Stage-1 v1 bases)
//       bit 6:     warm_residual (residual starts warm from latest/S1 model)
//       bit 7:     reserved (0)
inline constexpr uint8_t kBlockHasRootMeta = 1u << 7;
inline constexpr uint8_t kMetaUseS1Bases = 1u << 5;
inline constexpr uint8_t kMetaWarmResidual = 1u << 6;

struct Policy {
  const char* name = "";
  // Candidate wire root modes (1..7) the encoder may try per block (in addition
  // to 0 = independent ARX2). Empty means pure rich-local baseline.
  std::vector<uint8_t> try_root_modes;
  bool allow_s1_model = false;
  bool pick_best_s1_model = false;  // else use s1 block 0 only
  bool allow_s1_bases = false;
  bool include_s1_delta_bases = false;
  bool allow_warm_residual = false;
  // Optional overrides for family/age ablation studies (0 = use wire default).
  uint32_t override_families = 0;
  wr::AgePolicy override_age = wr::AgePolicy::kCarry;
  bool use_override = false;
};

struct BakeReport {
  unsigned block_fallbacks_to_v2 = 0;
  unsigned warm_root_blocks = 0;
  unsigned warm_root_mode_counts[8] = {};
  unsigned s1_meta_bytes = 0;
  unsigned warm_res_blocks = 0;
  size_t s1_model_mem_bytes = 0;
  size_t s1_base_mem_bytes = 0;
  double bake_ms = 0.0;
  double root_plan_ms = 0.0;
  double root_encode_ms = 0.0;
  uint64_t root_copied_insts = 0;
  uint64_t root_total_insts = 0;
  bool pack_fallback_to_v2 = false;
};

struct DecodeTimings {
  double total_ms = 0.0;
  double stage1_ms = 0.0;
  double publish_ms = 0.0;
  double stage2_ms = 0.0;
  size_t s1_model_mem_bytes = 0;
  size_t s1_base_mem_bytes = 0;
};

// Built-in experiment policies.
std::vector<Policy> AllPolicies();
bool FindPolicy(const std::string& name, Policy* out);

// Bake a complete ARXW (or ARXK/ARXP fallback) pack from a refitted Trace.
bool BakeWarmPack(const Trace& refit, const Policy& policy,
                  std::vector<uint8_t>* out, BakeReport* report);

// Decode a baked pack with `workers` threads into pre-sized `out` buffers.
// Pass `override_cfg` only when `policy.use_override` was true at bake time.
bool DecodeWarmPack(const std::vector<uint8_t>& bytes, unsigned workers,
                    std::vector<std::vector<uint8_t>>& out,
                    const Policy* override_policy = nullptr,
                    DecodeTimings* timings = nullptr);

// Decode with an existing persistent worker pool (for low-noise timed loops).
class WorkerPool;
struct WorkerPoolDeleter {
  void operator()(WorkerPool*) const;
};
using WorkerPoolPtr = std::unique_ptr<WorkerPool, WorkerPoolDeleter>;
WorkerPoolPtr CreateWorkerPool(unsigned workers);
bool DecodeWarmPackWithPool(const std::vector<uint8_t>& bytes, WorkerPool& pool,
                            std::vector<std::vector<uint8_t>>& out,
                            const Policy* override_policy = nullptr,
                            DecodeTimings* timings = nullptr);

struct OracleReport {
  uint32_t num_roots = 0;
  size_t standalone_root_bytes = 0;
  size_t global_warm_v1_bytes = 0;
  size_t global_warm_ext_bytes = 0;
  size_t global_v1_bytes = 0;
  size_t global_v1_ext_bytes = 0;
  double v1_plan_ms = 0.0;
  uint64_t v1_copied_insts = 0;
  uint64_t v1_total_insts = 0;
};

bool EvaluateGlobalOracles(const Trace& trace, OracleReport* report);

uint64_t Fnv1a64(const std::vector<uint8_t>& bytes);

}  // namespace arixv_trace::warm_root

#endif  // ARIXV_TOOLS_RESEARCH_ARXP_WARM_ROOT_H_
