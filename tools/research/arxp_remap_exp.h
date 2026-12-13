// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: Causal remap-table encoding experiments on frozen ARXP v2
// decision traces (tools/research/arxp_trace.h).
//
// Keeps all copy-span ID mappings fixed (zero change to spans, patches, or
// decoded module bytes). Separates optimistic/oracle bounds from practical
// decoder-available causal estimates, enforces parallel block independence,
// and charges hypothetical mode signalling and command-length varint framing.
//
// Nothing here touches src/ or include/. Built only when
// ARIXV_BUILD_RESEARCH_PACK=ON.

#ifndef ARIXV_TOOLS_RESEARCH_ARXP_REMAP_EXP_H_
#define ARIXV_TOOLS_RESEARCH_ARXP_REMAP_EXP_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "arxp_trace.h"

namespace arixv_trace {
namespace remap_exp {

// Parallelism visibility scope for cross-module remap predictors.
enum class Scope : uint8_t {
  // No cross-member state at all (local run/override coding only).
  kLocalOnly,
  // Strictly within each block (zero stage-1 -> stage-2 remap publication).
  kBlockOnly,
  // Stage-1 blocks run independently, then publish read-only sparse remap
  // state across the existing stage-1 -> stage-2 barrier. Stage-2 blocks
  // remain strictly independent of each other.
  kStage1PlusBlock,
  // ORACLE ONLY: pools all earlier blocks in pack order, violating parallel
  // block independence. Used solely for optimistic upper bounds.
  kCrossBlockOracle,
};

// What historical edges a cross-module predictor stores after a member finishes.
enum class EdgeSource : uint8_t {
  // Only the decoded sparse remap tables (runs + overrides). Zero copy-loop
  // instrumentation; tiny per-block memory.
  kRemapOnly,
  // Decoded remap tables plus observed (base_id, final_id) pairs from finished
  // copy spans of earlier members.
  kRemapAndSpans,
};

// Fidelity requirement for reconstructing a slot's remap table.
enum class Fidelity : uint8_t {
  // Exact frozen (runs, overrides) list and exact map[0..map_size-1] everywhere.
  kExactRunsOvs,
  // Exact map[x] on every active base ID looked up by any copy span of the
  // slot (keeping every remapped word, span, and patch bit-identical).
  kActiveEquiv,
};

// ---- Causal Remap Predictor Interface ---------------------------------------
// Causal by construction: callbacks never receive the Trace, a raw record
// index into it, or oracle data. Only decoder-available state is passed in
// strict decode order:
//   BeginStage1 / BeginBlock(block, stage)
//   Per delta member:
//     For each slot sl = 0..num_bases-1:
//       PredictRemap(ctx, &candidates)   // before decoding slot sl's remap
//       ObserveRemapSlot(obs)            // after decoding slot sl's remap
//     ObserveFinishedMember(m_obs)       // after all spans/patches of member
//   EndBlock(block)
//
// In kStage1PlusBlock, each stage-1 block runs with an isolated predictor
// instance, exports a read-only Stage1Snapshot at EndBlock, and stage-2 blocks
// receive only the merged read-only stage-1 snapshots (never sibling stage-2
// blocks).

struct RemapSlotContext {
  uint32_t block = 0;         // opaque block key
  uint8_t stage = 2;          // 1 or 2
  uint32_t member = 0;        // opaque member key (decode order)
  uint32_t slot = 0;          // 0..num_bases-1
  uint32_t num_bases = 0;
  uint32_t base_member = 0;   // opaque key of this slot's base member
  uint32_t map_size = 0;      // base's max_id + 1
  int32_t bound_delta = 0;    // member's header bound_delta
  // Sorted distinct ID values occurring at base_member's ID positions.
  // Valid during the call only.
  const uint32_t* base_distinct = nullptr;
  size_t num_base_distinct = 0;
};

struct RemapSlotObservation {
  uint32_t member = 0;
  uint32_t slot = 0;
  uint32_t base_member = 0;
  uint32_t map_size = 0;
  bool remap = false;
  // Decoded runs and overrides of this slot when identity-based (valid during
  // the call only).
  const Run* runs = nullptr;
  size_t num_runs = 0;
  const Override* ovs = nullptr;
  size_t num_ovs = 0;
  // Reconstructed sparse partial map[0..map_size-1] (kNone = unmapped/interpolated
  // don't-care, valid during the call only). Strictly decoder-available.
  const uint32_t* partial_map = nullptr;
};

struct SlotSpanPairs {
  uint32_t base_member = 0;
  uint32_t base_map_size = 0;
  const IdPair* pairs = nullptr;
  size_t num_pairs = 0;
};

struct FinishedMemberObservation {
  uint32_t member = 0;
  uint32_t max_id = 0;
  const SlotSpanPairs* slots = nullptr;
  size_t num_slots = 0;
};

// One predicted map of length `map_size`: `map[x]` is the interpolated dense
// prediction used to code/decode; `partial[x]` holds the exact non-interpolated
// entries (kNone where interpolated) so downstream graph composition does not
// propagate extrapolated don't-cares.
struct PriorCandidate {
  std::vector<uint32_t> map;
  std::vector<uint32_t> partial;
};

// Telemetry collected from causal graph queries and retained state.
struct PredictorStats {
  uint64_t bfs_nodes_visited = 0;
  uint64_t compositions = 0;
  uint64_t peak_block_history_bytes = 0;
  uint64_t stage1_published_bytes = 0;
  uint64_t distinct_id_scans = 0;
  uint64_t distinct_id_words = 0;
};

// Snapshot of a single stage-1 block's causal graph edges (opaque to callers).
struct Stage1Snapshot;
struct Stage1SnapshotDeleter {
  void operator()(Stage1Snapshot* p) const;
};
using Stage1SnapshotPtr =
    std::unique_ptr<Stage1Snapshot, Stage1SnapshotDeleter>;

class RemapPredictor {
 public:
  virtual ~RemapPredictor() = default;
  virtual const char* Name() const = 0;
  virtual void ResetForBlock(uint32_t /*block*/, uint8_t /*stage*/,
                             const Stage1Snapshot* /*stage1_readonly*/) {}
  virtual void BeginMember(uint32_t /*member*/, uint32_t /*num_bases*/) {}
  virtual void PredictRemap(const RemapSlotContext& ctx,
                            std::vector<PriorCandidate>* out) = 0;
  virtual void ObserveRemapSlot(const RemapSlotObservation& obs) = 0;
  virtual void ObserveFinishedMember(const FinishedMemberObservation& obs) = 0;
  virtual Stage1SnapshotPtr ExportStage1Snapshot() const { return nullptr; }
  virtual PredictorStats Stats() const { return {}; }
};

// Merges per-block stage-1 snapshots into one read-only snapshot for stage 2.
Stage1SnapshotPtr MergeStage1Snapshots(
    const std::vector<Stage1SnapshotPtr>& parts);

// Factory for the merged-composition + sibling causal graph predictor.
struct GraphPredictorOptions {
  EdgeSource edge_source = EdgeSource::kRemapAndSpans;
  uint32_t max_bfs_depth = 6;
  uint32_t max_bfs_visited = 64;
  uint32_t max_edges_per_node = 12;
  uint32_t max_siblings = 2;
  bool one_candidate_only = false;
};
std::unique_ptr<RemapPredictor> MakeGraphRemapPredictor(
    const GraphPredictorOptions& opts = {});
std::unique_ptr<RemapPredictor> MakeNullRemapPredictor();

// ---- Experiment Configuration & Scoring -------------------------------------
struct RemapScoreOptions {
  std::string name;
  Scope scope = Scope::kBlockOnly;
  Fidelity fidelity = Fidelity::kActiveEquiv;
  EdgeSource edge_source = EdgeSource::kRemapAndSpans;

