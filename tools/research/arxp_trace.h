// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: ARXP v2 decision traces for entropy and prediction
// experiments (docs/development/arxp-trace.md).
//
// A trace is the final encoder output, parsed once by an independent,
// cost-annotating reader of the v2 bitstream (docs/format-arxp.md §6):
//   - every command symbol in stream order with its exact model cost
//     (-log2 p under the adaptive state the decoder had at that point);
//   - block, member, base, remap, span and patch records;
//   - the decoded modules, and per member the ID positions the decoder
//     uses when it serves as a copy base (§6.2).
// Because it is read from the emitted pack, it holds exactly the layout and
// plans the encoder selected: no discarded candidate layouts, rejected
// delta plans, two-pass trial encodes or stored-block trial coding.
//
// Experiments replay a trace without the encoder. Predictors see only
// decoder-available state (PatchContext, SpanObservation; never the Trace)
// and learn the actual value afterwards; data the decoder cannot have (standalone ARX2 sizes,
// per-instruction costs in another context, whole-pack statistics) lives in
// Oracle or is labelled CostKind::kOracle.
//
// Nothing here is linked into the arixv libraries: it is built only with
// ARIXV_BUILD_RESEARCH_PACK=ON and reads packs through the public API plus
// the normative scan helpers of src/pack_bulk.h.

#ifndef ARIXV_TOOLS_RESEARCH_ARXP_TRACE_H_
#define ARIXV_TOOLS_RESEARCH_ARXP_TRACE_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace arixv_trace {

inline constexpr uint32_t kNone = 0xffffffffu;

// ---- Command-stream fields (§6.4) ------------------------------------------
// One entry per coded value. Context-split models are separate fields so a
// symbol log can be re-encoded without other state.
enum Field : uint8_t {
  kHasResidual,
  kResidualWords,
  kResidualLen,
  kDup,
  kDupDist,
  kDelta,
  kArx2Len,
  kNumBases,
  kBaseDist,
  kSameHdr,
  kHdrWord,
  kBoundDelta,
  kUsesRemap,
  kNumRuns,
  kRunSkip,
  kRunCount,
  kRunDdelta,
  kNumOverrides,
  kOvSkip,
  kOvDelta,
  kSpanIsCopyAfterLiteral,
  kSpanIsCopyAfterCopy,
  kSwitchBase,
  kBaseSlot,
  kSpanLenLiteral,
  kSpanLenCopy,
  kSrcIsExpected,
  kSrcDelta,
  kHasPatches,
  kNumPatches,
  kPatchSkip,
  kPatchSameDelta,
  kPatchDelta,
  kNumFields
};

enum class Coding : uint8_t {
  kBit,    // adaptive bit
  kGamma,  // Elias-gamma, value >= 1
  kU32,    // gamma(value + 1)
  kFull,   // zero flag, high flag, gamma or 31 direct bits
};

struct FieldInfo {
  const char* name;
  Coding coding;
  const char* group;  // block, kind, bases, header, remap, spans, patch_pos,
                      // patch_val
};
const FieldInfo& Info(Field f);

// ---- Cost labels ------------------------------------------------------------
enum class CostKind : uint8_t {
  kActualBytes,  // bytes counted in the pack
  kModelBits,    // exact -log2 p of a coded symbol under the real model
  kEstimate,     // a hypothetical causal model, replayed on the trace
  kOracle,       // uses information a decoder would not have
  kCount,        // a plain count read from the pack
};
const char* CostKindName(CostKind k);

// ---- Records ----------------------------------------------------------------
// All indices are into the Trace vectors. Everything except Oracle is
// decoder-available once the corresponding item has been decoded; replay
// APIs below enforce the order in which it becomes available.

enum class Kind : uint8_t { kEmpty, kDup, kDelta, kArx2, kStored };
const char* KindName(Kind k);

struct Symbol {
  double bits = 0;        // kModelBits
  uint32_t value = 0;     // as coded (gamma value, zig-zagged delta, bit)
  uint32_t member = kNone;  // Trace::members index, kNone for block level
  Field field = kNumFields;
};

