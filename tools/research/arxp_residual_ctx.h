// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: residual-context experiments on ARXP v2 decision traces
// (docs/development/arxp-residual-context.md).
//
// A v2 block codes the literal spans of all its delta members as one shared
// ARX2 residual stream. That stream never sees the copied instructions
// around its literals: definitions, types and recent values that the same
// instructions would see in their own module. This library measures how
// much that costs and how much of it a practical, sparse context recovers.
//
// Method. The residual's model state can be primed by letting the model
// observe instructions the decoder already has ("context") without coding
// them. A decoder would replay such an instruction through the same model
// code, updating its state, but read no bits. The estimate is exact for the
// model: the residual is re-encoded with the context instructions inserted
// at residual instruction boundaries, and only the residual instructions
// (plus header and tail) are charged. Context instruction bits are dropped.
//
// Causality. Context comes from a ContextPolicy, which receives only views
// of data the decoder has at that point under a decode Order (never the
// Trace, the residual words or oracle data). Oracle comparisons (contexts
// chosen with knowledge of the residual) are separate functions and carry
// CostKind::kOracle.
//
// Built only with ARIXV_BUILD_RESEARCH_PACK=ON, against the per-instruction
// cost library (ARIXV_RESEARCH_INST_COST); needs ARIXV_STATS set.

#ifndef ARIXV_TOOLS_RESEARCH_ARXP_RESIDUAL_CTX_H_
#define ARIXV_TOOLS_RESEARCH_ARXP_RESIDUAL_CTX_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "arxp_trace.h"