  // Local run/override coding options (when all false and no prior -> baseline).
  bool use_local_coder = true;
  bool use_base_rank = true;
  // Preserve Tier 1 lookups at non-ID patches, including in the rank alphabet.
  bool tier1_lookups = false;
  bool use_split_first = true;
  bool use_target_contig = true;
  bool use_signed_delta = true;

  // Residual segmentation max gap (BuildRemap uses 64).
  uint32_t max_run_gap = 64;

  // Graph predictor options (ignored when scope == kLocalOnly).
  GraphPredictorOptions graph_opts{};

  // Charge hypothetical format option overhead (1 mode bit per coded block with
  // delta bases + command-length varint framing delta). Off for baseline
  // reconciliation and zero-overhead oracle bounds.
  bool as_format_option = true;
  // ORACLE ONLY: suppress per-slot prior signalling bits.
  bool oracle_zero_signal = false;
};

struct BlockRemapDelta {
  uint32_t block = 0;
  uint8_t stage = 2;
  double baseline_bits = 0;
  double replay_bits = 0;
  double mode_signal_bits = 0;
  int64_t framing_bytes = 0;
  double net_bytes = 0;
};

struct RemapScore {
  std::string name;
  CostKind cost_kind = CostKind::kEstimate;
  uint64_t pack_bytes = 0;
  uint64_t total_slots = 0;
  uint64_t remapped_slots = 0;
  uint64_t prior_offered_slots = 0;
  uint64_t prior_used_slots = 0;
  uint32_t blocks_with_bases = 0;
  uint32_t blocks_improved = 0;
  uint32_t blocks_regressed = 0;
  double worst_block_regression_bytes = 0;  // <= 0 when a block regresses