struct Patch {
  uint32_t off = 0;        // word offset within its copy span
  uint32_t base_word = 0;  // base word copied there
  uint32_t mapped = 0;     // word after remap (the copy's prediction)
  uint32_t actual = 0;     // final word
  uint32_t delta = 0;      // actual - mapped
  bool same_delta = false;  // coded as "repeat the slot's last delta"
  bool at_id = false;       // the base word is an ID position (as used)
  bool target_id = false;   // the final word is an ID operand in the full
                            // scan of the decoded member (known only after
                            // the member is decoded)
  double pos_bits = 0;      // patch_skip
  double value_bits = 0;    // patch_same_delta + patch_delta
};

struct Span {
  bool copy = false;
  uint32_t slot = 0;          // copy: base slot
  uint32_t src = 0;           // copy: first base body word
  uint32_t at = 0;            // first body word in the member
  uint32_t len = 0;           // body words
  bool src_expected = false;  // copy: src was the slot's expected position
  uint32_t res_off = 0;       // literal: offset in the block residual words
  uint32_t first_patch = 0, num_patches = 0;
  uint32_t ib = 0, ie = 0;    // copy: base ID positions [ib, ie) inherited
  double bits = 0;            // kModelBits of this span's commands
};

struct Run {
  uint32_t start, count;
  int32_t delta;
};
struct Override {
  uint32_t id, target;
};

struct Base {
  uint32_t member = kNone;  // Trace::members index of the base
  uint32_t g = 0;           // global index within the block's view
  bool shared = false;      // a stage-1 member seen by a stage-2 block
  bool remap = false;
  uint32_t map_size = 0;    // max_id + 1 if remap
  uint32_t first_run = 0, num_runs = 0;
  uint32_t first_ov = 0, num_ovs = 0;
  double remap_bits = 0;
};

struct Member {
  uint32_t module = 0;  // original module index
  uint32_t block = 0;
  uint32_t pos = 0;     // coding position within the block
  uint32_t g = 0;       // global index (§3.1)
  uint64_t size = 0;
  Kind kind = Kind::kEmpty;
  uint32_t dup_member = kNone;  // kDup: source member
  uint32_t arx2_bytes = 0;      // kArx2: stream bytes (kActualBytes)
  double cmd_bits = 0;          // kModelBits of this member's commands
  // kDelta:
  uint32_t first_base = 0, num_bases = 0;
  uint32_t first_span = 0, num_spans = 0;
  bool same_hdr = true;
  int32_t bound_delta = 0;
  uint64_t copied_words = 0, literal_words = 0, patches = 0;
  // Every structural member: ID positions as a copy base (§6.2: derived for
  // delta members, else the scan of its bytes), and its max_id.
  bool indexed = false;
  uint32_t max_id = 0;
  std::vector<uint32_t> ids;
  std::vector<uint32_t> inst_begin;  // body word of each instruction
};

struct Block {
  uint32_t index = 0;  // global block number
  uint8_t stage = 2;
  bool stored = false;
  uint32_t ns = 0;     // shared members (stage-1 modules) visible
  uint64_t payload_off = 0, payload_bytes = 0, raw_bytes = 0;
  // Coded blocks: payload = varint + cmd + residual + ARX2 streams.
  uint32_t varint_bytes = 0;
  uint64_t cmd_bytes = 0, residual_bytes = 0, arx2_bytes = 0;
  uint32_t residual_words = 0;  // residual body words (no synthetic header)
  uint32_t residual_bound = 0;  // the residual's header word 3
  uint32_t first_member = 0, num_members = 0;
  uint32_t first_symbol = 0, num_symbols = 0;
  double field_bits[kNumFields] = {};
  double cmd_model_bits = 0;
};

// Data a decoder does not have. Filled by ComputeOracle (optional).
struct Oracle {
  bool have_standalone = false;
  std::vector<uint64_t> standalone_bytes;  // per module: arixv_encode size
  bool have_inst_costs = false;
  // Per module: cumulative encoder bits before each body instruction (the
  // EncodeModuleInstCosts layout: [0] start, [1 + i] before instruction i,
  // last after the module). Empty for non-structural modules.
  std::vector<std::vector<double>> module_inst_bits;
  // Per block: the same for its synthetic residual module (empty if none).
  std::vector<std::vector<double>> residual_inst_bits;
  // Streams whose EncodeModuleInstCosts payload equals the coded stream's
  // payload (the costs then describe those exact bytes).
  uint32_t residual_streams_matched = 0, residual_streams = 0;
  uint32_t module_streams_matched = 0, module_streams = 0;
};

