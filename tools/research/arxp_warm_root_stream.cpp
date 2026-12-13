// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: Compiles model.cpp in its own research TU to access
// ModelState, pack_transfer, pack_codec, and instruction-level primitives.
// Replaces model.cpp and arxp_stream.cpp ONLY in the warm-root research
// executables; production libraries are untouched.
#include "arxp_warm_root_stream.h"

#include <chrono>
#include <deque>

#include "model.cpp"

namespace arixv {
inline namespace v1 {
namespace {

// ---------------------------------------------------------------------------
// ResidualStream implementation (same as tools/research/arxp_stream.cpp, plus
// optional warm initialization from a WarmModelSnapshot).
// ---------------------------------------------------------------------------
struct ObserveBits {
  static constexpr bool kEncoding = true, kRawResidual = false;
  bool CodeBit(Prob& p, bool b) {
    p.Update(b);
    return b;
  }
  uint32_t CodeBitsDirect(uint32_t v, int) { return v; }
  template <int N, int Rate>
  uint32_t CodeSymbol(SymbolCdf& table, uint32_t v) {
    SymbolCdfUpdate<N, Rate>(table, static_cast<int>(v));
    return v;
  }
  ObserveBits& BeginSymbols() { return *this; }
  template <int N, int Rate>
  uint32_t First(SymbolCdf& t, uint32_t v) {
    return CodeSymbol<N, Rate>(t, v);
  }
  template <int N, int Rate>
  uint32_t Next(SymbolCdf& t, uint32_t v) {
    return CodeSymbol<N, Rate>(t, v);
  }
  bool exhausted() const { return false; }
};

struct ObserveIO {
  const uint32_t* data;
  uint32_t BodyWord(size_t i) const { return data[i]; }
  const uint32_t* BodyWordPtr(size_t i) const { return data + i; }
  void EmitBodyWord(uint32_t) {}
  void PatchBodyWord(size_t, uint32_t) {}
};

// ---------------------------------------------------------------------------
// Extended ModelState transfer (research only).
// Reuses pack_transfer::Walk for v1 families (opcode, count, enum) and adds
// optional header, id-prob, literal, string-prob and string-history families.
// Never copies module-local IDs, tracker state, or raw arena pointers.
// ---------------------------------------------------------------------------
namespace ext_transfer {

using pack_transfer::AgeCaps;
using pack_transfer::CopyVisitor;
using pack_transfer::WalkCdfs;
using pack_transfer::WalkLazyLeafTree8;
using pack_transfer::WalkProbs;
using pack_transfer::WalkUint;
using pack_transfer::WalkUintSlot;

inline AgeCaps CapsFor(warm_root::AgePolicy p) {
  switch (p) {
    case warm_root::AgePolicy::kCarry:
      return pack_transfer::kCarryAges;
    case warm_root::AgePolicy::kReset:
      return {0u, 0u, 0u};
    case warm_root::AgePolicy::kMid:
      return {1u, 6u, 2u};
  }
  return pack_transfer::kCarryAges;
}

template <class V>
void WalkByteModel(V& v, ByteModel& d, const ByteModel& s) {
  for (size_t i = 0; i < s.tree.size(); ++i) {
    if (v.Ctx(d.arena, d.tree[i], s.tree[i])) {
      WalkLazyLeafTree8(v, d.arena, *d.tree[i], *s.tree[i]);
    }
  }
}

template <class V>
void WalkHeader(V& v, ModelState& d, const ModelState& s) {
  v.P(d.swapped_flag, s.swapped_flag);
  v.P(d.version_canonical, s.version_canonical);
  WalkCdfs(v, d.version_major.tables, s.version_major.tables);
  WalkCdfs(v, d.version_minor.tables, s.version_minor.tables);
  WalkByteModel(v, d.generator_bytes, s.generator_bytes);
  v.P(d.generator_registered, s.generator_registered);
  WalkLazyLeafTree8(v, d.arena, d.generator_id, s.generator_id);
  WalkUintSlot(v, d.arena, d.generator_id_escape, s.generator_id_escape);
  v.P(d.schema_zero, s.schema_zero);
  v.P(d.bound_matches, s.bound_matches);
  v.P(d.var_sc_matches, s.var_sc_matches);
}

template <class V>
void WalkIdProbs(V& v, ModelState& d, const ModelState& s) {
  WalkProbs(v, d.result_next, s.result_next);
  v.P(d.result_in_run, s.result_in_run);
  WalkCdfs(v, d.result_run_rank.tables, s.result_run_rank.tables);
  v.P(d.result_in_fwd, s.result_in_fwd);
  WalkCdfs(v, d.result_fwd_rank.tables, s.result_fwd_rank.tables);
  for (size_t i = 0; i < s.result_delta.size(); ++i) {
    WalkUint(v, d.arena, d.result_delta[i], s.result_delta[i]);
  }
  for (size_t i = 0; i < s.type_in_list.size(); ++i) {
    v.P(d.type_in_list[i], s.type_in_list[i]);
    WalkCdfs(v, d.type_rank[i].tables, s.type_rank[i].tables);
    WalkUintSlot(v, d.arena, d.type_escape[i], s.type_escape[i]);
  }
  for (size_t c = 0; c < s.id_escape.size(); ++c) {
    for (size_t sl = 0; sl < s.id_escape[c].size(); ++sl) {
      WalkUintSlot(v, d.arena, d.id_escape[c][sl], s.id_escape[c][sl]);
    }
  }
  // Per-(instruction, slot) ID probability models and result_type_choice.
  // Never copy last_id / last_id_list / last_id_state / last_literal*.
  for (size_t i = 0; i < s.inst_contexts.size(); ++i) {
    if (!s.inst_contexts[i]) continue;
    const InstGroup& sg = s.inst_contexts[i]->group;
    bool has_slot = false;
    for (size_t sl = 0; sl < 16; ++sl) {
      if (sg.id_slot[sl] != 0) {
        has_slot = true;
        break;
      }
    }
    // Check if result_type_choice was touched (lane 0 age > 0 on root).
    const bool has_rtc = sg.result_type_choice.tables[0].d[0] != 0;
    if (!has_slot && !has_rtc) continue;
    if (!d.inst_contexts[i]) d.inst_contexts[i].Make(d.arena);
    InstGroup& dg = d.inst_contexts[i]->group;
    if (has_rtc) {
      WalkCdfs(v, dg.result_type_choice.tables, sg.result_type_choice.tables);
    }
    if (has_slot) {
      for (size_t sl = 0; sl < 16; ++sl) {
        const uint16_t sh = sg.id_slot[sl];
        if (sh == 0) continue;
        const IdSlotModel& sm = s.id_slots[sh - 1u];
        IdSlotModel& dm = d.IdSlot(dg.id_slot[sl]);
        v.P(dm.in_typed, sm.in_typed);
        v.P(dm.in_list, sm.in_list);
        WalkCdfs(v, dm.typed_rank.tables, sm.typed_rank.tables);
        WalkCdfs(v, dm.rank.tables, sm.rank.tables);
      }
    }
  }
}

template <class V>
void WalkLiterals(V& v, ModelState& d, const ModelState& s) {
  for (size_t i = 0; i < s.integer_values.size(); ++i) {
    WalkUintSlot(v, d.arena, d.integer_values[i], s.integer_values[i]);
  }
  if (v.Ctx(d.arena, d.enum_literals, s.enum_literals)) {
    // Copy ONLY stride_match probabilities; entries[] cache stays zeroed.
    for (size_t i = 0; i < 9; ++i) {
      v.P(d.enum_literals->stride_match[i], s.enum_literals->stride_match[i]);
    }
  }
  WalkUintSlot(v, d.arena, d.context_number, s.context_number);
  WalkUintSlot(v, d.arena, d.context_int, s.context_int);
  // int_const_cache is keyed by module-local type IDs: always stays fresh.
  v.P(d.float_zero, s.float_zero);
  v.P(d.float_sign, s.float_sign);
  v.P(d.float_mant_zero, s.float_mant_zero);
  WalkUintSlot(v, d.arena, d.float_exp, s.float_exp);
  WalkUintSlot(v, d.arena, d.float_mant, s.float_mant);
  v.P(d.context_high_signext, s.context_high_signext);
  WalkUintSlot(v, d.arena, d.spec_constant_op, s.spec_constant_op);
  for (size_t i = 0; i < s.ext_inst_nums.size(); ++i) {
    if (v.Ctx(d.arena, d.ext_inst_nums[i], s.ext_inst_nums[i])) {
      ExtInstNumberModel& dm = *d.ext_inst_nums[i];
      const ExtInstNumberModel& sm = *s.ext_inst_nums[i];
      v.P(dm.known, sm.known);
      WalkLazyLeafTree8(v, d.arena, dm.index, sm.index);
      WalkUint(v, d.arena, dm.escape, sm.escape);
    }
  }
  WalkUintSlot(v, d.arena, d.ext_inst_unknown, s.ext_inst_unknown);
}

template <class V>
void WalkStrings(V& v, ModelState& d, const ModelState& s) {
  v.P(d.string_match, s.string_match);
  WalkCdfs(v, d.string_rank.tables, s.string_rank.tables);
  v.P(d.string_canonical, s.string_canonical);
  StringModel& dm = *d.strings;
  const StringModel& sm = *s.strings;
  for (size_t i = 0; i < sm.dict_flag.size() && i < dm.dict_flag.size(); ++i) {
    v.P(dm.dict_flag[i], sm.dict_flag[i]);
  }
  WalkCdfs(v, dm.dict_index.tables, sm.dict_index.tables);
  WalkProbs(v, dm.match_flag, sm.match_flag);
  WalkLazyLeafTree8(v, dm.bytes.arena, dm.order0, sm.order0);
  WalkByteModel(v, dm.bytes, sm.bytes);
}

void CopyStringHistory(ModelState& d, const ModelState& s) {
  StringModel& dm = *d.strings;
  const StringModel& sm = *s.strings;
  dm.history = sm.history;
  if (sm.match) {
    dm.match.Make(dm.bytes.arena);
    std::memcpy(dm.match->pos.data(), sm.match->pos.data(),
                sizeof(dm.match->pos));
  }
  d.recent_string_pool = s.recent_string_pool;
  d.recent_string_order = s.recent_string_order;
  d.recent_string_count = s.recent_string_count;
}

void Transfer(ModelState& dst, const ModelState& src, uint32_t families,
              warm_root::AgePolicy age) {
  if (families == 0) return;
  const AgeCaps caps = CapsFor(age);
  CopyVisitor v{caps};
  const uint8_t v1_fams = static_cast<uint8_t>(families & 7u);
  if (v1_fams) pack_transfer::Walk(v, dst, src, v1_fams);
  if (families & warm_root::kFamHeader) WalkHeader(v, dst, src);
  if (families & warm_root::kFamIdProbs) WalkIdProbs(v, dst, src);
  if (families & warm_root::kFamLiterals) WalkLiterals(v, dst, src);
  if (families & warm_root::kFamStrings) WalkStrings(v, dst, src);
  if (families & warm_root::kFamStringHist) CopyStringHistory(dst, src);
}

std::unique_ptr<ModelState> NextModel(const ModelState* prev, uint32_t families,
                                      warm_root::AgePolicy age) {
  auto model = std::make_unique<ModelState>();
  if (prev && families != 0) Transfer(*model, *prev, families, age);
  return model;
}

// Approximate live memory of a stripped ModelState snapshot (context objects +
// heap tables, excluding Tracker since snapshots don't keep a populated tracker).
size_t EstimateByteModelBytes(const ByteModel& bm) {
  size_t bytes = 0;
  for (const auto& t : bm.tree) {
    if (!t) continue;
    bytes += sizeof(ByteTree);
    for (const auto& l : t->leaf) {
      if (l) bytes += sizeof(SymbolCdf);
    }
  }
  return bytes;
}

size_t EstimateUintBytes(const UintModel& u) {
  return sizeof(UintModel) + (u.long_rows ? sizeof(*u.long_rows) : 0);
}

size_t EstimateOpcodeTreeBytes(const OpcodeTree& t) {
  size_t bytes = sizeof(OpcodeTree);
  for (const auto& lg : t.leaf) {
    if (lg) bytes += sizeof(OpcodeTree::LeafGroup);
  }
  return bytes;
}

size_t EstimateModelBytes(const ModelState& m) {
  size_t b = sizeof(ModelState);
  b += m.id_slots.capacity() * sizeof(IdSlotModel);
  b += m.opcode_index_trees.capacity() * sizeof(ArenaPtr<OpcodeTree>);
  b += m.opcode_contexts.capacity() * sizeof(ArenaPtr<OpcodeCtx>);
  b += m.inst_contexts.capacity() * sizeof(ArenaPtr<InstContext>);
  b += m.class_count_models.capacity() * sizeof(ArenaPtr<CountModel>);
  b += m.type_in_list.capacity() * sizeof(Prob);
  b += m.type_rank.capacity() * sizeof(BitTree<kRankTreeBits>);
  b += m.type_escape.capacity() * sizeof(ArenaPtr<UintModel>);
  b += m.value_enums.capacity() * sizeof(ArenaPtr<ValueEnumModel>);
  b += m.bit_enums.capacity() * sizeof(std::unique_ptr<BitEnumModel>);
  b += m.integer_values.capacity() * sizeof(ArenaPtr<UintModel>);
  b += m.ext_inst_nums.capacity() * sizeof(ArenaPtr<ExtInstNumberModel>);
  for (const auto& p : m.opcode_index_trees)
    if (p) b += EstimateOpcodeTreeBytes(*p);
  if (m.unknown_opcode_tree) b += sizeof(*m.unknown_opcode_tree);
  for (const auto& p : m.opcode_contexts)
    if (p) b += sizeof(uint32_t) + EstimateOpcodeTreeBytes(p->tree);
  for (const auto& p : m.inst_contexts)
    if (p) b += sizeof(InstContext);
  for (const auto& p : m.class_count_models)
    if (p) b += sizeof(Prob) + EstimateUintBytes(p->extra);
  if (m.raw_known_count) b += EstimateUintBytes(*m.raw_known_count);
  if (m.raw_unknown_count) b += EstimateUintBytes(*m.raw_unknown_count);
  if (m.bound_value) b += EstimateUintBytes(*m.bound_value);
  for (const auto& p : m.type_escape)
    if (p) b += EstimateUintBytes(*p);
  for (const auto& row : m.id_escape)
    for (const auto& p : row)
      if (p) b += EstimateUintBytes(*p);
  for (const auto& p : m.value_enums) {
    if (!p) continue;
    b += sizeof(ValueEnumModel);
    for (const auto& l : p->index.leaf)
      if (l) b += sizeof(SymbolCdf);
    if (p->escape.long_rows) b += sizeof(*p->escape.long_rows);
  }
  for (const auto& p : m.bit_enums) {
    if (!p) continue;
    b += sizeof(BitEnumModel) + p->bits.capacity() * sizeof(Prob);
    if (p->residual.long_rows) b += sizeof(*p->residual.long_rows);
  }
  for (const auto& p : m.integer_values)
    if (p) b += EstimateUintBytes(*p);
  if (m.enum_literals) b += sizeof(EnumLiteralCache);
  if (m.context_number) b += EstimateUintBytes(*m.context_number);
  if (m.context_int) b += EstimateUintBytes(*m.context_int);
  if (m.float_exp) b += EstimateUintBytes(*m.float_exp);
  if (m.float_mant) b += EstimateUintBytes(*m.float_mant);
  if (m.spec_constant_op) b += EstimateUintBytes(*m.spec_constant_op);
  for (const auto& p : m.ext_inst_nums) {
    if (!p) continue;
    b += sizeof(ExtInstNumberModel);
    for (const auto& l : p->index.leaf)
      if (l) b += sizeof(SymbolCdf);
    if (p->escape.long_rows) b += sizeof(*p->escape.long_rows);
  }
  if (m.ext_inst_unknown) b += EstimateUintBytes(*m.ext_inst_unknown);
  b += EstimateByteModelBytes(m.generator_bytes);
  for (const auto& l : m.generator_id.leaf)
    if (l) b += sizeof(SymbolCdf);
  if (m.generator_id_escape) b += EstimateUintBytes(*m.generator_id_escape);
  if (m.strings) {
    b += sizeof(StringModel);
    b += m.strings->dict_flag.capacity() * sizeof(Prob);
    b += EstimateByteModelBytes(m.strings->bytes);
    for (const auto& l : m.strings->order0.leaf)
      if (l) b += sizeof(SymbolCdf);
    if (m.strings->match) b += sizeof(StringMatchTable);
    b += m.strings->history.capacity();
  }
  for (const auto& s : m.recent_string_pool) b += sizeof(s) + s.capacity();
  return b;
}

// Parse compact uint32 from ARX2 header (matches src/arixv.cpp).
bool ReadCompactU32(const uint8_t* data, size_t size, size_t* pos,
                    uint32_t* out) {
  if (*pos >= size) return false;
  const uint8_t b0 = data[(*pos)++];
  if (b0 < kSizeOneByteLimit) {
    *out = b0;
    return true;
  }
  if (b0 <= 0xFBu) {
    if (*pos >= size) return false;
    *out = kSizeOneByteLimit + ((uint32_t{b0 - 0xC0u} << 8) | data[(*pos)++]);
    return true;
  }
  if (b0 == 0xFCu) {
    if (size - *pos < 2) return false;
    const uint32_t v = uint32_t{data[*pos]} | (uint32_t{data[*pos + 1]} << 8);
    *pos += 2;
    *out = kSizeTwoByteLimit + v;
    return true;
  }
  if (b0 == 0xFDu) {
    if (size - *pos < 3) return false;
    const uint32_t v = uint32_t{data[*pos]} | (uint32_t{data[*pos + 1]} << 8) |
                       (uint32_t{data[*pos + 2]} << 16);
    *pos += 3;
    *out = kSizeThreeByteLimit + v;
    return true;
  }
  if (b0 == 0xFEu) {
    if (size - *pos < 4) return false;
    const uint32_t v = uint32_t{data[*pos]} | (uint32_t{data[*pos + 1]} << 8) |
                       (uint32_t{data[*pos + 2]} << 16) |
                       (uint32_t{data[*pos + 3]} << 24);
    *pos += 4;
    if (v < kSizeFourByteLimit) return false;
    *out = v;
    return true;
  }
  return false;
}

}  // namespace ext_transfer
}  // namespace

// ---------------------------------------------------------------------------
// ResidualStream implementation
// ---------------------------------------------------------------------------
struct ResidualStream::Impl {
  std::unique_ptr<ModelState> model;
  InstructionCarry carry;
  NoModuleHook hook;
  size_t pos = 0, size;
  struct Writer {
    RangeEncoder range;
    BitEncoder bits;
    EncodeIO io;
    Writer(std::vector<uint32_t>& w, std::vector<uint8_t>& data)
        : range(data),
          bits(range),
          io(reinterpret_cast<const uint8_t*>(w.data()), w.size() * 4) {}
  };
  struct Reader {
    RangeDecoder range;
    BitDecoder bits;
    DecodeIO io;
    Reader(std::vector<uint32_t>& w, const uint8_t* data, size_t n)
        : range(data, n),
          bits(range),
          io(reinterpret_cast<uint8_t*>(w.data()), w.size() * 4) {}
  };
  std::unique_ptr<Writer> writer;
  std::unique_ptr<Reader> reader;
  Impl(size_t words, std::unique_ptr<ModelState> m)
      : model(std::move(m)), size(words - 5) {
    model->tracker.Reserve(words);
  }
  template <class Stream>
  bool Advance(Stream& s, size_t end) {
    if (end > size) return false;
    while (pos < end) {
      if (s.bits.exhausted()) return false;
      CodeInstruction(*model, s.bits, s.io, size, pos, carry, hook);
    }
    return true;
  }
};

ResidualStream::ResidualStream(std::vector<uint32_t>& w,
                               std::vector<uint8_t>& data)
    : impl_(new Impl(w.size(), std::make_unique<ModelState>())) {
  auto& s = *impl_;
  s.writer = std::make_unique<Impl::Writer>(w, data);
  CodeModuleHeader(*s.model, s.writer->bits, s.writer->io);
}
ResidualStream::ResidualStream(std::vector<uint32_t>& w, const uint8_t* data,
                               size_t len)
    : impl_(new Impl(w.size(), std::make_unique<ModelState>())) {
  auto& s = *impl_;
  s.reader = std::make_unique<Impl::Reader>(w, data, len);
  CodeModuleHeader(*s.model, s.reader->bits, s.reader->io);
}
ResidualStream::~ResidualStream() = default;
void ResidualStream::Observe(const uint32_t* data, uint32_t n) {
  ObserveBits bits;
  ObserveIO io{data};
  size_t p = 0;
  CodeInstruction(*impl_->model, bits, io, n, p, impl_->carry, impl_->hook);
}
bool ResidualStream::Through(size_t end) {
  auto& s = *impl_;
  return s.writer ? s.Advance(*s.writer, end) : s.Advance(*s.reader, end);
}
bool ResidualStream::Finish() {
  auto& s = *impl_;
  if (s.pos != s.size) return false;
  if (s.writer) {
    if (CodeModuleTail(*s.model, s.writer->bits, s.writer->io) !=
        ARIXV_STATUS_OK)
      return false;
    s.writer->bits.Flush();
    return true;
  }
  return CodeModuleTail(*s.model, s.reader->bits, s.reader->io) ==
             ARIXV_STATUS_OK &&
         s.reader->io.Complete() && s.reader->bits.ConsumedExactly();
}

// ---------------------------------------------------------------------------
// Warm-root codec implementation
// ---------------------------------------------------------------------------
namespace warm_root {

struct WarmModelSnapshot::Impl {
  std::unique_ptr<ModelState> model;
  size_t mem_bytes = 0;
};

WarmModelSnapshot::WarmModelSnapshot() = default;
WarmModelSnapshot::WarmModelSnapshot(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}
WarmModelSnapshot::~WarmModelSnapshot() = default;
WarmModelSnapshot::WarmModelSnapshot(WarmModelSnapshot&&) noexcept = default;
WarmModelSnapshot& WarmModelSnapshot::operator=(WarmModelSnapshot&&) noexcept =
    default;

bool WarmModelSnapshot::Valid() const {
  return impl_ != nullptr && impl_->model != nullptr;
}
size_t WarmModelSnapshot::MemoryBytes() const {
  return impl_ ? impl_->mem_bytes : 0;
}

static WarmModelSnapshot MakeSnapshot(const ModelState* src,
                                      uint32_t families) {
  if (!src) return {};
  auto impl = std::make_unique<WarmModelSnapshot::Impl>();
  // Transfer into a clean ModelState so no tracker or module-local state is
  // retained in the published snapshot.
  impl->model = ext_transfer::NextModel(
      src, families ? families : kFamExtAll, AgePolicy::kCarry);
  impl->mem_bytes = ext_transfer::EstimateModelBytes(*impl->model);
  return WarmModelSnapshot(std::move(impl));
}

struct WarmResidualStream::Impl {
  std::unique_ptr<ModelState> model;
  InstructionCarry carry;
  NoModuleHook hook;
  size_t pos = 0, size;
  struct Writer {
    RangeEncoder range;
    BitEncoder bits;
    EncodeIO io;
    Writer(std::vector<uint32_t>& w, std::vector<uint8_t>& data)
        : range(data),
          bits(range),
          io(reinterpret_cast<const uint8_t*>(w.data()), w.size() * 4) {}
  };
  struct Reader {
    RangeDecoder range;
    BitDecoder bits;
    DecodeIO io;
    Reader(std::vector<uint32_t>& w, const uint8_t* data, size_t n)
        : range(data, n),
          bits(range),
          io(reinterpret_cast<uint8_t*>(w.data()), w.size() * 4) {}
  };
  std::unique_ptr<Writer> writer;
  std::unique_ptr<Reader> reader;
  Impl(size_t words, std::unique_ptr<ModelState> m)
      : model(std::move(m)), size(words - 5) {
    model->tracker.Reserve(words);
  }
  template <class Stream>
  bool Advance(Stream& s, size_t end) {
    if (end > size) return false;
    while (pos < end) {
      if (s.bits.exhausted()) return false;
      CodeInstruction(*model, s.bits, s.io, size, pos, carry, hook);
    }
    return true;
  }
};

WarmResidualStream::WarmResidualStream(std::vector<uint32_t>& w,
                                       std::vector<uint8_t>& encoded,
                                       const WarmModelSnapshot* init_model,
                                       uint32_t families, AgePolicy age)
    : impl_(new Impl(
          w.size(),
          (init_model && init_model->Valid() && families != 0)
              ? ext_transfer::NextModel(init_model->Get()->model.get(),
                                        families, age)
              : std::make_unique<ModelState>())) {
  auto& s = *impl_;
  s.writer = std::make_unique<Impl::Writer>(w, encoded);
  CodeModuleHeader(*s.model, s.writer->bits, s.writer->io);
}

WarmResidualStream::WarmResidualStream(std::vector<uint32_t>& w,
                                       const uint8_t* data, size_t len,
                                       const WarmModelSnapshot* init_model,
                                       uint32_t families, AgePolicy age)
    : impl_(new Impl(
          w.size(),
          (init_model && init_model->Valid() && families != 0)
              ? ext_transfer::NextModel(init_model->Get()->model.get(),
                                        families, age)
              : std::make_unique<ModelState>())) {
  auto& s = *impl_;
  s.reader = std::make_unique<Impl::Reader>(w, data, len);
  CodeModuleHeader(*s.model, s.reader->bits, s.reader->io);
}

WarmResidualStream::~WarmResidualStream() = default;

void WarmResidualStream::Observe(const uint32_t* data, uint32_t n) {
  ObserveBits bits;
  ObserveIO io{data};
  size_t p = 0;
  CodeInstruction(*impl_->model, bits, io, n, p, impl_->carry, impl_->hook);
}

bool WarmResidualStream::Through(size_t end) {
  auto& s = *impl_;
  return s.writer ? s.Advance(*s.writer, end) : s.Advance(*s.reader, end);
}

bool WarmResidualStream::Finish() {
  auto& s = *impl_;
  if (s.pos != s.size) return false;
  if (s.writer) {
    if (CodeModuleTail(*s.model, s.writer->bits, s.writer->io) !=
        ARIXV_STATUS_OK)
      return false;
    s.writer->bits.Flush();
    return true;
  }
  return CodeModuleTail(*s.model, s.reader->bits, s.reader->io) ==
             ARIXV_STATUS_OK &&
         s.reader->io.Complete() && s.reader->bits.ConsumedExactly();
}

bool BuildV1BaseFromModule(const uint8_t* data, size_t size, bool copy_words,
                           V1SharedBase* out) {
  *out = V1SharedBase{};
  if (!pack::HostIsLittleEndian() || !IsSpirvModelEligible(data, size)) {
    return false;
  }
  uint32_t magic = 0;
  std::memcpy(&magic, data, 4);
  if (magic == kSpirvMagicSwapped) return false;
  std::vector<pack::FrameSpan> frames;
  std::vector<uint8_t> mask;
  if (!pack::ModuleIdRoles(data, size, &frames, &mask) || frames.empty()) {
    return false;
  }
  std::vector<uint32_t> starts;
  starts.reserve(frames.size() + 1);
  if (frames[0].begin != 0) return false;
  for (size_t i = 0; i < frames.size(); ++i) {
    if (i && frames[i].begin != frames[i - 1].begin + frames[i - 1].nwords) {
      return false;
    }
    starts.push_back(frames[i].begin);
  }
  starts.push_back(frames.back().begin + frames.back().nwords);
  out->valid = true;
  out->nwords = size / 4;
  if (copy_words) {
    out->owned_words.resize(out->nwords);
    std::memcpy(out->owned_words.data(), data, size);
    out->words = out->owned_words.data();
  } else {
    out->words = reinterpret_cast<const uint32_t*>(data);
  }
  out->starts = std::move(starts);
  out->mask = std::move(mask);
  return true;
}

bool DecodeSingleArx2WithPublish(const uint8_t* data, size_t len, uint8_t* out,
                                 size_t out_size, bool need_model,
                                 uint32_t model_families, bool need_base,
                                 WarmModelSnapshot* out_model,
                                 V1SharedBase* out_base) {
  if (out_model) *out_model = {};
  if (out_base) *out_base = {};
  if (!need_model && !need_base) {
    size_t got = out_size;
    return arixv_decode(data, len, out, &got, nullptr) == ARIXV_STATUS_OK &&
           got == out_size;
  }
  // Parse ARX2 header to check if mode == kModeSpirv.
  if (len >= 6 && std::memcmp(data, kContainerMagic, 4) == 0 &&
      data[4] == kModeSpirv) {
    size_t pos = 5;
    uint32_t body_words = 0;
    if (ext_transfer::ReadCompactU32(data, len, &pos, &body_words)) {
      const uint64_t expected = uint64_t{kSpirvHeaderBytes} +
                                uint64_t{body_words} * 4u;
      if (expected == out_size && out_size >= 20 && out_size % 4 == 0) {
        using namespace pack_codec;
        RangeDecoder range(data + pos, len - pos);
        BitDecoder bits(range);
        auto model = std::make_unique<ModelState>();
        model->tracker.Reserve(out_size / 4);
        DecodeIO io(out, out_size);
        arixv_status st = ARIXV_STATUS_OK;
        std::vector<uint32_t> starts;
        std::vector<uint8_t> roles;
        if (need_base) {
          Hook<BitDecoder> hook;
          hook.signal = false;
          st = CodeModuleStructural(*model, bits, io, out_size / 4, hook);
          if (st == ARIXV_STATUS_OK) {
            starts = StartsOf(hook.frames);
            roles = std::move(hook.roles);
          }
        } else {
          NoModuleHook hook;
          st = CodeModule(*model, bits, io, out_size / 4, hook);
        }
        if (st != ARIXV_STATUS_OK || !io.Complete() ||
            !bits.ConsumedExactly()) {
          return false;
        }
        if (need_model && out_model) {
          *out_model = MakeSnapshot(model.get(), model_families);
        }
        if (need_base && out_base) {
          uint32_t magic = 0;
          std::memcpy(&magic, out, 4);
          if (magic != kSpirvMagicSwapped && starts.size() >= 2) {
            out_base->valid = true;
            out_base->words = reinterpret_cast<const uint32_t*>(out);
            out_base->nwords = out_size / 4;
            out_base->starts = std::move(starts);
            out_base->mask = std::move(roles);
          }
        }
        return true;
      }
    }
  }
  // Non-structural ARX2 mode (stored or byte-coded): normal decode, nothing
  // structural to publish.
  size_t got = out_size;
  return arixv_decode(data, len, out, &got, nullptr) == ARIXV_STATUS_OK &&
         got == out_size;
}

bool AnalyzeSingleArx2ForPublish(const uint8_t* arx2_data, size_t arx2_len,
                                 size_t raw_size, bool need_model,
                                 uint32_t model_families, bool need_base,
                                 WarmModelSnapshot* out_model,
                                 V1SharedBase* out_base) {
  std::vector<uint8_t> tmp(raw_size);
  if (!DecodeSingleArx2WithPublish(arx2_data, arx2_len, tmp.data(), raw_size,
                                   need_model, model_families, need_base,
                                   out_model, out_base)) {
    return false;
  }
  if (out_base && out_base->valid) {
    out_base->owned_words.resize(out_base->nwords);
    std::memcpy(out_base->owned_words.data(), tmp.data(), raw_size);
    out_base->words = out_base->owned_words.data();
  }
  return true;
}

bool EncodeWarmRootStream(const pack::ModuleView* roots, size_t count,
                          const RootCodecConfig& cfg,
                          const WarmModelSnapshot* init_model,
                          const V1SharedBase* shared_bases, size_t ns,
                          std::vector<uint8_t>* payload,
                          WarmModelSnapshot* out_final_model,
                          std::vector<V1SharedBase>* out_bases,
                          RootEncodeStats* stats) {
  using namespace pack_codec;
  using Clock = std::chrono::steady_clock;
  payload->clear();
  if (out_final_model) *out_final_model = {};
  if (out_bases) out_bases->clear();
  if (stats) *stats = {};
  if (!pack::HostIsLittleEndian() || count == 0) return false;

  const bool use_v1 =
      cfg.mode == RootCodecMode::kV1 || cfg.mode == RootCodecMode::kV1Fast;
  const bool adapt = cfg.mode != RootCodecMode::kV1Fast;
  const uint32_t fams =
      cfg.mode == RootCodecMode::kContCold ? kFamNone : cfg.families;

  // Build v1 copy plan when in v1 mode.
  pack::Plan plan;
  std::vector<pack::SharedMember> shared_views;
  if (use_v1) {
    const auto t0 = Clock::now();
    shared_views.reserve(ns);
    for (size_t i = 0; i < ns; ++i) {
      shared_views.push_back(shared_bases[i].View());
    }
    pack::PlanBlock(roots, count,
                    shared_views.empty() ? nullptr : shared_views.data(),
                    shared_views.size(), &plan);
    if (stats) {
      stats->plan_ms =
          std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    }
  }

  const auto t_enc = Clock::now();
  RangeEncoder range(*payload);
  BitEncoder bits(range);
  SignalModels sig;

  const size_t total_slots = (use_v1 ? ns : 0) + count;
  std::vector<Base> bases(total_slots);
  std::vector<std::vector<uint32_t>> own_starts(count);
  std::vector<std::vector<uint8_t>> own_masks(count);
  std::vector<IdTable> ids(use_v1 ? total_slots : 0);
  std::vector<CopyMap> maps(use_v1 ? total_slots : 0);
  bool any_candidate = false;
  if (use_v1) {
    for (size_t j = 0; j < ns; ++j) {
      SharedBase(shared_views[j], &bases[j]);
      any_candidate |= bases[j].candidate;
    }
  }

  std::vector<std::vector<uint32_t>> all_words(count);
  std::unique_ptr<ModelState> prev;
  const ModelState* cur_src =
      (init_model && init_model->Valid() && fams != 0)
          ? init_model->Get()->model.get()
          : nullptr;

  if (out_bases) out_bases->resize(count);

  for (size_t k = 0; k < count; ++k) {
    const size_t g = (use_v1 ? ns : 0) + k;
    const pack::ModuleView& m = roots[k];
    if (cfg.allow_dup && g > 0) {
      size_t dup_of = g;
      for (size_t j = 0; j < g; ++j) {
        const uint8_t* d = nullptr;
        size_t n = 0;
        if (use_v1 && j < ns) {
          d = shared_views[j].bytes;
          n = shared_views[j].size;
        } else {
          const size_t lk = use_v1 ? j - ns : j;
          d = roots[lk].data;
          n = roots[lk].size;
        }
        if (n == m.size && (n == 0 || std::memcmp(d, m.data, n) == 0)) {
          dup_of = j;
          break;
        }
      }
      if (bits.CodeBit(sig.dup, dup_of != g)) {
        CodeGamma(bits, sig.dup_dist, static_cast<uint32_t>(g - dup_of));
        continue;
      }
    }
    const bool eligible = IsSpirvModelEligible(m.data, m.size);
    if (!bits.CodeBit(sig.structural, eligible)) {
      if (stats) ++stats->byte_roots;
      ByteModel bm;
      CodeBytePayload(bits, bm, m.data, m.size, [](uint8_t) {});
      continue;
    }
    if (stats) ++stats->structural_roots;
    auto model = ext_transfer::NextModel(cur_src, fams, cfg.age);
    model->tracker.Reserve(m.size / 4);
    std::vector<uint32_t>& words = all_words[k];
    words.resize(m.size / 4);
    std::memcpy(words.data(), m.data, words.size() * 4);
    EncodeIO io(m.data, m.size);
    const bool swapped = io.SwappedHint();

    if (use_v1 || out_bases) {
      const std::vector<pack::Copy>* copies =
          (use_v1 && k < plan.size()) ? &plan[k] : nullptr;
      Hook<BitEncoder> hook;
      if (use_v1) {
        hook.ids = &ids;
        hook.maps = &maps;
        hook.sig = &sig;
        hook.bases = &bases;
        hook.k = static_cast<uint32_t>(g);
        hook.signal = true;
        hook.adapt = adapt;
        hook.any_candidate = any_candidate;
        hook.target = words.data();
        hook.plan = copies ? copies->data() : nullptr;
        hook.plan_count = copies ? copies->size() : 0;
        if (swapped && hook.plan_count) return false;
      } else {
        hook.signal = false;
      }
      if (CodeModuleStructural(*model, bits, io, m.size / 4, hook) !=
          ARIXV_STATUS_OK) {
        return false;
      }
      if (use_v1 && hook.next != hook.plan_count) return false;
      if (stats) {
        stats->total_insts += hook.frames.size();
        if (copies) {
          stats->num_copies += copies->size();
          for (const auto& c : *copies) stats->copied_insts += c.len;
        }
      }
      own_masks[k] = std::move(hook.roles);
      own_starts[k] = StartsOf(hook.frames);
      if (use_v1) {
        MakeBase(words.data(), words.size(), swapped, own_starts[k].data(),
                 own_starts[k].empty() ? 0 : own_starts[k].size() - 1,
                 own_masks[k].data(), &bases[g]);
        any_candidate |= bases[g].candidate;
      }
      if (out_bases && !swapped && own_starts[k].size() >= 2) {
        V1SharedBase& vb = (*out_bases)[k];
        vb.valid = true;
        vb.nwords = words.size();
        vb.owned_words = words;
        vb.words = vb.owned_words.data();
        vb.starts = own_starts[k];
        vb.mask = own_masks[k];
      }
    } else {
      NoModuleHook hook;
      if (CodeModule(*model, bits, io, m.size / 4, hook) != ARIXV_STATUS_OK) {
        return false;
      }
    }
    prev = std::move(model);
    cur_src = prev.get();
  }

  bits.Flush();
  if (stats) {
    stats->encode_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - t_enc).count();
  }
  if (out_final_model && prev) {
    *out_final_model = MakeSnapshot(prev.get(), fams ? fams : kFamExtAll);
  }
  return true;
}

// ---------------------------------------------------------------------------
// WarmRootDecoder: streaming decoder called per root in block coding order.
// ---------------------------------------------------------------------------
struct WarmRootDecoder::Impl {
  RootCodecConfig cfg;
  bool use_v1 = false;
  bool adapt = true;
  uint32_t fams = 0;
  bool publish_model = false;
  uint32_t publish_model_families = kFamExtAll;
  bool publish_bases = false;

  RangeDecoder range;
  BitDecoder bits;
  pack_codec::SignalModels sig;

  std::vector<pack_codec::Base> bases;
  std::vector<pack_codec::IdTable> ids;
  std::vector<pack_codec::CopyMap> maps;
  std::vector<std::pair<const uint8_t*, size_t>> raw_views;  // for allow_dup
  bool any_candidate = false;
  size_t ns = 0;
  size_t k = 0;

  std::deque<V1SharedBase> own_bases;
  std::unique_ptr<ModelState> prev;
  const ModelState* cur_src = nullptr;

  Impl(const uint8_t* data, size_t len, const RootCodecConfig& c,
       const WarmModelSnapshot* init_model, const V1SharedBase* shared_bases,
       size_t ns_in, bool pub_model, uint32_t pub_fams, bool pub_bases)
      : cfg(c),
        use_v1(c.mode == RootCodecMode::kV1 ||
               c.mode == RootCodecMode::kV1Fast),
        adapt(c.mode != RootCodecMode::kV1Fast),
        fams(c.mode == RootCodecMode::kContCold ? kFamNone : c.families),
        publish_model(pub_model),
        publish_model_families(pub_fams),
        publish_bases(pub_bases),
        range(data, len),
        bits(range),
        ns(use_v1 ? ns_in : 0),
        cur_src((init_model && init_model->Valid() && fams != 0)
                    ? init_model->Get()->model.get()
                    : nullptr) {
    if (use_v1 && ns > 0) {
      bases.resize(ns);
      ids.resize(ns);
      maps.resize(ns);
      for (size_t j = 0; j < ns; ++j) {
        const auto sv = shared_bases[j].View();
        pack_codec::SharedBase(sv, &bases[j]);
        any_candidate |= bases[j].candidate;
        if (cfg.allow_dup) raw_views.emplace_back(sv.bytes, sv.size);
      }
    }
  }

  bool DecodeNext(uint8_t* out, size_t size) {
    using namespace pack_codec;
    const size_t g = ns + k;
    if (cfg.allow_dup && g > 0 && bits.CodeBit(sig.dup, false)) {
      const uint32_t d = CodeGamma(bits, sig.dup_dist, 0u);
      if (d == 0 || d > g) return false;
      const auto src = raw_views[g - d];
      if (src.second != size) return false;
      if (size) std::memcpy(out, src.first, size);
      if (use_v1) {
        bases.emplace_back();
        ids.emplace_back();
        maps.emplace_back();
      }
      if (use_v1 || publish_bases) own_bases.emplace_back();
      raw_views.emplace_back(out, size);
      ++k;
      return true;
    }
    if (!bits.CodeBit(sig.structural, false)) {
      ByteModel bm;
      size_t pos = 0;
      CodeBytePayload(bits, bm, nullptr, size, [&](uint8_t b) {
        if (pos < size) out[pos++] = b;
      });
      if (bits.exhausted() || pos != size) return false;
      if (use_v1) {
        bases.emplace_back();
        ids.emplace_back();
        maps.emplace_back();
      }
      if (use_v1 || publish_bases) own_bases.emplace_back();
      if (cfg.allow_dup) raw_views.emplace_back(out, size);
      ++k;
      return true;
    }
    if (size < 20 || size % 4 != 0) return false;
    auto model = ext_transfer::NextModel(cur_src, fams, cfg.age);
    model->tracker.Reserve(size / 4);
    DecodeIO io(out, size);

    if (use_v1 || publish_bases) {
      if (use_v1) {
        bases.emplace_back();
        ids.emplace_back();
        maps.emplace_back();
      }
      // Note: DecodeIO writes little-endian words directly into `out`; on
      // little-endian hosts `out` holds native uint32_t words when non-swapped.
      // Hook::BeforeInstruction needs aligned uint32_t* target (words).
      // Use a temporary aligned word buffer if `out` is not 4-byte aligned,
      // otherwise write straight into `out`!
      const bool aligned = (reinterpret_cast<uintptr_t>(out) & 3u) == 0;
      std::vector<uint32_t> tmp_words;
      uint8_t* dst_bytes = out;
      if (!aligned) {
        tmp_words.assign(size / 4, 0u);
        dst_bytes = reinterpret_cast<uint8_t*>(tmp_words.data());
      }
      DecodeIO aligned_io(dst_bytes, size);
      Hook<BitDecoder> hook;
      if (use_v1) {
        hook.ids = &ids;
        hook.maps = &maps;
        hook.sig = &sig;
        hook.bases = &bases;
        hook.k = static_cast<uint32_t>(g);
        hook.signal = true;
        hook.adapt = adapt;
        hook.any_candidate = any_candidate;
        hook.target = reinterpret_cast<const uint32_t*>(dst_bytes);
      } else {
        hook.signal = false;
      }
      const arixv_status st =
          CodeModuleStructural(*model, bits, aligned_io, size / 4, hook);
      if (st != ARIXV_STATUS_OK || !aligned_io.Complete()) return false;
      if (!aligned) std::memcpy(out, tmp_words.data(), size);
      uint32_t magic = 0;
      std::memcpy(&magic, dst_bytes, 4);
      const bool swapped = magic == kSpirvMagicSwapped;
      V1SharedBase vb;
      vb.starts = StartsOf(hook.frames);
      vb.mask = std::move(hook.roles);
      if (!swapped && vb.starts.size() >= 2) {
        vb.valid = true;
        vb.nwords = size / 4;
        if (!aligned) {
          vb.owned_words = std::move(tmp_words);
          vb.words = vb.owned_words.data();
        } else {
          vb.words = reinterpret_cast<const uint32_t*>(out);
        }
      } else {
        vb.starts.clear();
        vb.mask.clear();
      }
      own_bases.push_back(std::move(vb));
      if (use_v1) {
        const V1SharedBase& b = own_bases.back();
        if (b.valid) {
          MakeBase(b.owned_words.empty() ? b.words : b.owned_words.data(),
                   b.nwords, false, b.starts.data(), b.starts.size() - 1,
                   b.mask.data(), &bases[g]);
          any_candidate |= bases[g].candidate;
        }
      }
    } else {
      NoModuleHook hook;
      const arixv_status st = CodeModule(*model, bits, io, size / 4, hook);
      if (st != ARIXV_STATUS_OK || !io.Complete()) return false;
    }

    prev = std::move(model);
    cur_src = prev.get();
    if (cfg.allow_dup) raw_views.emplace_back(out, size);
    ++k;
    return true;
  }

  bool Finish() { return bits.ConsumedExactly(); }
};

WarmRootDecoder::WarmRootDecoder(const uint8_t* data, size_t len,
                                 const RootCodecConfig& cfg,
                                 const WarmModelSnapshot* init_model,
                                 const V1SharedBase* shared_bases, size_t ns,
                                 bool publish_model,
                                 uint32_t publish_model_families,
                                 bool publish_bases)
    : impl_(new Impl(data, len, cfg, init_model, shared_bases, ns,
                     publish_model, publish_model_families, publish_bases)) {}
WarmRootDecoder::~WarmRootDecoder() = default;

bool WarmRootDecoder::DecodeNext(uint8_t* out, size_t size) {
  return impl_->DecodeNext(out, size);
}
bool WarmRootDecoder::Finish() { return impl_->Finish(); }
WarmModelSnapshot WarmRootDecoder::SnapshotCurrentModel(
    uint32_t families) const {
  return MakeSnapshot(impl_->prev.get(), families);
}
WarmModelSnapshot WarmRootDecoder::TakeFinalModel() {
  return impl_->publish_model
             ? MakeSnapshot(impl_->prev.get(), impl_->publish_model_families)
             : WarmModelSnapshot{};
}
std::vector<V1SharedBase> WarmRootDecoder::TakeOwnBases() {
  std::vector<V1SharedBase> out;
  out.reserve(impl_->own_bases.size());
  for (auto& b : impl_->own_bases) out.push_back(std::move(b));
  impl_->own_bases.clear();
  return out;
}

bool RunGlobalRootOracle(const pack::ModuleView* roots, size_t count,
                         const RootCodecConfig& cfg_in, size_t* out_bytes,
                         RootEncodeStats* stats) {
  if (count == 0) {
    *out_bytes = 0;
    return true;
  }
  RootCodecConfig cfg = cfg_in;
  cfg.allow_dup = true;
  std::vector<uint8_t> payload;
  if (!EncodeWarmRootStream(roots, count, cfg, nullptr, nullptr, 0, &payload,
                            nullptr, nullptr, stats)) {
    return false;
  }
  // Always decode-verify the oracle stream byte-for-byte!
  WarmRootDecoder dec(payload.data(), payload.size(), cfg, nullptr, nullptr, 0,
                      false, kFamNone, false);
  std::vector<std::vector<uint8_t>> outs(count);
  for (size_t i = 0; i < count; ++i) {
    outs[i].resize(roots[i].size);
    if (!dec.DecodeNext(outs[i].data(), outs[i].size())) return false;
    if (roots[i].size &&
        std::memcmp(outs[i].data(), roots[i].data, roots[i].size) != 0) {
      return false;
    }
  }
  if (!dec.Finish()) return false;
  *out_bytes = payload.size();
  return true;
}

}  // namespace warm_root
}  // namespace v1
}  // namespace arixv