  // Coding comparison (no format overhead):
  double baseline_bits = 0;  // kModelBits: all 8 remap fields in pack
  double replay_bits = 0;    // kEstimate or kOracle
  double coding_saving_bytes = 0;

  // Verification flags:
  bool baseline_reproduced = false;
  bool fixed_mappings_verified = false;
  bool exact_table_verified = false;

  // Hypothetical format overhead (0 when !as_format_option):
  double mode_signal_bits = 0;
  int64_t framing_bytes = 0;
  double net_bytes = 0;

  // Static order-0 entropy of emitted residual symbols (kOracle diagnostic).
  double residual_static0_bits = 0;

  // CPU & memory telemetry:
  PredictorStats stats{};
  std::vector<BlockRemapDelta> per_block;
};

// Scores a RemapPredictor on `t` under `opts`. If `custom_predictor` is
// non-null, uses it directly (for causality/isolation tests); otherwise creates
// the predictor specified by `opts`.
RemapScore ScoreRemap(const Trace& t, const RemapScoreOptions& opts,
                      RemapPredictor* custom_predictor = nullptr);

// Real RangeEncoder / RangeDecoder round-trip of all remap tables in `t` under
// `opts` (must be practical causal: scope != kCrossBlockOracle and
// !oracle_zero_signal). Verifies that an independent causal decoder recovers
// exact fixed mappings (and exact full tables for kExactRunsOvs) from real
// range-coded bytes, and returns the total actual range-coded remap bytes.
struct RoundTripResult {
  bool ok = false;
  std::string error;
  uint64_t total_coded_bytes = 0;
  double total_model_bits = 0;
  uint64_t slots_verified = 0;
};
RoundTripResult RoundTripRemapCodec(const Trace& t,
                                    const RemapScoreOptions& opts);

// ---- Registered Experiments -------------------------------------------------
std::vector<std::string> RemapExperimentNames();
bool RunRemapExperiment(const Trace& t, const std::string& name, Report* out);
bool GetRemapScoreOptions(const std::string& name, RemapScoreOptions* out);

}  // namespace remap_exp
}  // namespace arixv_trace

#endif  // ARIXV_TOOLS_RESEARCH_ARXP_REMAP_EXP_H_