struct Trace {
  std::string meta;           // capture metadata (JSON object text)
  std::vector<uint8_t> pack;  // the traced pack, byte-exact
  uint64_t header_bytes = 0;
  uint32_t s1 = 0, s2 = 0;
  std::vector<std::vector<uint8_t>> modules;  // decoded, original order
  std::vector<uint32_t> member_of_module;
  std::vector<Block> blocks;
  std::vector<Member> members;  // block order, coding order within a block
  std::vector<Base> bases;
  std::vector<Run> runs;
  std::vector<Override> ovs;
  std::vector<Span> spans;
  std::vector<Patch> patches;
  std::vector<Symbol> symbols;  // stream order, block by block
  std::vector<std::vector<uint32_t>> residuals;  // per block body words
  Oracle oracle;
};

// ---- Building and storing traces -------------------------------------------
// Parses a v2 pack into `t` (meta and oracle untouched). Every module is
// reconstructed by the trace reader and compared with arixv_pack_decode; a
// difference, a v1 pack or a malformed pack fails with a message in *err.
bool ParsePack(const uint8_t* pack, size_t size, Trace* t, std::string* err);

// Standalone ARX2 sizes of every module, and with `inst_costs` (only in
// binaries linked with the ARIXV_RESEARCH_INST_COST library; else it fails)
// per-instruction costs of every structural module and block residual.
bool ComputeOracle(Trace* t, bool inst_costs, std::string* err);
bool InstCostsAvailable();

// .arxt file: "ARXT", version, meta, pack bytes and the oracle. Records are
// rebuilt by ParsePack on load, so they cannot drift from the pack.
std::vector<uint8_t> Serialize(const Trace& t);
bool Deserialize(const uint8_t* data, size_t size, Trace* t, std::string* err);

// ---- Reconciliation ----------------------------------------------------------
struct Reconciliation {
  uint64_t pack_bytes = 0, header_bytes = 0;
  uint64_t stored_payload = 0, varint = 0, cmd = 0, residual = 0, arx2 = 0;
  uint64_t accounted = 0;   // header + all of the above; must equal pack
  double cmd_model_bits = 0;  // sum of symbol costs
  uint32_t coded_blocks = 0;
  uint32_t cmd_streams_reencoded_equal = 0;  // byte-identical re-encodes
  uint32_t symbol_cost_mismatches = 0;       // re-encode cost != parse cost
  bool ok = false;
};
// Re-encodes every block's symbol log with fresh models and a real range
// encoder and compares the bytes with the pack's command streams; checks
// that the byte accounting covers the pack exactly.
Reconciliation Reconcile(const Trace& t);

// ---- Replay: ID positions in copy spans -------------------------------------
// One inherited ID position of a copy span, as the decoder reaches it.
struct IdSite {
  uint32_t block, member, span, slot;
  uint32_t base_member;  // Trace::members index
  uint32_t src_pos;      // base body word
  uint32_t dst;          // member body word
  uint32_t base_value;   // base word there
  uint32_t mapped;       // after the slot's remap table (the prediction)
  uint16_t opcode;       // of the base instruction holding the word
  uint16_t word_in_inst; // word index within that instruction (0 = opcode)
};
// Calls f(site, actual, patch) for every inherited ID position in coding
// order (patch is the Trace::patches index or kNone). An offline analysis
// helper with full access to the trace: not a causal predictor interface.
template <class F>
void ForEachIdSite(const Trace& t, F&& f);

// ---- Replay: patch values -----------------------------------------------------
// Predictors are causal by construction: they never receive the Trace, a
// record index into it, or oracle data. They get only the value types
// below, built by ScorePatchValues from state the decoder has at that
// point. Block and member numbers are opaque keys (decode order).
//
// Order of calls per coded block with delta members:
//   BeginBlock, then per delta member: BeginMember, then per copy span:
//   for each patch Predict, Learn(actual); then ObserveSpan for the
//   finished span. A span's final words are revealed only after all of its
//   patches were predicted and learned.

