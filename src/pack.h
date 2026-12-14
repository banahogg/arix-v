// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// Internal interface of the ARXP shader-pack implementation
// (docs/format-arxp.md):
//  - block codec, in src/pack_block.inc (compiled into src/model.cpp, since
//    it drives the model through CodeModule's hook interface);
//  - container and two-stage decode, in src/arixv_pack.cpp;
//  - encoder layout policy and header writer, in src/arixv_pack_encode.cpp.

#ifndef ARIXV_PACK_H_
#define ARIXV_PACK_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <vector>

#include "arixv/arixv.h"

namespace arixv {
inline namespace v1 {
namespace pack {

inline constexpr uint8_t kMagic[4] = {'A', 'R', 'X', 'P'};
inline constexpr uint8_t kVersion = 1;
// Version 2: the same container with bulk copy-and-patch blocks
// (src/pack_bulk.h); codec_flags must be 0.
inline constexpr uint8_t kVersionBulk = 2;
// pack_flags (header byte 5).
inline constexpr uint8_t kPackImplicitOrder = 1;
// codec_flags (header byte 6): options of every coded block.
inline constexpr uint8_t kCodecWarm = 1;        // warm statistics
inline constexpr uint8_t kCodecFastDecode = 2;  // no-adapt train-through
inline constexpr uint8_t kCodecMask = 3;
inline constexpr uint32_t kMaxModules = 1u << 20;
inline constexpr uint64_t kMaxSpan =
    static_cast<uint64_t>(std::numeric_limits<std::ptrdiff_t>::max());

// FNV-1a 64, the header checksum.
inline uint64_t Fnv1a(const uint8_t* p, size_t n,
                      uint64_t h = 0xcbf29ce484222325ull) {
  for (size_t i = 0; i < n; ++i) {
    h ^= p[i];
    h *= 0x100000001b3ull;
  }
  return h;
}

// A decoded member that later members may copy from or duplicate: plain
// pointers, so the data can live in a block's own storage or in scratch.
struct SharedMember {
  const uint8_t* bytes = nullptr;  // module bytes
  size_t size = 0;
  bool valid = false;              // a copy source (fields below set)
  const uint32_t* words = nullptr; // whole module, native order
  size_t nwords = 0;
  const uint32_t* starts = nullptr;  // frame start offsets, nframes + 1
  size_t nframes = 0;
  const uint8_t* mask = nullptr;     // per body word: 0 other, 1 def, 2 use
};

// One decoded block member, owned. Structurally coded members keep their
// bytes in `words`; the others in `bytes`.
struct DecodedMember {
  std::vector<uint32_t> words;
  std::vector<uint8_t> bytes;
  std::vector<uint32_t> starts;  // copy sources only
  std::vector<uint8_t> mask;     // copy sources only
  bool structural = false;
  bool valid = false;            // a copy source
  const uint8_t* data() const {
    return structural ? reinterpret_cast<const uint8_t*>(words.data())
                      : bytes.data();
  }
  size_t size() const { return structural ? words.size() * 4 : bytes.size(); }
};

bool HostIsLittleEndian();

// One planned copy: instruction `at` of a member copies `len` instructions
// starting at instruction `pos` of member `base` (global index: shared
// members first).
struct Copy {
  uint32_t at, base, pos, len;
};

// Decodes one coded block payload: `count` members with the given sizes in
// coding order, after `ns` shared members. The payload must be consumed
// exactly. On error `*out` is unspecified.
arixv_status DecodeBlock(const uint8_t* payload, size_t payload_size,
                         uint8_t codec_flags, const uint64_t* sizes,
                         uint32_t count, const SharedMember* shared,
                         size_t ns, std::vector<DecodedMember>* out);

#if defined(ARIXV_ENCODER) && (ARIXV_ENCODER != 0)
struct ModuleView {
  const uint8_t* data = nullptr;
  size_t size = 0;
};

using Plan = std::vector<std::vector<Copy>>;  // per member, sorted by `at`

// Greedy copy planner over the block's members, with the shared members as
// extra copy sources. `plan` gets one entry per member.
void PlanBlock(const ModuleView* modules, size_t count,
               const SharedMember* shared, size_t ns, Plan* plan);

// Encodes one block payload following `plan` (copies are an encoder
// choice; the decoder needs no plan). Returns false only on an internal
// inconsistency.
bool EncodeBlock(const ModuleView* modules, size_t count, const Plan& plan,
                 uint8_t codec_flags, const SharedMember* shared, size_t ns,
                 std::vector<uint8_t>* payload);

// Test hook: the planner's integer log2, floor(log2(x) * 2^16), x >= 1.
int64_t Log2Q16(uint64_t x);

// Test and tooling hook: instruction frames and per-body-word ID roles
// (0 other, 1 result ID, 2 ID use) exactly as the model codes the module,
// i.e. the copy-source view of it. False unless model-eligible.
struct FrameSpan {
  uint32_t begin;   // body word index
  uint32_t nwords;
};
bool ModuleIdRoles(const uint8_t* data, size_t size,
                   std::vector<FrameSpan>* frames, std::vector<uint8_t>* mask);

// Research only (docs/development/arxp-v15a.md): copy-planner knobs for the
// frozen v1 format. The defaults are the production planner exactly.
struct V1PlanKnobs {
  // Permille scale of the literal cost a copied instruction saves.
  int32_t lit_pm = 1000;
  // Extra estimated net saving (Q16 bits) a copy must exceed.
  int64_t bias_q16 = 0;
  // Index candidates tried per position, most recent first.
  uint32_t depth = 8;
  // Past `depth`, scan up to this many more index entries for candidates
  // in members this target already copied from (their ID maps are warm),
  // taking at most `pref_max` of them.
  uint32_t pref = 0;
  uint32_t pref_max = 8;
  // Literal costs: 0 each module coded alone (production); 1 the block's
  // own model chain in coding order (WARM carries statistics, so these are
  // the in-context costs the coder pays in adapt mode).
  uint8_t cost = 0;
  // Research (docs/development/arxp-v15c.md): ID-restoration cost model.
  // 0 v1's (map, delta, else an explicit ID); 1 also a defs-only running
  // delta and a neighbour-mapping candidate (V1.5c's ARXC restoration).
  uint8_t ids = 0;
};
// Multi-plan entry: plans[i] follows knobs[i]; literal cost passes are
// shared between knobs with the same `cost`. codec_flags selects WARM for
// cost 1.
void PlanBlockKnobs(const ModuleView* modules, size_t count,
                    const SharedMember* shared, size_t ns,
                    const V1PlanKnobs* knobs, size_t nknobs,
                    uint8_t codec_flags, std::vector<Plan>* plans);
// Research only (docs/development/arxp-v15b.md): replaces the v1 block
// coder inside the v1 layout policy, for private research formats. The
// layout, plans and stored-block rule stay EncodeV1's. Blocks are coded in
// order: every stage-1 block (index within stage 1), then every stage-2
// block.
class V1BlockCoder {
 public:
  virtual ~V1BlockCoder() = default;
  // One coded block payload following `plan` (may be called several times
  // per block, once per distinct plan).
  virtual bool Encode(uint32_t stage, uint32_t index, const ModuleView* m,
                      size_t count, const Plan& plan,
                      const SharedMember* shared, size_t ns,
                      std::vector<uint8_t>* payload) = 0;
  // The block's final choice (the payload kept, or stored) and its member
  // count; called for every block, including ones stored without Encode.
  virtual void Commit(uint32_t stage, uint32_t index, bool stored,
                      size_t count) = 0;
  // Decodes a kept stage-1 payload back into the shared members stage 2
  // sees (as DecodeBlock does for v1).
  virtual bool DecodeStage1(uint32_t index, const std::vector<uint8_t>& payload,
                            const uint64_t* sizes, uint32_t count,
                            std::vector<DecodedMember>* out) = 0;
};
// Research only: v1 encoder choices within the frozen v1 format (no new
// flags, unchanged decoder). Null EncodeParams::v1_tuning is production.
struct V1Tuning {
  V1PlanKnobs plan;
  // Per coded block, also encode under each of these and keep the smallest
  // payload (ties keep the earlier, `plan` first).
  std::vector<V1PlanKnobs> alternatives;
  // Stage-2 grouping forest: 0 production (whole-set plan parents, which
  // copy only from lower module indices); 1 similarity forest (the v2
  // n-gram maximum spanning forest, any direction).
  uint8_t order = 0;
  // Coding order in a block: 0 ascending module index (implicit header
  // order); 1 forest DFS order (explicit positions in the header); 2 with
  // order 1, the similarity forest's own (Prim) order. Also applies at
  // P = 1, where the whole pack is one block.
  uint8_t coding = 0;
  // Stage-1 hubs: 0 production (most copied from in the whole-set plan); 1
  // the largest summed similarity-forest edge weight to children (same
  // count and size limit).
  uint8_t hubs = 0;
  // Optional outputs: winning alternative per coded block (0 = plan).
  std::vector<uint32_t>* wins = nullptr;
  // Research block coder (private formats only); null codes v1 blocks.
  V1BlockCoder* coder = nullptr;
};
struct PlanTuning;
// Internal encoder entry point (arixv_pack_encode plus test-only knobs).
struct EncodeParams {
  uint32_t parallelism = 0;         // 0 = default
  uint32_t latency_budget_pct = 0;  // 0 = default
  uint64_t max_block_bytes = 0;
  uint8_t codec_flags = kCodecWarm;
  bool reverse_coding_order = false;  // test hook: explicit header positions
  // Version policy: kBulkOff emits v1; kBulkAuto the smaller of v1 and v2
  // (v2 on ties); kBulkOnly always v2. The default here stays v1 for the
  // internal tests; the public arixv_pack_encode defaults to kBulkAuto.
  uint8_t bulk = 0;
  // Version 2 layout knob (tests, fuzzing, experiments): 0 codes each
  // stage-1 module as its own block. n >= 1 chains the stage-1 modules in
  // similarity order, so later ones can be deltas of earlier ones, and cuts
  // the chain into about n blocks of similar size, each within the stage-1
  // size limit.
  uint32_t stage1_chains = 0;
  // Recut stage 2 using work measured during a trial encode.
  bool balance_stage2_work = false;
  // Explicit layouts bypass the bounded search (tests and benchmarks).
  bool single_layout = false;
  uint32_t hub_target = UINT32_MAX;
  uint32_t stage2_target = 0;
  // Version 2 span-planning policy (internal):
  //   kSpanPlanAuto:   post-remap extend/cut; byte-only at latency_budget_pct
  //                    >= 150 (default), scaling time weight linearly for < 150
  //   kSpanPlanLegacy: pre-Phase-1 greedy spans without post-remap refinement
  //   kSpanPlanSize:   post-remap extend/cut weighted for bytes only
  //   kSpanPlanFast:   post-remap extend/cut with fixed low-latency weight (8)
  //   kSpanPlanFastAccept: time_w=4 plus time-weighted delta-vs-ARX2
  //   kSpanPlanTw4:    post-remap extend/cut with fixed time_w=4 (delta_time=false)
  uint8_t span_plan = 0;
  // Research-only planner prices (tools/research/arxp_replan.cpp). Null, the
  // default, keeps the production planner exactly.
  const PlanTuning* tuning = nullptr;
  // Research-only v1 encoder choices (tools/research/arxp_v15a.cpp). Null,
  // the default, keeps the locked v1 encoder output exactly.
  const V1Tuning* v1_tuning = nullptr;
};
// Planner price scales in permille of the production estimates.
struct PlanPrices {
  int32_t literal_pm = 1000;    // residual word cost in span refinement
  int32_t match_pm = 1000;      // residual word gain of a candidate match
  int32_t kind_pm = 1000;       // residual estimate, delta against ARX2
  int32_t patch_pos_pm = 1000;  // patch position estimate
  int32_t patch_val_pm = 1000;  // patch value estimate
  int32_t remap_pm = 1000;      // remap table bytes against patched IDs
  int32_t command_pm = 1000;    // delta command estimate against ARX2
  int32_t frame_pm = 1000;      // span framing and split costs
};
// A coded block offered to PlanTuning::block_score: the stage-1 blocks
// already coded (none while stage 1 is coded) followed by the trial block.
struct BlockTrial {
  const ModuleView* modules = nullptr;
  std::vector<std::vector<uint32_t>> layout;
  std::vector<const std::vector<uint8_t>*> payloads;
  std::vector<uint8_t> stored;
  uint32_t s1 = 0;
};
// Research hooks, not reachable from the public API. `prices` apply to
// every block. With `block_score`, each coded block is also planned under
// every `alternatives` entry and keeps the lowest score (ties keep the
// earlier set, `prices` first). `score` replaces container bytes when the
// bounded layout search compares candidates.
struct PlanTuning {
  PlanPrices prices;
  std::vector<PlanPrices> alternatives;
  std::function<uint64_t(const BlockTrial&)> block_score;
  std::function<uint64_t(const std::vector<uint8_t>&)> score;
};
inline constexpr uint8_t kBulkOff = 0, kBulkAuto = 1, kBulkOnly = 2;
inline constexpr uint8_t kSpanPlanAuto = 0, kSpanPlanLegacy = 1,
                         kSpanPlanSize = 2, kSpanPlanFast = 3,
                         kSpanPlanFastAccept = 4, kSpanPlanTw4 = 5;
struct EncodeStats {
  uint32_t stage1_blocks = 0, stage2_blocks = 0, stored_blocks = 0;
  uint64_t stage1_bytes = 0, largest_block_bytes = 0, header_bytes = 0;
  uint8_t version = 0;  // of the emitted pack
  // Version 2 only: member kinds of coded blocks and payload breakdown.
  uint32_t bulk_delta = 0, bulk_dup = 0, bulk_arx2 = 0;
  uint32_t bulk_multi_base = 0, bulk_remap_bases = 0;
  uint64_t bulk_patches = 0;
  uint64_t bulk_copied_words = 0, bulk_residual_words = 0;
  uint64_t bulk_cmd_bytes = 0, bulk_residual_bytes = 0, bulk_arx2_bytes = 0;
};
// Inputs must already be validated (count in [1, kMaxModules], sizes at
// most UINT32_MAX, data non-NULL when size > 0, codec_flags within
// kCodecMask, budget 0 or 100..100000).
arixv_status Encode(const ModuleView* modules, size_t count,
                    const EncodeParams& params, std::vector<uint8_t>* out,
                    EncodeStats* stats);

// Writes the container: header for `blocks` (stage-1 blocks first, members
// in coding order) and the payloads. Returns the header length.
uint64_t WriteContainer(uint8_t version, uint8_t codec,
                        const ModuleView* modules, size_t count,
                        const std::vector<std::vector<uint32_t>>& blocks,
                        uint32_t s1,
                        const std::vector<std::vector<uint8_t>>& payloads,
                        const std::vector<uint8_t>& stored,
                        std::vector<uint8_t>* out);

namespace bulk {
struct BlockProfile {
  EncodeStats stats;
  uint64_t root_raw_bytes = 0, payload_bytes = 0;
  uint32_t members = 0;
};
// Version 2 encoder (src/pack_bulk_encode.cpp); same input contract as
// Encode. Ignores codec_flags, reverse_coding_order and `bulk`.
arixv_status Encode(const ModuleView* modules, size_t count,
                    const EncodeParams& params, std::vector<uint8_t>* out,
                    EncodeStats* stats,
                    std::vector<BlockProfile>* profile = nullptr);

// Test hooks for post-remap span refinement helpers (src/pack_bulk_encode.cpp).
struct SpanRef {
  uint32_t tw, bw, len, slot, t_inst, t_len;
};
struct SpanBaseInput {
  const uint32_t* body = nullptr;
  uint32_t body_words = 0;
  const uint32_t* ids = nullptr;
  uint32_t nids = 0;
  const uint32_t* map = nullptr;  // nullptr when unmapped
  uint32_t map_size = 0;
};
struct SpanStageOptions {
  int64_t bpw = 550;
  int64_t time_w = 0;
  bool run_extend = false;
  bool run_bridge = false;
  bool run_cut = false;
};
int64_t PatchPosBytesMbForTest(uint32_t skip);
int64_t PatchValBytesMbForTest(uint32_t delta, bool same_delta);
int64_t PatchWorkForTest(uint32_t delta, bool same_delta);
// Research hook (v1 grouping): the v2 similarity forest. `order` lists every
// module once, each after its parent; parent[k] is the most similar earlier
// module in that order (exact duplicates: the first occurrence), or -1, and
// weight[k] its edge weight (shared 3-instruction n-grams; size / 4 for a
// duplicate).
void SimilarityForest(const ModuleView* modules, size_t count,
                      std::vector<uint32_t>* order,
                      std::vector<int64_t>* parent,
                      std::vector<uint64_t>* weight = nullptr);
std::vector<SpanRef> RefineSpansForTest(
    const uint32_t* target_body, uint32_t target_words,
    const FrameSpan* frames, size_t nframes,
    const SpanBaseInput* bases, size_t nbases,
    const std::vector<SpanRef>& initial, const SpanStageOptions& opts);
}  // namespace bulk
#endif

// Test hook: header length (through the checksum) of a valid pack, else 0.
size_t HeaderBytes(const void* in, size_t in_size);

}  // namespace pack
}  // namespace v1
}  // namespace arixv

#endif  // ARIXV_PACK_H_