namespace arixv_trace {
namespace rctx {

// When the residual is decoded relative to the block's members.
enum class Order : uint8_t {
  // Today's schedule: the residual is decoded before any member. The
  // decoder may decode the command stream first (it never depends on the
  // residual; no byte moves), so the available context is the stage-1
  // (shared) bases and the copy spans taken from them.
  kUpfront,
  // The residual decoder is resumed per member, after the member's copy
  // spans have been applied: every earlier member, every base and the
  // member's own copied words are available. Bytes keep their order; the
  // decoder needs a resumable residual decoder.
  kMember,
};
const char* OrderName(Order o);

// ---- What a policy sees -------------------------------------------------------
struct SpanView {
  bool copy = false;
  bool available = false;  // copy: its words are available under the order
  uint32_t at = 0, len = 0;  // member body words
  uint32_t slot = 0, src = 0;  // copy only
  // copy && available: final words [at, at+len). Never set for literals.
  const uint32_t* words = nullptr;
};

struct BaseView {
  uint32_t key = 0;        // opaque (decode-order member number)
  bool shared = false;     // a stage-1 member seen by a stage-2 block
  bool available = false;  // its bytes are decoded under the order
  const uint32_t* body = nullptr;  // available only
  uint32_t body_words = 0;
  const uint32_t* ids = nullptr;  // ID positions as a base (§6.2); available only
  uint32_t num_ids = 0;
  const uint32_t* map = nullptr;  // remap table, nullptr if identity
  uint32_t map_size = 0;
  // Optional precomputed instruction start offsets of `body`.
  const uint32_t* inst_starts = nullptr;
  uint32_t num_inst_starts = 0;
};

// A delta member with literal spans, when the decoder reaches its first
// residual word. Spans and bases come from the command stream; copied words
// and base bytes only where `available`. Literal words are never included.
struct MemberView {
  uint32_t block = 0, member = 0;  // opaque keys
  Order order = Order::kUpfront;
  uint32_t header[5] = {};
  uint32_t body_words = 0;
  size_t num_spans = 0;
  const SpanView* spans = nullptr;
  size_t num_bases = 0;
  const BaseView* bases = nullptr;
};

// Where a policy puts context. Instructions are injected, in the order
// added, before the first residual instruction that starts at or after
// literal span `before_span` (a span index of the member); dropped if none
// starts within the member's residual words.
class ContextSink {
 public:
  virtual ~ContextSink() = default;
  // One whole instruction: n == words[0] >> 16 and n >= 1, else rejected.
  virtual void Add(uint32_t before_span, const uint32_t* words, uint32_t n) = 0;
  // Instruction headers the policy walked (CPU accounting, not model work).
  virtual void Walked(uint64_t headers) = 0;
};

class ContextPolicy {
 public:
  virtual ~ContextPolicy() = default;
  virtual std::string Name() const = 0;
  virtual void BeginBlock(uint32_t /*block*/) {}
  // Once per delta member with literal words, in coding order.
  virtual void Context(const MemberView& m, ContextSink& out) = 0;
};

// Policies. All are causal: they use only the views.
std::unique_ptr<ContextPolicy> MakeNullPolicy();
// Every instruction of the copy spans before each literal span, in layout
// order: the "process every copied instruction" reference.
std::unique_ptr<ContextPolicy> MakeCopiedAllPolicy();
// The last k copied instructions before each literal span.
std::unique_ptr<ContextPolicy> MakeWindowPolicy(uint32_t k);
// The member's copied global declarations (ext-inst imports, types,
// constants, global variables; `types_only` drops variables), walked from
// body word 0 up to the first OpFunction, before its first literal span.
// `dedup` skips a declaration equal to the last one injected for the same
// result ID in the block.
std::unique_ptr<ContextPolicy> MakeDeclPolicy(bool types_only, bool dedup);
// The same declarations read from base slot 0 (remapped through the slot's
// table) instead of the member's own copies.
std::unique_ptr<ContextPolicy> MakeBaseDeclPolicy();
// For each literal span, the base words it replaces: the gap between the
// neighbouring copy spans of one slot (remapped), at most 4x the literal
// length + 64 words.
std::unique_ptr<ContextPolicy> MakeBaseGapPolicy();
// The last k instructions of the copy span right before each literal span,
// found through the base's instruction starts (walked once per base and
// block, as a decoder would cache them) instead of walking the member.
std::unique_ptr<ContextPolicy> MakeBaseWindowPolicy(uint32_t k);
// For each literal span, the base's definitions (remapped) of the IDs its
// base gap references, once per member.
std::unique_ptr<ContextPolicy> MakeGapDefsPolicy();
// Runs several policies; their context is concatenated in list order.
std::unique_ptr<ContextPolicy> MakeComboPolicy(
    std::vector<std::unique_ptr<ContextPolicy>> parts);
// Names: null, copied-all, window<K>, bwindow<K>, decl[-types][-dedup],
// base-decl, base-gap, gap-defs, and '+'-joined combinations
// (e.g. decl+bwindow4).
std::unique_ptr<ContextPolicy> MakePolicy(const std::string& name);
std::vector<std::string> DefaultPolicyNames();

// ---- Scoring ------------------------------------------------------------------
struct ScoreOptions {
  Order order = Order::kMember;
  // Charge signalling and framing as a format option (see BlockScore).
  bool as_format_option = true;
  // TEST ONLY: hands literal span words to policies (a deliberate leak the
  // causality test must detect).
  bool leak_literals_for_test = false;
};

struct BlockScore {
  uint32_t block = 0;
  uint32_t residual_insts = 0;
  uint64_t residual_bytes = 0;  // kActualBytes
  double baseline_bits = 0;     // kModelBits: header + instructions + tail
  double replay_bits = 0;       // kEstimate: the same, with context observed
  uint64_t injected_insts = 0, injected_words = 0;
  uint64_t walked = 0, dropped = 0, rejected = 0;
  // With as_format_option: estimated change of the residual length's γ in
  // the command stream and of the command-length varint if context is used.
  double gamma_bits = 0;
  int64_t varint_bytes = 0;
};

struct ContextScore {
  std::string policy;
  Order order = Order::kMember;
  uint64_t pack_bytes = 0;
  uint32_t blocks = 0;           // coded blocks with a residual
  uint64_t residual_insts = 0;   // residual instructions (model parse)
  uint64_t copied_insts = 0;     // instructions starting in copy spans of
                                 // members with literals (count)
  uint64_t arx2_insts = 0;       // instructions ARX2-decoded in the pack
                                 // (residual + ARX2 members)
  uint64_t injected_insts = 0, injected_words = 0, walked = 0;
  uint64_t dropped = 0, rejected = 0;
  uint32_t parse_mismatches = 0;  // blocks where the model's instruction
                                  // count differed from the walk (skipped)
  double baseline_bits = 0;  // kModelBits
  double replay_bits = 0;    // kEstimate, context in every block
  // Baseline equals the trace's oracle residual costs (bits, exact).
  bool baseline_matches_trace = false;
  // Context never injected and replay == baseline exactly.
  bool baseline_reproduced = false;
  uint32_t blocks_better = 0, blocks_worse = 0;
  // (baseline - replay) / 8 with context in every block.
  double coding_saving_bytes = 0;
  // Per block, the cheaper of baseline and context (encoder choice).
  double chosen_saving_bytes = 0;
  uint32_t blocks_chosen = 0;
  // Hypothetical overhead (as_format_option): one mode bit per block with a
  // residual, one pack-level selector byte, and γ / varint length changes of
  // the chosen blocks.
  double mode_signal_bits = 0;
  double selector_bytes = 0;
  double gamma_bits = 0;
  int64_t varint_bytes = 0;
  double net_bytes = 0;  // chosen saving - all overhead
  std::vector<BlockScore> per_block;
};

// Requires t.oracle.have_inst_costs (for the baseline check; the baseline
// itself is re-encoded) and ARIXV_STATS. Returns false with *err otherwise.
bool ScoreResidualContext(const Trace& t, ContextPolicy& p,
                          const ScoreOptions& opts, ContextScore* out,
                          std::string* err);

// ---- Oracle comparisons (kOracle) ------------------------------------------------
struct OracleScore {
  std::string name;
  double baseline_bits = 0;  // kModelBits
  double replay_bits = 0;    // kOracle
  uint64_t injected_insts = 0;
};
// "defs": before each residual instruction, the defining instructions (from
// the member's copy spans, anywhere in the member) of the IDs it references
// that this member's context has not yet injected. Chooses context by
// reading the residual: an upper reference for reference context, not a
// design.
bool ScoreOracleDefs(const Trace& t, OracleScore* out, std::string* err);
// "standalone": the literal instructions inside a standalone encode of
// their own module (the trace's residual-context oracle).
bool ScoreOracleStandalone(const Trace& t, OracleScore* out, std::string* err);

std::string ScoreJson(const ContextScore& s);
std::string OracleJson(const OracleScore& s);

}  // namespace rctx
}  // namespace arixv_trace

#endif  // ARIXV_TOOLS_RESEARCH_ARXP_RESIDUAL_CTX_H_