struct MemberStart {
  uint32_t block, member;  // opaque keys
  uint32_t num_bases;
  const uint32_t* base_members;  // num_bases opaque keys, valid during the call
};

// Decoder-available state when a patch value is decoded: the patch position
// (already coded), the copied and remapped word, the slot's last delta. The
// actual value follows in Learn.
struct PatchContext {
  uint32_t block, member, base_member;  // opaque keys
  uint32_t span_in_member;  // span ordinal within the member
  uint32_t patch_in_span;   // patch ordinal within the span
  uint32_t slot;
  uint32_t dst;         // member body word
  uint32_t base_value;  // base word
  uint32_t mapped;      // after remap
  uint32_t pdelta;      // the slot's last patch delta (baseline state)
  bool at_id;           // the base word is an ID position
  uint16_t opcode, word_in_inst;  // of the base instruction
};

struct IdPair {
  uint32_t base_value, final_value;
};

// A finished copy span: every inherited ID position as (base value, final
// value). `pairs` is valid during the call only.
struct SpanObservation {
  uint32_t block, member, base_member;  // opaque keys
  uint32_t span_in_member, slot;
  uint32_t at, len;  // member body words of the span
  size_t num_pairs;
  const IdPair* pairs;
};

class PatchPredictor {
 public:
  virtual ~PatchPredictor() = default;
  virtual const char* Name() const = 0;
  virtual void BeginBlock(uint32_t /*block*/) {}
  virtual void BeginMember(const MemberStart&) {}
  // Up to `max` candidate values, best first. Duplicates and `mapped` (a
  // patch always changes the word) are dropped by the scorer.
  virtual size_t Predict(const PatchContext& c, uint32_t* out, size_t max) = 0;
  virtual void Learn(const PatchContext&, uint32_t /*actual*/) {}
  virtual void ObserveSpan(const SpanObservation&) {}
};

// How a replay is accounted.
struct PatchScoreOptions {
  size_t max_candidates = 4;
  // Score the predictor as a hypothetical format option: add one mode bit
  // per coded block with patches and the change in command-length varints.
  // Off for baseline reconciliation, which proposes no format change.
  bool as_format_option = true;
};

struct PatchScore {
  std::string predictor;
  uint64_t patches = 0, id_patches = 0;
  std::vector<uint64_t> hits;  // per candidate rank
  uint64_t escapes = 0;
  uint32_t blocks_with_patches = 0;
  // Coding comparison, no format overhead:
  double baseline_bits = 0;  // kModelBits: patch_same_delta + patch_delta in the pack
  double replay_bits = 0;    // kEstimate: rank symbols + escape coding
  // replay_bits == baseline_bits exactly (no candidate was ever offered and
  // every replayed symbol cost what the pack's did).
  bool baseline_reproduced = false;
  // Hypothetical overhead, only with as_format_option (else 0):
  double mode_signal_bits = 0;  // one bit per block with patches
  int64_t framing_bytes = 0;    // change of command-length varints
  // (baseline_bits - replay_bits) / 8: the coding saving alone.
  double coding_saving_bytes = 0;
  // coding_saving_bytes - mode_signal_bits / 8 - framing_bytes: the saving
  // if adopted as a format option (equals coding_saving_bytes otherwise).
  double net_bytes = 0;
};
// Codes each patch value as its rank among the predictor's candidates
// (adaptive unary over ranks, fresh models per block), escaping to the
// baseline coding (same-delta flag, then the zig-zag delta) with the
// baseline's models. With no candidates nothing extra is coded, so a
// predictor that never predicts reproduces the baseline exactly.
PatchScore ScorePatchValues(const Trace& t, PatchPredictor& p,
                            const PatchScoreOptions& opts = {});

// Example predictor: ID maps learned from what this member has copied so
// far (base value -> final value, per base), then the baseline's "same
// delta", then one past the previous patched value.
std::unique_ptr<PatchPredictor> MakeLearnedMapPredictor();
// Never predicts: reproduces the baseline (reconciliation).
std::unique_ptr<PatchPredictor> MakeNullPredictor();

// ---- Experiments ----------------------------------------------------------------
struct ReportRow {
  std::string name;
  CostKind kind;
  double value;
  std::string unit;  // "bytes", "bits", "count", "%"
};
struct Report {
  std::string experiment;
  std::vector<ReportRow> rows;
  std::vector<std::string> notes;
};
// Registered experiments: accounting, fields, patch-null, patch-learned,
// id-sites, residual-context. The more expensive remap-trade experiment
// is opt-in and omitted from ExperimentNames(). Unknown names return false.
// Export the verified selected pack from remap-trade for downstream
// experiments. The resulting trace has no oracle records.
bool RefitOverrides(const Trace& t, Trace* refitted);
bool RunExperiment(const Trace& t, const std::string& name, Report* out);
std::vector<std::string> ExperimentNames();
std::string ReportText(const Report& r, uint64_t pack_bytes);
std::string ReportJson(const Report& r, uint64_t pack_bytes);

// JSON Lines of every record (blocks, members, bases, spans, patches).
std::string RecordsJsonl(const Trace& t);

// ---- Implementation of templates --------------------------------------------
namespace detail {
// The remap table of t.bases[base] (identity if it has none), size map_size.
void BuildRemapTable(const Trace& t, uint32_t base, std::vector<uint32_t>* map);
}  // namespace detail

template <class F>
void ForEachIdSite(const Trace& t, F&& f) {
  std::vector<uint32_t> map;
  uint32_t map_base = kNone;
  for (uint32_t m = 0; m < t.members.size(); ++m) {
    const Member& mem = t.members[m];
    if (mem.kind != Kind::kDelta) continue;
    const uint32_t* final_body = reinterpret_cast<const uint32_t*>(
                                     t.modules[mem.module].data()) + 5;
    for (uint32_t s = mem.first_span; s < mem.first_span + mem.num_spans; ++s) {
      const Span& sp = t.spans[s];
      if (!sp.copy) continue;
      const uint32_t bi = mem.first_base + sp.slot;
      const Base& b = t.bases[bi];
      const Member& bm = t.members[b.member];
      const uint32_t* base_body = reinterpret_cast<const uint32_t*>(
                                      t.modules[bm.module].data()) + 5;
      if (b.remap && map_base != bi) {
        detail::BuildRemapTable(t, bi, &map);
        map_base = bi;
      }
      uint32_t pi = sp.first_patch;
      const uint32_t pe = sp.first_patch + sp.num_patches;
      size_t inst = 0;
      for (uint32_t i = sp.ib; i < sp.ie; ++i) {
        const uint32_t sp_pos = bm.ids[i];
        const uint32_t rel = sp_pos - sp.src;
        while (inst + 1 < bm.inst_begin.size() &&
               bm.inst_begin[inst + 1] <= sp_pos) {
          ++inst;
        }
        if (i == sp.ib) {
          // Start the walk at the instruction holding the first position.
          size_t lo = 0, hi = bm.inst_begin.size();
          while (hi - lo > 1) {
            const size_t mid = (lo + hi) / 2;
            (bm.inst_begin[mid] <= sp_pos ? lo : hi) = mid;
          }
          inst = lo;
        }
        const uint32_t ib = bm.inst_begin.empty() ? 0 : bm.inst_begin[inst];
        IdSite site;
        site.block = mem.block;
        site.member = m;
        site.span = s;
        site.slot = sp.slot;
        site.base_member = b.member;
        site.src_pos = sp_pos;
        site.dst = sp.at + rel;
        site.base_value = base_body[sp_pos];
        site.mapped = b.remap ? map[site.base_value] : site.base_value;
        site.opcode = static_cast<uint16_t>(base_body[ib] & 0xffffu);
        site.word_in_inst = static_cast<uint16_t>(sp_pos - ib);
        while (pi < pe && t.patches[pi].off < rel) ++pi;
        const uint32_t patch =
            pi < pe && t.patches[pi].off == rel ? pi : kNone;
        f(site, final_body[site.dst], patch);
      }
    }
  }
}

}  // namespace arixv_trace

#endif  // ARIXV_TOOLS_RESEARCH_ARXP_TRACE_H_
