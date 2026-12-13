// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: see arxp_trace.h and docs/development/arxp-trace.md.

#include "arxp_trace.h"
#include "arxp_joint.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <unordered_map>
#include <utility>

#include "arixv/arixv.h"
#include "pack.h"
#include "pack_bulk.h"
#include "range_coder.h"
#ifdef ARIXV_RESEARCH_INST_COST
#include "research_pack.h"
#endif

namespace arixv_trace {

namespace bulk = ::arixv::pack::bulk;
using ::arixv::Prob;
using ::arixv::RangeDecoder;
using ::arixv::RangeEncoder;
using bulk::FullU32Model;
using bulk::GammaModel;
using bulk::Models;

// ---- Field table -------------------------------------------------------------
namespace {
constexpr FieldInfo kFields[kNumFields] = {
    {"has_residual", Coding::kBit, "block"},
    {"residual_words", Coding::kGamma, "block"},
    {"residual_len", Coding::kGamma, "block"},
    {"dup", Coding::kBit, "kind"},
    {"dup_dist", Coding::kGamma, "kind"},
    {"delta", Coding::kBit, "kind"},
    {"arx2_len", Coding::kGamma, "kind"},
    {"num_bases", Coding::kGamma, "bases"},
    {"base_dist", Coding::kGamma, "bases"},
    {"same_hdr", Coding::kBit, "header"},
    {"hdr_word", Coding::kFull, "header"},
    {"bound_delta", Coding::kFull, "header"},
    {"uses_remap", Coding::kBit, "remap"},
    {"num_runs", Coding::kU32, "remap"},
    {"run_skip", Coding::kU32, "remap"},
    {"run_count", Coding::kGamma, "remap"},
    {"run_ddelta", Coding::kFull, "remap"},
    {"num_overrides", Coding::kU32, "remap"},
    {"ov_skip", Coding::kU32, "remap"},
    {"ov_delta", Coding::kFull, "remap"},
    {"span_is_copy_after_literal", Coding::kBit, "spans"},
    {"span_is_copy_after_copy", Coding::kBit, "spans"},
    {"switch_base", Coding::kBit, "spans"},
    {"base_slot", Coding::kU32, "spans"},
    {"span_len_literal", Coding::kGamma, "spans"},
    {"span_len_copy", Coding::kGamma, "spans"},
    {"src_is_expected", Coding::kBit, "spans"},
    {"src_delta", Coding::kFull, "spans"},
    {"has_patches", Coding::kBit, "patch_pos"},
    {"num_patches", Coding::kGamma, "patch_pos"},
    {"patch_skip", Coding::kU32, "patch_pos"},
    {"patch_same_delta", Coding::kBit, "patch_val"},
    {"patch_delta", Coding::kFull, "patch_val"},
};
}  // namespace

const FieldInfo& Info(Field f) { return kFields[f < kNumFields ? f : 0]; }

const char* CostKindName(CostKind k) {
  switch (k) {
    case CostKind::kActualBytes: return "actual";
    case CostKind::kModelBits: return "model";
    case CostKind::kEstimate: return "estimate";
    case CostKind::kOracle: return "oracle";
    case CostKind::kCount: return "count";
  }
  return "?";
}

const char* KindName(Kind k) {
  switch (k) {
    case Kind::kEmpty: return "empty";
    case Kind::kDup: return "dup";
    case Kind::kDelta: return "delta";
    case Kind::kArx2: return "arx2";
    case Kind::kStored: return "stored";
  }
  return "?";
}

// ---- Coders --------------------------------------------------------------------
// One generic implementation of the §6.4 primitives for three coders: the
// trace reader (decodes and measures), a cost-only coder (experiments) and a
// real range encoder (reconciliation). Costs are -log2 of the probability
// of the coded bit before the model update; direct bits cost one bit.
namespace {

inline double BitCost(uint32_t v0, int bit) {
  const double scale = static_cast<double>(::arixv::kProbScale);
  double p0 = static_cast<double>(v0) / scale;
  if (p0 <= 0) p0 = 0.5 / scale;
  if (p0 >= 1) p0 = 1 - 0.5 / scale;
  return -std::log2(bit ? 1 - p0 : p0);
}

struct DecCoder {
  static constexpr bool kEncoding = false;
  RangeDecoder rc;
  double bits = 0;
  DecCoder(const uint8_t* p, size_t n) : rc(p, n) {}
  int Bit(Prob& p, int) {
    const uint32_t v = p.value();
    const int b = rc.DecodeBit(p);
    bits += BitCost(v, b);
    return b;
  }
  int Direct(int) {
    bits += 1;
    return rc.DecodeBitDirect();
  }
};

struct CostCoder {
  static constexpr bool kEncoding = true;
  double bits = 0;
  int Bit(Prob& p, int b) {
    bits += BitCost(p.value(), b);
    p.Update(b);
    return b;
  }
  int Direct(int b) {
    bits += 1;
    return b;
  }
};

struct EncCoder {
  static constexpr bool kEncoding = true;
  RangeEncoder& rc;
  double bits = 0;
  explicit EncCoder(RangeEncoder& r) : rc(r) {}
  int Bit(Prob& p, int b) {
    bits += BitCost(p.value(), b);
    rc.EncodeBit(p, b);
    return b;
  }
  int Direct(int b) {
    bits += 1;
    rc.EncodeBitDirect(b);
    return b;
  }
};

template <class C>
uint32_t CodeGamma(C& c, GammaModel& g, uint32_t v) {
  const uint32_t n = C::kEncoding ? bulk::BitWidth(v) : 0;
  uint32_t len = 1;
  while (len < 32) {
    const int gt = c.Bit(g.len[len], n > len ? 1 : 0);
    if (!gt) break;
    ++len;
  }
  uint32_t out = 1;
  for (int j = static_cast<int>(len) - 2; j >= 0; --j) {
    const int depth = static_cast<int>(len) - 2 - j;
    const int want = static_cast<int>((v >> j) & 1u);
    const int bit = depth < 2 ? c.Bit(g.mant[len][depth], want) : c.Direct(want);
    out = (out << 1) | static_cast<uint32_t>(bit);
  }
  return out;
}

template <class C>
uint32_t CodeFull(C& c, FullU32Model& m, uint32_t v) {
  if (c.Bit(m.is_zero, v == 0 ? 1 : 0)) return 0;
  if (!c.Bit(m.is_high, (v & 0x80000000u) ? 1 : 0)) {
    return CodeGamma(c, m.lo, v);
  }
  uint32_t out = 0x80000000u;
  for (int b = 30; b >= 0; --b) {
    out |= static_cast<uint32_t>(c.Direct(static_cast<int>((v >> b) & 1u)))
           << b;
  }
  return out;
}

// The model each field codes with.
Prob* BitModel(Models& md, Field f) {
  switch (f) {
    case kHasResidual: return &md.has_residual;
    case kDup: return &md.dup;
    case kDelta: return &md.delta;
    case kSameHdr: return &md.same_hdr;
    case kUsesRemap: return &md.uses_remap;
    case kSpanIsCopyAfterLiteral: return &md.span_is_copy[0];
    case kSpanIsCopyAfterCopy: return &md.span_is_copy[1];
    case kSwitchBase: return &md.switch_base;
    case kSrcIsExpected: return &md.src_is_expected;
    case kHasPatches: return &md.has_patches;
    case kPatchSameDelta: return &md.patch_same_delta;
    default: return nullptr;
  }
}
GammaModel* GammaFor(Models& md, Field f) {
  switch (f) {
    case kResidualWords: return &md.residual_words;
    case kResidualLen: return &md.residual_len;
    case kDupDist: return &md.dup_dist;
    case kArx2Len: return &md.arx2_len;
    case kNumBases: return &md.num_bases;
    case kBaseDist: return &md.base_dist;
    case kRunCount: return &md.run_count;
    case kSpanLenLiteral: return &md.span_len[0];
    case kSpanLenCopy: return &md.span_len[1];
    case kNumPatches: return &md.num_patches;
    case kNumRuns: return &md.num_runs;
    case kRunSkip: return &md.run_skip;
    case kNumOverrides: return &md.num_overrides;
    case kOvSkip: return &md.ov_skip;
    case kBaseSlot: return &md.base_slot;
    case kPatchSkip: return &md.patch_skip;
    default: return nullptr;
  }
}
FullU32Model* FullFor(Models& md, Field f) {
  switch (f) {
    case kHdrWord: return &md.hdr_word;
    case kBoundDelta: return &md.bound_delta;
    case kRunDdelta: return &md.run_ddelta;
    case kOvDelta: return &md.ov_delta;
    case kSrcDelta: return &md.src_delta;
    case kPatchDelta: return &md.patch_delta;
    default: return nullptr;
  }
}

template <class C>
uint32_t CodeField(C& c, Models& md, Field f, uint32_t v) {
  switch (kFields[f].coding) {
    case Coding::kBit: return static_cast<uint32_t>(c.Bit(*BitModel(md, f), v ? 1 : 0));
    case Coding::kGamma: return CodeGamma(c, *GammaFor(md, f), v);
    case Coding::kU32: return CodeGamma(c, *GammaFor(md, f), v + 1u) - 1u;
    case Coding::kFull: return CodeFull(c, *FullFor(md, f), v);
  }
  return 0;
}

size_t VarSize(uint64_t v) {
  size_t n = 1;
  while (v >= 0x80) {
    v >>= 7;
    ++n;
  }
  return n;
}

uint32_t Load32(const uint8_t* p) {
  uint32_t w;
  std::memcpy(&w, p, 4);
  return w;
}

// ---- Container header (§2) -----------------------------------------------------
struct Header {
  uint8_t version = 0, pack_flags = 0, codec = 0;
  uint32_t m = 0, s1 = 0, s2 = 0;
  std::vector<uint64_t> size;
  std::vector<uint32_t> block, position;
  std::vector<uint64_t> payload_len;
  std::vector<uint8_t> stored;
  uint64_t header_bytes = 0;
};

bool ReadVar(const uint8_t* p, size_t n, size_t* pos, uint64_t* v) {
  uint64_t out = 0;
  for (unsigned shift = 0; shift < 64; shift += 7) {
    if (*pos >= n) return false;
    const uint8_t c = p[(*pos)++];
    out |= uint64_t{c & 0x7fu} << shift;
    if (!(c & 0x80)) {
      *v = out;
      return true;
    }
  }
  return false;
}

bool ParseHeader(const uint8_t* p, size_t n, Header* h, std::string* err,
                 bool live = false) {
  // arixv_pack_inspect has validated the header; this re-reads it.
  if (n < 8 || std::memcmp(p, live ? "ARXK" : "ARXP", 4) != 0) {
    *err = "not an ARXP pack";
    return false;
  }
  h->version = p[4];
  h->pack_flags = p[5];
  h->codec = p[6];
  size_t pos = 8;
  uint64_t v = 0;
  auto var = [&](uint64_t* out) { return ReadVar(p, n, &pos, out); };
  if (!var(&v)) return false;
  h->m = static_cast<uint32_t>(v);
  if (!var(&v)) return false;
  h->s1 = static_cast<uint32_t>(v);
  if (!var(&v)) return false;
  h->s2 = static_cast<uint32_t>(v);
  h->size.resize(h->m);
  h->block.resize(h->m);
  for (uint32_t i = 0; i < h->m; ++i) {
    if (!var(&h->size[i]) || !var(&v)) return false;
    h->block[i] = static_cast<uint32_t>(v);
  }
  h->position.assign(h->m, kNone);
  if (!(h->pack_flags & 1)) {
    for (uint32_t i = 0; i < h->m; ++i) {
      if (!var(&v)) return false;
      h->position[i] = static_cast<uint32_t>(v);
    }
  }
  const uint32_t nb = h->s1 + h->s2;
  h->payload_len.resize(nb);
  h->stored.resize(nb);
  for (uint32_t b = 0; b < nb; ++b) {
    if (!var(&v)) return false;
    h->payload_len[b] = v >> 1;
    h->stored[b] = static_cast<uint8_t>(v & 1);
  }
  h->header_bytes = pos + 8;
  return h->header_bytes <= n;
}

// ---- Block reader ------------------------------------------------------------------
class BlockReader {
 public:
  BlockReader(Trace& t, uint32_t block, const uint8_t* payload, size_t n,
              const std::vector<uint32_t>& shared, joint::Factory factory)
      : t_(t), bi_(block), p_(payload), n_(n), shared_(shared),
        stream_(factory ? factory() : nullptr) {}

  bool Run(std::string* err);

 private:
  Block& B() { return t_.blocks[bi_]; }
  uint32_t View(uint64_t g) const {
    const Block& b = t_.blocks[bi_];
    return g < shared_.size() ? shared_[g]
                              : b.first_member + static_cast<uint32_t>(
                                                     g - shared_.size());
  }
  const uint8_t* Take(uint64_t len) {
    if (len > n_ - pos_) return nullptr;
    const uint8_t* q = p_ + pos_;
    pos_ += static_cast<size_t>(len);
    return q;
  }
  // Each symbol's cost is summed from zero over its own bits, so it does
  // not depend on the size of the running total.
  uint32_t Code(Field f) {
    const double total = c_->bits;
    c_->bits = 0;
    const uint32_t v = CodeField(*c_, md_, f, 0);
    Symbol s;
    s.bits = c_->bits;
    c_->bits = total + s.bits;
    s.value = v;
    s.member = cur_member_;
    s.field = f;
    t_.symbols.push_back(s);
    Block& b = B();
    b.field_bits[f] += s.bits;
    b.cmd_model_bits += s.bits;
    return v;
  }
  bool Fail(std::string* err, const char* what) {
    char buf[160];
    std::snprintf(buf, sizeof buf, "block %u: %s", bi_, what);
    *err = buf;
    return false;
  }
  bool Delta(uint32_t mi, uint64_t g, std::string* err);
  void Index(uint32_t mi);

  Trace& t_;
  uint32_t bi_;
  const uint8_t* p_;
  size_t n_;
  size_t pos_ = 0;
  const std::vector<uint32_t>& shared_;
  std::unique_ptr<joint::PatchStream> stream_;
  DecCoder* c_ = nullptr;
  Models md_{};
  uint32_t cur_member_ = kNone;
  std::vector<uint32_t> residual_;
  uint64_t res_pos_ = 0;
};

// ID positions and instruction starts of a member decoded without a
// derivation (§6.2: the scan of its bytes).
void BlockReader::Index(uint32_t mi) {
  Member& m = t_.members[mi];
  const std::vector<uint8_t>& bytes = t_.modules[m.module];
  std::vector<bulk::Frame> frames;
  std::vector<uint32_t> ids;
  uint32_t max_id = 0;
  const bool ok = bulk::ScanIdsImpl(bytes.data(), bytes.size(), &ids, &max_id,
                                    &frames, /*use_fast=*/false);
  m.inst_begin.clear();
  if (ok) {
    for (const bulk::Frame& f : frames) m.inst_begin.push_back(f.begin);
  }
  if (m.kind == Kind::kDelta && ok) {
    for (uint32_t sp = m.first_span; sp < m.first_span + m.num_spans; ++sp) {
      const Span& span = t_.spans[sp];
      for (uint32_t pi = span.first_patch;
           pi < span.first_patch + span.num_patches; ++pi) {
        t_.patches[pi].target_id = std::binary_search(
            ids.begin(), ids.end(), span.at + t_.patches[pi].off);
      }
    }
  }
  if (m.kind != Kind::kDelta) {
    m.indexed = ok;
    m.ids = ok ? std::move(ids) : std::vector<uint32_t>{};
    m.max_id = ok ? max_id : 0;
  }
}

bool BlockReader::Delta(uint32_t mi, uint64_t g, std::string* err) {
  Member& self = t_.members[mi];
  const uint32_t nb = Code(kNumBases);
  if (nb == 0 || nb > bulk::kMaxBases || nb > g) return Fail(err, "bad base count");
  self.first_base = static_cast<uint32_t>(t_.bases.size());
  self.num_bases = nb;
  struct SlotState {
    uint32_t member;
    uint32_t body_words;
    uint32_t expected = 0, pdelta = 0;
    std::vector<uint32_t> map;  // empty: no remap
  };
  std::vector<SlotState> slots(nb);
  for (uint32_t b = 0; b < nb; ++b) {
    const uint32_t d = Code(kBaseDist);
    if (d == 0 || d > g) return Fail(err, "bad base distance");
    Base base;
    base.g = static_cast<uint32_t>(g - d);
    base.member = View(base.g);
    base.shared = base.g < shared_.size();
    const Member& bm = t_.members[base.member];
    if (!bm.indexed) return Fail(err, "base is not a copy source");
    slots[b].member = base.member;
    slots[b].body_words = static_cast<uint32_t>(bm.size / 4 - 5);
    t_.bases.push_back(base);
  }
  const Member& b0 = t_.members[slots[0].member];
  const uint8_t* b0b = t_.modules[b0.module].data();
  uint32_t hdr[5];
  hdr[0] = bulk::kSpirvMagic;
  self.same_hdr = Code(kSameHdr) != 0;
  if (self.same_hdr) {
    hdr[1] = Load32(b0b + 4);
    hdr[2] = Load32(b0b + 8);
    hdr[4] = Load32(b0b + 16);
  } else {
    hdr[1] = Code(kHdrWord);
    hdr[2] = Code(kHdrWord);
    hdr[4] = Code(kHdrWord);
  }
  self.bound_delta = bulk::UnZigZag(Code(kBoundDelta));
  hdr[3] = Load32(b0b + 12) + static_cast<uint32_t>(self.bound_delta);
  uint8_t* out = t_.modules[self.module].data();
  std::memcpy(out, hdr, 20);
  for (uint32_t b = 0; b < nb; ++b) {
    Base& base = t_.bases[self.first_base + b];
    const double before = c_->bits;
    base.remap = Code(kUsesRemap) != 0;
    if (base.remap) {
      base.map_size = t_.members[base.member].max_id + 1;
      std::vector<uint32_t>& map = slots[b].map;
      map.resize(base.map_size);
      for (uint32_t x = 0; x < base.map_size; ++x) map[x] = x;
      base.first_run = static_cast<uint32_t>(t_.runs.size());
      base.num_runs = Code(kNumRuns);
      uint64_t prev_end = 0;
      int32_t prev_d = 0;
      for (uint32_t r = 0; r < base.num_runs; ++r) {
        const uint64_t start = prev_end + Code(kRunSkip);
        const uint32_t count = Code(kRunCount);
        const int32_t d = static_cast<int32_t>(
            static_cast<uint32_t>(prev_d) +
            static_cast<uint32_t>(bulk::UnZigZag(Code(kRunDdelta))));
        if (start + count > base.map_size) return Fail(err, "bad remap run");
        for (uint64_t x = start; x < start + count; ++x) {
          map[x] = static_cast<uint32_t>(x) + static_cast<uint32_t>(d);
        }
        t_.runs.push_back({static_cast<uint32_t>(start), count, d});
        prev_end = start + count;
        prev_d = d;
      }
      base.first_ov = static_cast<uint32_t>(t_.ovs.size());
      base.num_ovs = Code(kNumOverrides);
      uint64_t prev = 0;
      int32_t prev_od = 0;
      for (uint32_t o = 0; o < base.num_ovs; ++o) {
        const uint64_t skip = Code(kOvSkip);
        const uint64_t id = o == 0 ? skip : prev + skip + 1;
        const int32_t d = static_cast<int32_t>(
            static_cast<uint32_t>(prev_od) +
            static_cast<uint32_t>(bulk::UnZigZag(Code(kOvDelta))));
        if (id >= base.map_size) return Fail(err, "bad remap override");
        map[id] = static_cast<uint32_t>(id) + static_cast<uint32_t>(d);
        t_.ovs.push_back({static_cast<uint32_t>(id),
                          static_cast<uint32_t>(id) + static_cast<uint32_t>(d)});
        prev = id;
        prev_od = d;
      }
    }
    base.remap_bits = c_->bits - before;
  }
  const uint32_t body_words = static_cast<uint32_t>(self.size / 4 - 5);
  uint8_t* body = out + 20;
  std::vector<uint32_t> pos;
  uint32_t max_id = 0, at = 0, cur = 0;
  int prev_copy = 0;
  self.first_span = static_cast<uint32_t>(t_.spans.size());
  while (at < body_words) {
    const uint32_t room = body_words - at;
    const double before = c_->bits;
    Span sp;
    sp.at = at;
    const int is_copy =
        Code(prev_copy ? kSpanIsCopyAfterCopy : kSpanIsCopyAfterLiteral) != 0;
    prev_copy = is_copy;
    sp.copy = is_copy;
    if (!is_copy) {
      const uint32_t len = Code(kSpanLenLiteral);
      if (len > room || len > residual_.size() - res_pos_) {
        return Fail(err, "bad literal span");
      }
      std::memcpy(body + 4 * size_t{at}, residual_.data() + res_pos_,
                  4 * size_t{len});
      bulk::ScanRange(body, at, len, &pos, &max_id);
      sp.len = len;
      sp.res_off = static_cast<uint32_t>(res_pos_);
      res_pos_ += len;
      at += len;
      self.literal_words += len;
      sp.bits = c_->bits - before;
      t_.spans.push_back(sp);
      continue;
    }
    if (nb > 1 && Code(kSwitchBase)) {
      cur = Code(kBaseSlot);
      if (cur >= nb) return Fail(err, "bad base slot");
    }
    SlotState& sl = slots[cur];
    const uint32_t len = Code(kSpanLenCopy);
    if (len > room) return Fail(err, "bad copy length");
    uint32_t src = sl.expected;
    sp.src_expected = Code(kSrcIsExpected) != 0;
    if (!sp.src_expected) {
      src += static_cast<uint32_t>(bulk::UnZigZag(Code(kSrcDelta)));
    }
    if (uint64_t{src} + len > sl.body_words) return Fail(err, "bad copy source");
    sl.expected = src + len;
    const Member& bm = t_.members[sl.member];
    const uint8_t* sb = t_.modules[bm.module].data() + 20;
    uint8_t* dst = body + 4 * size_t{at};
    std::memcpy(dst, sb + 4 * size_t{src}, 4 * size_t{len});
    const auto lo = std::lower_bound(bm.ids.begin(), bm.ids.end(), src);
    const auto hi = std::lower_bound(lo, bm.ids.end(), uint64_t{src} + len,
                                     [](uint32_t a, uint64_t b) { return a < b; });
    sp.ib = static_cast<uint32_t>(lo - bm.ids.begin());
    sp.ie = static_cast<uint32_t>(hi - bm.ids.begin());
    if (!sl.map.empty()) {
      for (uint32_t i = sp.ib; i < sp.ie; ++i) {
        const uint32_t rel = bm.ids[i] - src;
        const uint32_t v = Load32(sb + 4 * size_t{bm.ids[i]});
        if (v >= sl.map.size()) return Fail(err, "ID above the remap table");
        const uint32_t w = sl.map[v];
        std::memcpy(dst + 4 * size_t{rel}, &w, 4);
      }
    }
    sp.slot = cur;
    sp.src = src;
    sp.len = len;
    sp.first_patch = static_cast<uint32_t>(t_.patches.size());
    if (stream_) {
      joint::Copy copy{mi, nb, cur, sl.member, len, sb + 4ull * src,
                       bm.ids.data(), bm.max_id, sl.map, src, sp.ib, sp.ie};
      joint::Patches patches;
      if (!stream_->Decode(c_->rc, copy, patches))
        return Fail(err, "bad joint patches");
      for (size_t j = 0; j < patches.offsets.size(); ++j)
        std::memcpy(dst + 4ull * patches.offsets[j], &patches.values[j], 4);
    } else if (Code(kHasPatches)) {
      const uint32_t np = Code(kNumPatches);
      uint64_t off = 0;
      for (uint32_t i = 0; i < np; ++i) {
        Patch pt;
        const uint64_t skip = Code(kPatchSkip);
        off = i == 0 ? skip : off + skip + 1;
        if (off >= len) return Fail(err, "bad patch offset");
        pt.pos_bits = t_.symbols.back().bits;
        pt.same_delta = Code(kPatchSameDelta) != 0;
        pt.value_bits = t_.symbols.back().bits;
        if (!pt.same_delta) {
          sl.pdelta = static_cast<uint32_t>(bulk::UnZigZag(Code(kPatchDelta)));
          pt.value_bits += t_.symbols.back().bits;
        }
        pt.off = static_cast<uint32_t>(off);
        uint8_t* w = dst + 4 * static_cast<size_t>(off);
        pt.base_word = Load32(sb + 4 * (size_t{src} + off));
        pt.mapped = Load32(w);
        pt.delta = sl.pdelta;
        pt.actual = pt.mapped + sl.pdelta;
        std::memcpy(w, &pt.actual, 4);
        pt.at_id = std::binary_search(lo, hi, static_cast<uint32_t>(src + off));
        t_.patches.push_back(pt);
      }
      sp.num_patches = np;
      self.patches += np;
    }
    bulk::InheritIds(bm.ids.data(), sp.ib, sp.ie, src, at, dst, &pos, &max_id);
    self.copied_words += len;
    at += len;
    sp.bits = c_->bits - before;
    t_.spans.push_back(sp);
  }
  self.num_spans = static_cast<uint32_t>(t_.spans.size()) - self.first_span;
  self.indexed = true;
  self.ids = std::move(pos);
  self.max_id = max_id;
  return true;
}

bool BlockReader::Run(std::string* err) {
  Block& blk = B();
  size_t p = 0;
  uint64_t cmd_len = 0;
  if (!ReadVar(p_, n_, &p, &cmd_len)) return Fail(err, "bad command length");
  blk.varint_bytes = static_cast<uint32_t>(p);
  pos_ = p;
  const uint8_t* cmd = Take(cmd_len);
  if (!cmd) return Fail(err, "truncated command stream");
  blk.cmd_bytes = cmd_len;
  blk.first_symbol = static_cast<uint32_t>(t_.symbols.size());
  DecCoder coder(cmd, static_cast<size_t>(cmd_len));
  c_ = &coder;
  if (Code(kHasResidual)) {
    const uint32_t words = Code(kResidualWords);
    const uint32_t len = Code(kResidualLen);
    const uint8_t* s = Take(len);
    if (!s) return Fail(err, "truncated residual");
    blk.residual_bytes = len;
    blk.residual_words = words;
    std::vector<uint32_t> res(size_t{words} + 5);
    size_t got = res.size() * 4;
    if (arixv_decode(s, len, res.data(), &got, nullptr) != ARIXV_STATUS_OK ||
        got != res.size() * 4) {
      return Fail(err, "bad residual stream");
    }
    blk.residual_bound = res[3];
    residual_.assign(res.begin() + 5, res.end());
  }
  for (uint32_t j = 0; j < blk.num_members; ++j) {
    const uint32_t mi = blk.first_member + j;
    Member& m = t_.members[mi];
    cur_member_ = mi;
    const size_t sym0 = t_.symbols.size();
    const uint64_t g = blk.ns + j;
    uint8_t* out = t_.modules[m.module].data();
    if (m.size == 0) {
      m.kind = Kind::kEmpty;
      continue;
    }
    if (g > 0 && Code(kDup)) {
      const uint32_t d = Code(kDupDist);
      if (d == 0 || d > g) return Fail(err, "bad duplicate distance");
      m.kind = Kind::kDup;
      m.dup_member = View(g - d);
      const Member& src = t_.members[m.dup_member];
      if (src.size != m.size) return Fail(err, "duplicate size differs");
      std::memcpy(out, t_.modules[src.module].data(), m.size);
    } else if (m.size >= 20 && m.size % 4 == 0 && Code(kDelta)) {
      m.kind = Kind::kDelta;
      if (!Delta(mi, g, err)) return false;
    } else {
      m.kind = Kind::kArx2;
      const uint32_t len = Code(kArx2Len);
      const uint8_t* s = Take(len);
      if (!s) return Fail(err, "truncated ARX2 member");
      size_t got = static_cast<size_t>(m.size);
      if (arixv_decode(s, len, out, &got, nullptr) != ARIXV_STATUS_OK ||
          got != m.size) {
        return Fail(err, "bad ARX2 member");
      }
      m.arx2_bytes = len;
      blk.arx2_bytes += len;
    }
    for (size_t s = sym0; s < t_.symbols.size(); ++s) {
      t_.members[mi].cmd_bits += t_.symbols[s].bits;
    }
    Index(mi);
  }
  if (coder.rc.exhausted() || coder.rc.consumed_size() != cmd_len) {
    return Fail(err, "command stream not consumed exactly");
  }
  if (res_pos_ != residual_.size() || pos_ != n_) {
    return Fail(err, "payload not consumed exactly");
  }
  blk.num_symbols = static_cast<uint32_t>(t_.symbols.size()) - blk.first_symbol;
  t_.residuals[bi_] = std::move(residual_);
  return true;
}

}  // namespace

// ---- ParsePack -----------------------------------------------------------------------
static bool ReadPack(const uint8_t* pack, size_t size, Trace* t,
                     std::string* err, joint::Factory factory) {
  std::string meta = std::move(t->meta);
  Oracle oracle = std::move(t->oracle);
  *t = Trace{};
  t->meta = std::move(meta);
  t->oracle = std::move(oracle);
  arixv_pack_info info{};
  info.struct_size = sizeof info;
  if (arixv_pack_inspect(pack, size, &info) != ARIXV_STATUS_OK) {
    *err = "arixv_pack_inspect rejects the pack";
    return false;
  }
  if (!(info.flags & ARIXV_PACK_INFO_BULK)) {
    *err = "not an ARXP v2 pack (traces cover v2 only)";
    return false;
  }
  Header h;
  if (!ParseHeader(pack, size, &h, err)) {
    if (err->empty()) *err = "bad header";
    return false;
  }
  t->pack.assign(pack, pack + size);
  t->header_bytes = h.header_bytes;
  t->s1 = h.s1;
  t->s2 = h.s2;
  const uint32_t nb = h.s1 + h.s2;
  // Members of each block in coding order.
  std::vector<std::vector<uint32_t>> order(nb);
  for (uint32_t i = 0; i < h.m; ++i) order[h.block[i]].push_back(i);
  for (auto& o : order) {
    if (h.pack_flags & 1) continue;  // implicit: ascending module index
    std::vector<uint32_t> by_pos(o.size(), kNone);
    for (uint32_t i : o) {
      if (h.position[i] >= o.size()) {
        *err = "bad position";
        return false;
      }
      by_pos[h.position[i]] = i;
    }
    o = std::move(by_pos);
  }
  t->modules.resize(h.m);
  t->member_of_module.assign(h.m, kNone);
  t->blocks.resize(nb);
  t->residuals.resize(nb);
  for (uint32_t i = 0; i < h.m; ++i) t->modules[i].resize(h.size[i]);
  uint64_t off = h.header_bytes;
  std::vector<uint32_t> shared;  // stage-1 members, block then coding order
  for (uint32_t b = 0; b < nb; ++b) {
    Block& blk = t->blocks[b];
    blk.index = b;
    blk.stage = b < h.s1 ? 1 : 2;
    blk.stored = h.stored[b] != 0;
    blk.ns = b < h.s1 ? 0 : static_cast<uint32_t>(shared.size());
    blk.payload_off = off;
    blk.payload_bytes = h.payload_len[b];
    blk.first_member = static_cast<uint32_t>(t->members.size());
    blk.num_members = static_cast<uint32_t>(order[b].size());
    for (uint32_t j = 0; j < order[b].size(); ++j) {
      Member m;
      m.module = order[b][j];
      m.block = b;
      m.pos = j;
      m.g = blk.ns + j;
      m.size = h.size[m.module];
      t->member_of_module[m.module] = static_cast<uint32_t>(t->members.size());
      t->members.push_back(std::move(m));
      blk.raw_bytes += h.size[order[b][j]];
    }
    if (off + blk.payload_bytes > size) {
      *err = "payload out of range";
      return false;
    }
    const uint8_t* payload = pack + off;
    if (blk.stored) {
      uint64_t p = 0;
      for (uint32_t j = 0; j < blk.num_members; ++j) {
        const uint32_t mi = blk.first_member + j;
        Member& m = t->members[mi];
        m.kind = m.size ? Kind::kStored : Kind::kEmpty;
        if (m.size) std::memcpy(t->modules[m.module].data(), payload + p, m.size);
        p += m.size;
        // Stored members publish the scan of their bytes (§6.2).
        std::vector<bulk::Frame> frames;
        m.indexed = bulk::ScanIdsImpl(t->modules[m.module].data(), m.size,
                                      &m.ids, &m.max_id, &frames, false);
        if (!m.indexed) {
          m.ids.clear();
          m.max_id = 0;
        }
        for (const bulk::Frame& f : frames) m.inst_begin.push_back(f.begin);
      }
    } else {
      // Stage-1 blocks see no shared members (§3.1).
      static const std::vector<uint32_t> kNoShared;
      BlockReader r(*t, b, payload, static_cast<size_t>(blk.payload_bytes),
                    b < h.s1 ? kNoShared : shared, factory);
      if (!r.Run(err)) return false;
    }
    if (b < h.s1) {
      for (uint32_t j = 0; j < blk.num_members; ++j) {
        shared.push_back(blk.first_member + j);
      }
    }
    off += blk.payload_bytes;
  }
  if (off != size) {
    *err = "payloads do not end at the pack end";
    return false;
  }
  // Experimental streams are compared to the original modules by the
  // prototype driver. The v2 decoder only checks standard streams.
  if (factory) return true;
  // Independent check: the production decoder must produce the same bytes.
  std::vector<std::vector<uint8_t>> ref(h.m);
  std::vector<void*> outs(h.m);
  std::vector<size_t> caps(h.m);
  for (uint32_t i = 0; i < h.m; ++i) {
    ref[i].resize(static_cast<size_t>(h.size[i]) + 1);
    outs[i] = ref[i].data();
    caps[i] = static_cast<size_t>(h.size[i]);
  }
  arixv_pack_outputs po{};
  po.struct_size = sizeof po;
  po.module_count = h.m;
  po.outs = outs.data();
  po.caps = caps.data();
  if (arixv_pack_decode(pack, size, &po, nullptr) != ARIXV_STATUS_OK) {
    *err = "arixv_pack_decode failed";
    return false;
  }
  // In decode order, so the first difference reported is the earliest.
  for (const Member& om : t->members) {
    const uint32_t i = om.module;
    if (h.size[i] &&
        std::memcmp(ref[i].data(), t->modules[i].data(), h.size[i]) != 0) {
      char buf[256];
      size_t w = 0;
      while (w + 4 <= h.size[i] &&
             std::memcmp(ref[i].data() + w, t->modules[i].data() + w, 4) == 0) {
        w += 4;
      }
      const Member& dm = t->members[t->member_of_module[i]];
      std::snprintf(buf, sizeof buf,
                    "trace reader and arixv_pack_decode differ on module %u "
                    "(block %u, position %u, %s, first difference at byte %zu)",
                    i, dm.block, dm.pos, KindName(dm.kind), w);
      *err = buf;
      return false;
    }
  }
  return true;
}

bool ParsePack(const uint8_t* pack, size_t size, Trace* t, std::string* err) {
  return ReadPack(pack, size, t, err, nullptr);
}

bool joint::DecodePack(const Bytes& input, Factory factory,
                       std::vector<Bytes>* modules, std::string* err) {
  if (!factory || input.size() < 8 || std::memcmp(input.data(), "ARXJ", 4))
    return false;
  // ARXJ tags an otherwise standard container with a canonical ARXP header
  // checksum. Restore the magic only for the shared header parser.
  Bytes bytes = input;
  bytes[3] = 'P';
  Trace decoded;
  if (!ReadPack(bytes.data(), bytes.size(), &decoded, err, factory)) return false;
  *modules = std::move(decoded.modules);
  return true;
}

// Keep every non-patch symbol and the standalone/residual streams intact.
// Each copy has one kHasPatches event, including copies with zero patches.
bool joint::EncodePack(const Trace& t, Factory factory, Bytes* out) {
  namespace pk = ::arixv::pack;
  std::vector<pk::ModuleView> views;
  for (const auto& m : t.modules) views.push_back({m.data(), m.size()});
  std::vector<std::vector<uint32_t>> layout;
  std::vector<uint8_t> stored;
  std::vector<Bytes> payloads;
  for (const Block& b : t.blocks) {
    layout.emplace_back();
    for (uint32_t j = 0; j < b.num_members; ++j)
      layout.back().push_back(t.members[b.first_member + j].module);
    stored.push_back(b.stored);
    const auto start = t.pack.begin() + b.payload_off;
    if (b.stored) {
      payloads.emplace_back(start, start + b.payload_bytes);
      continue;
    }
    Bytes cmd;
    RangeEncoder rc(cmd);
    EncCoder enc(rc);
    Models models{};
    auto stream = factory();
    uint32_t member = kNone, next = 0;
    std::vector<Words> maps;
    for (uint32_t i = b.first_symbol; i < b.first_symbol + b.num_symbols; ++i) {
      const Symbol& sym = t.symbols[i];
      if (sym.field < kHasPatches) {
        CodeField(enc, models, sym.field, sym.value);
        continue;
      }
      if (sym.field != kHasPatches) continue;
      const Member& m = t.members[sym.member];
      if (member != sym.member) {
        member = sym.member;
        next = m.first_span;
        maps.assign(m.num_bases, {});
        for (uint32_t s = 0; s < m.num_bases; ++s)
          if (t.bases[m.first_base + s].remap)
            detail::BuildRemapTable(t, m.first_base + s, &maps[s]);
      }
      const uint32_t end = m.first_span + m.num_spans;
      while (next < end && !t.spans[next].copy) ++next;
      if (next == end) return false;
      const Span& sp = t.spans[next++];
      const Base& base = t.bases[m.first_base + sp.slot];
      const Member& bm = t.members[base.member];
      const auto* src = t.modules[bm.module].data() + 20 + 4ull * sp.src;
      Copy copy{member, m.num_bases, sp.slot, base.member, sp.len, src,
                bm.ids.data(), bm.max_id, maps[sp.slot], sp.src, sp.ib, sp.ie};
      Patches patches;
      for (uint32_t j = 0; j < sp.num_patches; ++j) {
        const Patch& patch = t.patches[sp.first_patch + j];
        patches.offsets.push_back(patch.off);
        patches.values.push_back(patch.actual);
      }
      stream->Encode(rc, copy, patches);
    }
    rc.Flush();
    payloads.emplace_back();
    auto& payload = payloads.back();
    size_t n = cmd.size();
    while (n >= 128) {
      payload.push_back(static_cast<uint8_t>(n | 128));
      n >>= 7;
    }
    payload.push_back(static_cast<uint8_t>(n));
    payload.insert(payload.end(), cmd.begin(), cmd.end());
    payload.insert(payload.end(), start + b.varint_bytes + b.cmd_bytes,
                   start + b.payload_bytes);
  }
  pk::WriteContainer(pk::kVersionBulk, t.pack[6], views.data(), views.size(),
                     layout, t.s1, payloads, stored, out);
  (*out)[3] = 'J';
  return true;
}

// ---- Oracle -----------------------------------------------------------------------
bool InstCostsAvailable() {
#ifdef ARIXV_RESEARCH_INST_COST
  return true;
#else
  return false;
#endif
}

bool ComputeOracle(Trace* t, bool inst_costs, std::string* err) {
  Oracle& o = t->oracle;
  o.standalone_bytes.assign(t->modules.size(), 0);
  for (size_t i = 0; i < t->modules.size(); ++i) {
    const std::vector<uint8_t>& m = t->modules[i];
    size_t cap = arixv_encode_bound(m.size(), nullptr);
    std::vector<uint8_t> out(cap);
    if (arixv_encode(m.data(), m.size(), out.data(), &cap, nullptr) !=
        ARIXV_STATUS_OK) {
      *err = "arixv_encode failed";
      return false;
    }
    o.standalone_bytes[i] = cap;
  }
  o.have_standalone = true;
  if (!inst_costs) return true;
#ifdef ARIXV_RESEARCH_INST_COST
  o.module_inst_bits.assign(t->modules.size(), {});
  std::vector<uint8_t> payload;
  // An ARX2 stream is a short prefix and then the model payload.
  auto tail_equal = [](const uint8_t* blob, size_t n,
                       const std::vector<uint8_t>& pl) {
    return n >= pl.size() &&
           std::memcmp(blob + n - pl.size(), pl.data(), pl.size()) == 0;
  };
  o.module_streams = o.module_streams_matched = 0;
  for (size_t i = 0; i < t->modules.size(); ++i) {
    const Member& m = t->members[t->member_of_module[i]];
    if (m.inst_begin.empty()) continue;  // not structural
    payload.clear();
    if (!::arixv::research::EncodeModuleInstCosts(
            t->modules[i].data(), t->modules[i].size(), payload,
            o.module_inst_bits[i])) {
      *err = "EncodeModuleInstCosts needs ARIXV_STATS set";
      return false;
    }
    std::vector<uint8_t> blob(arixv_encode_bound(t->modules[i].size(), nullptr));
    size_t cap = blob.size();
    if (arixv_encode(t->modules[i].data(), t->modules[i].size(), blob.data(),
                     &cap, nullptr) == ARIXV_STATUS_OK) {
      ++o.module_streams;
      o.module_streams_matched += tail_equal(blob.data(), cap, payload);
    }
  }
  o.residual_inst_bits.assign(t->blocks.size(), {});
  o.residual_streams = o.residual_streams_matched = 0;
  for (size_t b = 0; b < t->blocks.size(); ++b) {
    const std::vector<uint32_t>& r = t->residuals[b];
    if (r.empty()) continue;
    std::vector<uint32_t> mod = {bulk::kSpirvMagic, 0, 0,
                                 t->blocks[b].residual_bound, 0};
    // The residual header copies words 1 and 2 of its first member.
    for (uint32_t mi = t->blocks[b].first_member;
         mi < t->blocks[b].first_member + t->blocks[b].num_members; ++mi) {
      const Member& m = t->members[mi];
      if (m.kind == Kind::kDelta && m.literal_words) {
        const uint8_t* w = t->modules[m.module].data();
        mod[1] = Load32(w + 4);
        mod[2] = Load32(w + 8);
        break;
      }
    }
    mod.insert(mod.end(), r.begin(), r.end());
    payload.clear();
    if (!::arixv::research::EncodeModuleInstCosts(
            reinterpret_cast<const uint8_t*>(mod.data()), mod.size() * 4,
            payload, o.residual_inst_bits[b])) {
      *err = "EncodeModuleInstCosts needs ARIXV_STATS set";
      return false;
    }
    const Block& blk = t->blocks[b];
    const uint8_t* blob =
        t->pack.data() + blk.payload_off + blk.varint_bytes + blk.cmd_bytes;
    ++o.residual_streams;
    o.residual_streams_matched +=
        tail_equal(blob, static_cast<size_t>(blk.residual_bytes), payload);
  }
  o.have_inst_costs = true;
  return true;
#else
  *err = "per-instruction costs need the ARIXV_RESEARCH_INST_COST build";
  return false;
#endif
}

// ---- Serialization ---------------------------------------------------------------------
namespace {
constexpr uint32_t kFileVersion = 1;
void Put64(std::vector<uint8_t>& o, uint64_t v) {
  for (int i = 0; i < 8; ++i) o.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void PutBytes(std::vector<uint8_t>& o, const void* p, size_t n) {
  Put64(o, n);
  const uint8_t* b = static_cast<const uint8_t*>(p);
  o.insert(o.end(), b, b + n);
}
void PutDoubles(std::vector<uint8_t>& o, const std::vector<double>& v) {
  Put64(o, v.size());
  for (double d : v) {
    uint64_t u;
    std::memcpy(&u, &d, 8);
    Put64(o, u);
  }
}
struct Reader {
  const uint8_t* p;
  size_t n, pos = 0;
  bool ok = true;
  uint64_t U64() {
    if (n - pos < 8) {
      ok = false;
      return 0;
    }
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= uint64_t{p[pos + i]} << (8 * i);
    pos += 8;
    return v;
  }
  const uint8_t* Bytes(uint64_t* len) {
    *len = U64();
    if (!ok || *len > n - pos) {
      ok = false;
      return nullptr;
    }
    const uint8_t* q = p + pos;
    pos += static_cast<size_t>(*len);
    return q;
  }
  std::vector<double> Doubles() {
    const uint64_t k = U64();
    std::vector<double> v;
    if (!ok || k > (n - pos) / 8) {
      ok = false;
      return v;
    }
    v.resize(static_cast<size_t>(k));
    for (double& d : v) {
      const uint64_t u = U64();
      std::memcpy(&d, &u, 8);
    }
    return v;
  }
};
}  // namespace

std::vector<uint8_t> Serialize(const Trace& t) {
  std::vector<uint8_t> o = {'A', 'R', 'X', 'T'};
  Put64(o, kFileVersion);
  PutBytes(o, t.meta.data(), t.meta.size());
  PutBytes(o, t.pack.data(), t.pack.size());
  const Oracle& r = t.oracle;
  Put64(o, r.have_standalone ? 1 : 0);
  if (r.have_standalone) {
    Put64(o, r.standalone_bytes.size());
    for (uint64_t v : r.standalone_bytes) Put64(o, v);
  }
  Put64(o, r.have_inst_costs ? 1 : 0);
  if (r.have_inst_costs) {
    Put64(o, r.module_inst_bits.size());
    for (const auto& v : r.module_inst_bits) PutDoubles(o, v);
    Put64(o, r.residual_inst_bits.size());
    for (const auto& v : r.residual_inst_bits) PutDoubles(o, v);
    Put64(o, r.residual_streams_matched);
    Put64(o, r.residual_streams);
    Put64(o, r.module_streams_matched);
    Put64(o, r.module_streams);
  }
  return o;
}

bool Deserialize(const uint8_t* data, size_t size, Trace* t,
                 std::string* err) {
  if (size < 12 || std::memcmp(data, "ARXT", 4) != 0) {
    *err = "not an .arxt trace";
    return false;
  }
  Reader r{data, size};
  r.pos = 4;
  if (r.U64() != kFileVersion) {
    *err = "unsupported trace version";
    return false;
  }
  uint64_t len = 0;
  const uint8_t* meta = r.Bytes(&len);
  std::string meta_s(meta ? reinterpret_cast<const char*>(meta) : "",
                     meta ? static_cast<size_t>(len) : 0);
  const uint8_t* pack = r.Bytes(&len);
  const uint64_t pack_len = len;
  Oracle o;
  if (r.ok && r.U64()) {
    o.have_standalone = true;
    const uint64_t k = r.U64();
    if (!r.ok || k > (size - r.pos) / 8) r.ok = false;
    for (uint64_t i = 0; r.ok && i < k; ++i) o.standalone_bytes.push_back(r.U64());
  }
  if (r.ok && r.U64()) {
    o.have_inst_costs = true;
    uint64_t k = r.U64();
    for (uint64_t i = 0; r.ok && i < k && i <= size; ++i) {
      o.module_inst_bits.push_back(r.Doubles());
    }
    k = r.U64();
    for (uint64_t i = 0; r.ok && i < k && i <= size; ++i) {
      o.residual_inst_bits.push_back(r.Doubles());
    }
    o.residual_streams_matched = static_cast<uint32_t>(r.U64());
    o.residual_streams = static_cast<uint32_t>(r.U64());
    o.module_streams_matched = static_cast<uint32_t>(r.U64());
    o.module_streams = static_cast<uint32_t>(r.U64());
  }
  if (!r.ok || !pack || r.pos != size) {
    *err = "truncated or malformed trace";
    return false;
  }
  t->meta = std::move(meta_s);
  t->oracle = Oracle{};
  if (!ParsePack(pack, static_cast<size_t>(pack_len), t, err)) return false;
  if ((o.have_standalone && o.standalone_bytes.size() != t->modules.size()) ||
      (o.have_inst_costs && (o.module_inst_bits.size() != t->modules.size() ||
                             o.residual_inst_bits.size() != t->blocks.size()))) {
    *err = "oracle does not match the pack";
    return false;
  }
  t->oracle = std::move(o);
  return true;
}

// ---- Reconciliation ------------------------------------------------------------------------
Reconciliation Reconcile(const Trace& t) {
  Reconciliation r;
  r.pack_bytes = t.pack.size();
  r.header_bytes = t.header_bytes;
  for (const Block& b : t.blocks) {
    if (b.stored) {
      r.stored_payload += b.payload_bytes;
      continue;
    }
    ++r.coded_blocks;
    r.varint += b.varint_bytes;
    r.cmd += b.cmd_bytes;
    r.residual += b.residual_bytes;
    r.arx2 += b.arx2_bytes;
    r.cmd_model_bits += b.cmd_model_bits;
    std::vector<uint8_t> out;
    {
      RangeEncoder rc(out);
      EncCoder enc(rc);
      Models md{};
      for (uint32_t s = b.first_symbol; s < b.first_symbol + b.num_symbols; ++s) {
        const Symbol& sym = t.symbols[s];
        enc.bits = 0;  // summed from zero, like the reader
        CodeField(enc, md, sym.field, sym.value);
        if (std::fabs(enc.bits - sym.bits) > 1e-9) {
          ++r.symbol_cost_mismatches;
        }
      }
      rc.Flush();
    }
    const uint8_t* cmd = t.pack.data() + b.payload_off + b.varint_bytes;
    if (out.size() == b.cmd_bytes &&
        (out.empty() || std::memcmp(out.data(), cmd, out.size()) == 0)) {
      ++r.cmd_streams_reencoded_equal;
    }
  }
  r.accounted = r.header_bytes + r.stored_payload + r.varint + r.cmd +
                r.residual + r.arx2;
  r.ok = r.accounted == r.pack_bytes &&
         r.cmd_streams_reencoded_equal == r.coded_blocks &&
         r.symbol_cost_mismatches == 0;
  return r;
}

void detail::BuildRemapTable(const Trace& t, uint32_t bi,
                             std::vector<uint32_t>* map) {
  const Base& b = t.bases[bi];
  map->resize(b.map_size);
  for (uint32_t x = 0; x < b.map_size; ++x) (*map)[x] = x;
  for (uint32_t r = b.first_run; r < b.first_run + b.num_runs; ++r) {
    const Run& run = t.runs[r];
    for (uint32_t x = run.start; x < run.start + run.count; ++x) {
      (*map)[x] = x + static_cast<uint32_t>(run.delta);
    }
  }
  for (uint32_t o = b.first_ov; o < b.first_ov + b.num_ovs; ++o) {
    (*map)[t.ovs[o].id] = t.ovs[o].target;
  }
}

// ---- Patch-value replay ------------------------------------------------------------------
// Only this function reads the trace on a predictor's behalf. It hands out
// value types built from decoder-available state, in decode order.
PatchScore ScorePatchValues(const Trace& t, PatchPredictor& p,
                            const PatchScoreOptions& opts) {
  const size_t max_candidates = opts.max_candidates;
  PatchScore sc;
  sc.predictor = p.Name();
  sc.hits.assign(max_candidates, 0);
  std::vector<uint32_t> cands(max_candidates + 8), kept, base_keys;
  std::vector<IdPair> pairs;
  bool offered = false, per_patch_equal = true;
  for (uint32_t bi = 0; bi < t.blocks.size(); ++bi) {
    const Block& blk = t.blocks[bi];
    if (blk.stored) continue;
    p.BeginBlock(bi);
    // Fresh models per block, like the command stream.
    Models md{};
    std::vector<Prob> rank(2 * max_candidates);
    CostCoder cc;
    double base_bits = 0;
    uint64_t block_patches = 0;
    for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members;
         ++mi) {
      const Member& m = t.members[mi];
      if (m.kind != Kind::kDelta) continue;
      base_keys.clear();
      for (uint32_t b = m.first_base; b < m.first_base + m.num_bases; ++b) {
        base_keys.push_back(t.bases[b].member);
      }
      p.BeginMember({bi, mi, m.num_bases, base_keys.data()});
      std::vector<uint32_t> pdelta(m.num_bases, 0);
      const uint32_t* body = reinterpret_cast<const uint32_t*>(
                                 t.modules[m.module].data()) + 5;
      for (uint32_t s = m.first_span; s < m.first_span + m.num_spans; ++s) {
        const Span& sp = t.spans[s];
        if (!sp.copy) continue;
        const Base& b = t.bases[m.first_base + sp.slot];
        const Member& bm = t.members[b.member];
        const uint32_t* bbody = reinterpret_cast<const uint32_t*>(
                                    t.modules[bm.module].data()) + 5;
        for (uint32_t pi = sp.first_patch; pi < sp.first_patch + sp.num_patches;
             ++pi) {
          const Patch& pt = t.patches[pi];
          ++sc.patches;
          ++block_patches;
          sc.id_patches += pt.at_id;
          base_bits += pt.value_bits;
          PatchContext c;
          c.block = bi;
          c.member = mi;
          c.base_member = b.member;
          c.span_in_member = s - m.first_span;
          c.patch_in_span = pi - sp.first_patch;
          c.slot = sp.slot;
          c.dst = sp.at + pt.off;
          c.base_value = pt.base_word;
          c.mapped = pt.mapped;
          c.pdelta = pdelta[sp.slot];
          c.at_id = pt.at_id;
          {
            const uint32_t sp_pos = sp.src + pt.off;
            const auto it = std::upper_bound(bm.inst_begin.begin(),
                                             bm.inst_begin.end(), sp_pos);
            const uint32_t ib =
                it == bm.inst_begin.begin() ? 0 : *(it - 1);
            c.opcode = static_cast<uint16_t>(bbody[ib] & 0xffffu);
            c.word_in_inst = static_cast<uint16_t>(sp_pos - ib);
          }
          const size_t n = p.Predict(c, cands.data(), max_candidates);
          kept.clear();
          for (size_t k = 0; k < n && kept.size() < max_candidates; ++k) {
            const uint32_t v = cands[k];
            if (v == pt.mapped) continue;
            if (std::find(kept.begin(), kept.end(), v) != kept.end()) continue;
            kept.push_back(v);
          }
          offered |= !kept.empty();
          CostCoder pc;  // this patch's bits, summed from zero
          bool hit = false;
          for (size_t k = 0; k < kept.size(); ++k) {
            const int bit = kept[k] == pt.actual ? 1 : 0;
            pc.Bit(rank[(pt.at_id ? max_candidates : 0) + k], bit);
            if (bit) {
              ++sc.hits[k];
              hit = true;
              break;
            }
          }
          if (!hit) {
            ++sc.escapes;
            const uint32_t delta = pt.actual - pt.mapped;
            const int same = delta == pdelta[sp.slot] ? 1 : 0;
            // Same order and models as the pack: the escape alone costs
            // the coded symbols' bits.
            CostCoder s1;
            s1.Bit(md.patch_same_delta, same);
            pc.bits += s1.bits;
            if (!same) {
              CostCoder s2;
              CodeFull(s2, md.patch_delta,
                       bulk::ZigZag(static_cast<int32_t>(delta)));
              pc.bits += s2.bits;
            }
          }
          cc.bits += pc.bits;
          if (pc.bits != pt.value_bits) per_patch_equal = false;
          pdelta[sp.slot] = pt.actual - pt.mapped;
          p.Learn(c, pt.actual);
        }
        // The finished span: its inherited ID positions, final values.
        pairs.clear();
        for (uint32_t i = sp.ib; i < sp.ie; ++i) {
          const uint32_t src = bm.ids[i];
          pairs.push_back({bbody[src], body[sp.at + (src - sp.src)]});
        }
        SpanObservation ob;
        ob.block = bi;
        ob.member = mi;
        ob.base_member = b.member;
        ob.span_in_member = s - m.first_span;
        ob.slot = sp.slot;
        ob.at = sp.at;
        ob.len = sp.len;
        ob.num_pairs = pairs.size();
        ob.pairs = pairs.data();
        p.ObserveSpan(ob);
      }
    }
    if (!block_patches) continue;
    ++sc.blocks_with_patches;
    sc.baseline_bits += base_bits;
    sc.replay_bits += cc.bits;
    if (opts.as_format_option) {
      sc.mode_signal_bits += 1;
      const double est_bits = blk.cmd_model_bits - base_bits + cc.bits + 1;
      const double est_bytes = static_cast<double>(blk.cmd_bytes) +
                               (est_bits - blk.cmd_model_bits) / 8;
      sc.framing_bytes +=
          static_cast<int64_t>(VarSize(static_cast<uint64_t>(
              est_bytes > 0 ? std::ceil(est_bytes) : 0))) -
          static_cast<int64_t>(VarSize(blk.cmd_bytes));
    }
  }
  sc.baseline_reproduced = !offered && per_patch_equal;
  sc.coding_saving_bytes = (sc.baseline_bits - sc.replay_bits) / 8;
  sc.net_bytes = sc.coding_saving_bytes - sc.mode_signal_bits / 8 -
                 static_cast<double>(sc.framing_bytes);
  return sc;
}

namespace {

class NullPredictor : public PatchPredictor {
 public:
  const char* Name() const override { return "null"; }
  size_t Predict(const PatchContext&, uint32_t*, size_t) override { return 0; }
};

class LearnedMapPredictor : public PatchPredictor {
 public:
  const char* Name() const override { return "learned-map"; }
  void BeginMember(const MemberStart&) override {
    map_.clear();
    have_last_ = false;
  }
  size_t Predict(const PatchContext& c, uint32_t* out, size_t max) override {
    size_t n = 0;
    auto add = [&](uint32_t v) {
      if (n < max) out[n++] = v;
    };
    if (c.at_id) {
      const auto it = map_.find(Key(c.base_member, c.base_value));
      if (it != map_.end()) add(it->second);
    }
    add(c.mapped + c.pdelta);
    if (have_last_) add(last_ + 1);
    return n;
  }
  void Learn(const PatchContext& c, uint32_t actual) override {
    if (c.at_id) map_[Key(c.base_member, c.base_value)] = actual;
    last_ = actual;
    have_last_ = true;
  }
  void ObserveSpan(const SpanObservation& ob) override {
    for (size_t i = 0; i < ob.num_pairs; ++i) {
      map_[Key(ob.base_member, ob.pairs[i].base_value)] = ob.pairs[i].final_value;
    }
  }

 private:
  static uint64_t Key(uint32_t member, uint32_t v) {
    return (uint64_t{member} << 32) | v;
  }
  std::unordered_map<uint64_t, uint32_t> map_;
  uint32_t last_ = 0;
  bool have_last_ = false;
};

}  // namespace

std::unique_ptr<PatchPredictor> MakeLearnedMapPredictor() {
  return std::make_unique<LearnedMapPredictor>();
}
std::unique_ptr<PatchPredictor> MakeNullPredictor() {
  return std::make_unique<NullPredictor>();
}

// ---- Experiments -----------------------------------------------------------------------------
namespace {

void Row(Report* r, const std::string& name, CostKind k, double v,
         const char* unit) {
  // Plain counts read from the pack are labelled as counts.
  if (k == CostKind::kActualBytes && std::strcmp(unit, "count") == 0) {
    k = CostKind::kCount;
  }
  r->rows.push_back({name, k, v, unit});
}

#include "arxp_remap_trade.inc"

void Accounting(const Trace& t, Report* out) {
  const Reconciliation rc = Reconcile(t);
  Row(out, "pack", CostKind::kActualBytes, static_cast<double>(rc.pack_bytes), "bytes");
  Row(out, "container_header", CostKind::kActualBytes, static_cast<double>(rc.header_bytes), "bytes");
  Row(out, "stored_payloads", CostKind::kActualBytes, static_cast<double>(rc.stored_payload), "bytes");
  Row(out, "cmd_length_varints", CostKind::kActualBytes, static_cast<double>(rc.varint), "bytes");
  Row(out, "cmd_streams", CostKind::kActualBytes, static_cast<double>(rc.cmd), "bytes");
  Row(out, "residual_streams", CostKind::kActualBytes, static_cast<double>(rc.residual), "bytes");
  Row(out, "arx2_member_streams", CostKind::kActualBytes, static_cast<double>(rc.arx2), "bytes");
  Row(out, "accounted", CostKind::kActualBytes, static_cast<double>(rc.accounted), "bytes");
  Row(out, "cmd_model", CostKind::kModelBits, rc.cmd_model_bits / 8, "bytes");
  Row(out, "cmd_flush_overhead", CostKind::kActualBytes,
      static_cast<double>(rc.cmd) - rc.cmd_model_bits / 8, "bytes");
  std::map<std::string, double> groups;
  for (const Block& b : t.blocks) {
    for (int f = 0; f < kNumFields; ++f) groups[kFields[f].group] += b.field_bits[f];
  }
  for (const auto& g : groups) {
    Row(out, "cmd_group." + g.first, CostKind::kModelBits, g.second / 8, "bytes");
  }
  uint64_t kinds[5] = {};
  for (const Member& m : t.members) ++kinds[static_cast<int>(m.kind)];
  for (int k = 0; k < 5; ++k) {
    Row(out, std::string("members.") + KindName(static_cast<Kind>(k)),
        CostKind::kActualBytes, static_cast<double>(kinds[k]), "count");
  }
  Row(out, "blocks.stage1", CostKind::kActualBytes, t.s1, "count");
  Row(out, "blocks.stage2", CostKind::kActualBytes, t.s2, "count");
  Row(out, "reconcile.coded_blocks", CostKind::kActualBytes, rc.coded_blocks, "count");
  Row(out, "reconcile.cmd_reencoded_equal", CostKind::kActualBytes,
      rc.cmd_streams_reencoded_equal, "count");
  Row(out, "reconcile.symbol_cost_mismatches", CostKind::kActualBytes,
      rc.symbol_cost_mismatches, "count");
  Row(out, "reconcile.ok", CostKind::kActualBytes, rc.ok ? 1 : 0, "count");
  if (t.oracle.have_standalone) {
    double s[5] = {};
    for (const Member& m : t.members) {
      s[static_cast<int>(m.kind)] +=
          static_cast<double>(t.oracle.standalone_bytes[m.module]);
    }
    for (int k = 1; k < 5; ++k) {
      Row(out, std::string("oracle.standalone_arx2.") +
                   KindName(static_cast<Kind>(k)),
          CostKind::kOracle, s[k], "bytes");
    }
  }
  out->notes.push_back(
      "pack = container_header + stored_payloads + cmd_length_varints + "
      "cmd_streams + residual_streams + arx2_member_streams");
  out->notes.push_back(
      "cmd_model is the sum of exact symbol costs; cmd_flush_overhead is the "
      "range coder's flush and rounding per block");
}

void Fields(const Trace& t, Report* out) {
  std::vector<std::map<uint32_t, uint64_t>> hist(kNumFields);
  std::vector<double> bits(kNumFields, 0);
  for (const Symbol& s : t.symbols) {
    ++hist[s.field][s.value];
    bits[s.field] += s.bits;
  }
  double total_model = 0, total_static = 0;
  for (int f = 0; f < kNumFields; ++f) {
    uint64_t n = 0;
    for (const auto& kv : hist[f]) n += kv.second;
    if (!n) continue;
    double h = 0;
    for (const auto& kv : hist[f]) {
      h += static_cast<double>(kv.second) *
           -std::log2(static_cast<double>(kv.second) / static_cast<double>(n));
    }
    const std::string name = kFields[f].name;
    Row(out, name + ".count", CostKind::kActualBytes, static_cast<double>(n), "count");
    Row(out, name + ".model", CostKind::kModelBits, bits[f] / 8, "bytes");
    Row(out, name + ".static_order0", CostKind::kOracle, h / 8, "bytes");
    total_model += bits[f];
    total_static += h;
  }
  Row(out, "total.model", CostKind::kModelBits, total_model / 8, "bytes");
  Row(out, "total.static_order0", CostKind::kOracle, total_static / 8, "bytes");
  out->notes.push_back(
      "static_order0: empirical entropy of each field's values over the whole "
      "pack; it ignores the cost of sending the distribution and is not a "
      "bound for context models (oracle)");
}

void PatchExperiment(const Trace& t, PatchPredictor& p, bool format_option,
                     Report* out) {
  PatchScoreOptions opts;
  opts.as_format_option = format_option;
  const PatchScore s = ScorePatchValues(t, p, opts);
  Row(out, "patches", CostKind::kActualBytes, static_cast<double>(s.patches), "count");
  Row(out, "patches_at_id", CostKind::kActualBytes, static_cast<double>(s.id_patches), "count");
  for (size_t k = 0; k < s.hits.size(); ++k) {
    Row(out, "hits.rank" + std::to_string(k), CostKind::kEstimate,
        static_cast<double>(s.hits[k]), "count");
  }
  Row(out, "escapes", CostKind::kEstimate, static_cast<double>(s.escapes), "count");
  Row(out, "baseline_patch_values", CostKind::kModelBits, s.baseline_bits / 8, "bytes");
  Row(out, "replayed_patch_values", CostKind::kEstimate, s.replay_bits / 8, "bytes");
  Row(out, "coding_saving", CostKind::kEstimate, s.coding_saving_bytes, "bytes");
  if (!format_option) {
    Row(out, "baseline_reproduced", CostKind::kCount,
        s.baseline_reproduced ? 1 : 0, "count");
    out->notes.push_back(
        "baseline reconciliation: replays the pack's own patch-value coding; "
        "baseline_reproduced is 1 when every patch's replayed cost equals "
        "its coded cost exactly and no candidate was offered. No "
        "format change is proposed, so no signalling or framing applies");
    return;
  }
  Row(out, "hypothetical.mode_signal", CostKind::kEstimate,
      s.mode_signal_bits / 8, "bytes");
  Row(out, "hypothetical.framing_change", CostKind::kEstimate,
      static_cast<double>(s.framing_bytes), "bytes");
  Row(out, "net_saving_if_adopted", CostKind::kEstimate, s.net_bytes, "bytes");
  out->notes.push_back(
      "replaces fields patch_same_delta and patch_delta; patch positions and "
      "everything else are unchanged");
  out->notes.push_back(
      "hypothetical: costs of adopting this coding as a format option, one "
      "mode bit per coded block with patches and the change in "
      "command-length varints from the estimated stream sizes; "
      "net_saving_if_adopted = coding_saving - mode_signal - framing_change");
}

void IdSites(const Trace& t, Report* out) {
  uint64_t sites = 0, patched = 0, remapped = 0, changed = 0;
  std::map<uint32_t, std::pair<uint64_t, uint64_t>> by_word;  // word -> sites, patched
  ForEachIdSite(t, [&](const IdSite& s, uint32_t actual, uint32_t patch) {
    ++sites;
    patched += patch != kNone;
    remapped += s.mapped != s.base_value;
    changed += actual != s.base_value;
    auto& e = by_word[std::min<uint32_t>(s.word_in_inst, 4)];
    ++e.first;
    e.second += patch != kNone;
  });
  uint64_t non_id = 0, target_id = 0;
  for (const Patch& p : t.patches) {
    non_id += !p.at_id;
    target_id += p.target_id;
  }
  Row(out, "inherited_id_sites", CostKind::kActualBytes, static_cast<double>(sites), "count");
  Row(out, "sites_patched", CostKind::kActualBytes, static_cast<double>(patched), "count");
  Row(out, "sites_remapped", CostKind::kActualBytes, static_cast<double>(remapped), "count");
  Row(out, "sites_value_changed", CostKind::kActualBytes, static_cast<double>(changed), "count");
  Row(out, "patches_not_at_id", CostKind::kActualBytes, static_cast<double>(non_id), "count");
  Row(out, "patches_at_target_id", CostKind::kActualBytes,
      static_cast<double>(target_id), "count");
  for (const auto& kv : by_word) {
    const std::string w = kv.first >= 4 ? "4+" : std::to_string(kv.first);
    Row(out, "word" + w + ".sites", CostKind::kActualBytes,
        static_cast<double>(kv.second.first), "count");
    Row(out, "word" + w + ".patched", CostKind::kActualBytes,
        static_cast<double>(kv.second.second), "count");
  }
  out->notes.push_back(
      "patches_at_target_id: the patched word is an ID operand in the full "
      "scan of the decoded member; patches at base ID positions are what a "
      "decoder can classify before the value");
  out->notes.push_back(
      "word N: operand word index within the base instruction (1 is usually "
      "the result type or result ID)");
}

void ResidualContext(const Trace& t, Report* out) {
  const Oracle& o = t.oracle;
  if (!o.have_inst_costs) {
    out->notes.push_back(
        "needs oracle per-instruction costs: capture with --oracle=inst in "
        "the research build");
    return;
  }
  double residual_actual = 0, residual_insts = 0, in_context = 0;
  uint64_t literal_insts = 0;
  for (uint32_t bi = 0; bi < t.blocks.size(); ++bi) {
    const Block& b = t.blocks[bi];
    if (b.stored || b.residual_words == 0) continue;
    residual_actual += static_cast<double>(b.residual_bytes);
    const std::vector<double>& rb = o.residual_inst_bits[bi];
    if (rb.size() >= 2) residual_insts += rb.back() - rb[1];
    for (uint32_t mi = b.first_member; mi < b.first_member + b.num_members; ++mi) {
      const Member& m = t.members[mi];
      if (m.kind != Kind::kDelta) continue;
      const std::vector<double>& mb = o.module_inst_bits[m.module];
      for (uint32_t s = m.first_span; s < m.first_span + m.num_spans; ++s) {
        const Span& sp = t.spans[s];
        if (sp.copy) continue;
        const auto first = std::lower_bound(m.inst_begin.begin(),
                                            m.inst_begin.end(), sp.at);
        const auto last = std::lower_bound(first, m.inst_begin.end(),
                                           sp.at + sp.len);
        const size_t i0 = static_cast<size_t>(first - m.inst_begin.begin());
        const size_t i1 = static_cast<size_t>(last - m.inst_begin.begin());
        literal_insts += i1 - i0;
        if (mb.size() >= i1 + 2) in_context += mb[i1 + 1] - mb[i0 + 1];
      }
    }
  }
  Row(out, "literal_instructions", CostKind::kActualBytes,
      static_cast<double>(literal_insts), "count");
  Row(out, "residual_streams", CostKind::kActualBytes, residual_actual, "bytes");
  // Model bits of the coded streams only if every stream reproduced.
  const CostKind rk = o.residual_streams_matched == o.residual_streams
                          ? CostKind::kModelBits
                          : CostKind::kEstimate;
  Row(out, "residual_streams_reproduced", CostKind::kCount,
      o.residual_streams_matched, "count");
  Row(out, "residual_streams_coded", CostKind::kCount, o.residual_streams,
      "count");
  Row(out, "residual_instructions", rk, residual_insts / 8, "bytes");
  Row(out, "residual_framing", CostKind::kActualBytes,
      residual_actual - residual_insts / 8, "bytes");
  Row(out, "same_instructions_in_own_module", CostKind::kOracle, in_context / 8, "bytes");
  Row(out, "difference", CostKind::kOracle, (residual_insts - in_context) / 8,
      "bytes");
  out->notes.push_back(
      "same_instructions_in_own_module: the literal instructions' cost inside "
      "a standalone ARX2 encode of their module; that context includes the "
      "copied instructions before them, which a decoder has, but its model "
      "state also trained on them, which no v2 decoder does (oracle)");
  out->notes.push_back(
      "residual_framing: header, bound and flush of the residual streams, "
      "kept by any residual coding");
}

}  // namespace

bool RefitOverrides(const Trace& t, Trace* refitted) {
  Report report;
  return trade::Run(t, &report, refitted);
}

std::vector<std::string> ExperimentNames() {
  return {"accounting", "fields", "patch-null", "patch-learned", "id-sites",
          "residual-context"};
}

bool RunExperiment(const Trace& t, const std::string& name, Report* out) {
  *out = Report{};
  out->experiment = name;
  if (name == "accounting") {
    Accounting(t, out);
  } else if (name == "fields") {
    Fields(t, out);
  } else if (name == "patch-null") {
    auto p = MakeNullPredictor();
    PatchExperiment(t, *p, /*format_option=*/false, out);
  } else if (name == "patch-learned") {
    auto p = MakeLearnedMapPredictor();
    PatchExperiment(t, *p, /*format_option=*/true, out);
  } else if (name == "id-sites") {
    IdSites(t, out);
  } else if (name == "remap-trade") {
    return trade::Run(t, out);
  } else if (name == "residual-context") {
    ResidualContext(t, out);
  } else {
    return false;
  }
  return true;
}

namespace {
std::string Num(double v) {
  char buf[64];
  if (v == std::floor(v) && std::fabs(v) < 1e15) {
    std::snprintf(buf, sizeof buf, "%.0f", v);
  } else {
    std::snprintf(buf, sizeof buf, "%.3f", v);
  }
  return buf;
}
std::string JsonEscape(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '"' || c == '\\') o += '\\';
    if (static_cast<unsigned char>(c) < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof buf, "\\u%04x", c);
      o += buf;
      continue;
    }
    o += c;
  }
  return o;
}
}  // namespace

std::string ReportText(const Report& r, uint64_t pack_bytes) {
  std::string o = "== " + r.experiment + " ==\n";
  char buf[256];
  for (const ReportRow& row : r.rows) {
    std::string pct;
    if (row.unit == "bytes" && pack_bytes) {
      char p[32];
      std::snprintf(p, sizeof p, "%8.3f%%",
                    100.0 * row.value / static_cast<double>(pack_bytes));
      pct = p;
    }
    std::snprintf(buf, sizeof buf, "  %-44s %-8s %14s %-5s %s\n",
                  row.name.c_str(), CostKindName(row.kind),
                  Num(row.value).c_str(), row.unit.c_str(), pct.c_str());
    o += buf;
  }
  for (const std::string& n : r.notes) o += "  note: " + n + "\n";
  return o;
}

std::string ReportJson(const Report& r, uint64_t pack_bytes) {
  std::string o = "{\"experiment\":\"" + JsonEscape(r.experiment) +
                  "\",\"pack_bytes\":" + std::to_string(pack_bytes) +
                  ",\"rows\":[";
  for (size_t i = 0; i < r.rows.size(); ++i) {
    const ReportRow& row = r.rows[i];
    if (i) o += ",";
    o += "{\"name\":\"" + JsonEscape(row.name) + "\",\"kind\":\"" +
         CostKindName(row.kind) + "\",\"value\":" + Num(row.value) +
         ",\"unit\":\"" + row.unit + "\"}";
  }
  o += "],\"notes\":[";
  for (size_t i = 0; i < r.notes.size(); ++i) {
    if (i) o += ",";
    o += "\"" + JsonEscape(r.notes[i]) + "\"";
  }
  return o + "]}";
}

std::string RecordsJsonl(const Trace& t) {
  std::string o;
  char buf[512];
  std::snprintf(buf, sizeof buf,
                "{\"type\":\"pack\",\"bytes\":%zu,\"header_bytes\":%llu,"
                "\"modules\":%zu,\"stage1_blocks\":%u,\"stage2_blocks\":%u}\n",
                t.pack.size(), static_cast<unsigned long long>(t.header_bytes),
                t.modules.size(), t.s1, t.s2);
  o += buf;
  for (const Block& b : t.blocks) {
    std::snprintf(
        buf, sizeof buf,
        "{\"type\":\"block\",\"block\":%u,\"stage\":%u,\"stored\":%s,"
        "\"members\":%u,\"shared\":%u,\"raw_bytes\":%llu,\"payload_bytes\":%llu,"
        "\"varint_bytes\":%u,\"cmd_bytes\":%llu,\"cmd_model_bits\":%.3f,"
        "\"residual_bytes\":%llu,\"residual_words\":%u,\"arx2_bytes\":%llu}\n",
        b.index, b.stage, b.stored ? "true" : "false", b.num_members, b.ns,
        static_cast<unsigned long long>(b.raw_bytes),
        static_cast<unsigned long long>(b.payload_bytes), b.varint_bytes,
        static_cast<unsigned long long>(b.cmd_bytes), b.cmd_model_bits,
        static_cast<unsigned long long>(b.residual_bytes), b.residual_words,
        static_cast<unsigned long long>(b.arx2_bytes));
    o += buf;
  }
  for (uint32_t mi = 0; mi < t.members.size(); ++mi) {
    const Member& m = t.members[mi];
    std::string extra;
    if (t.oracle.have_standalone) {
      extra = ",\"oracle_standalone_bytes\":" +
              std::to_string(t.oracle.standalone_bytes[m.module]);
    }
    std::snprintf(
        buf, sizeof buf,
        "{\"type\":\"member\",\"member\":%u,\"module\":%u,\"block\":%u,"
        "\"pos\":%u,\"g\":%u,\"size\":%llu,\"kind\":\"%s\",\"dup_of\":%d,"
        "\"arx2_bytes\":%u,\"cmd_model_bits\":%.3f,\"bases\":%u,\"spans\":%u,"
        "\"copied_words\":%llu,\"literal_words\":%llu,\"patches\":%llu,"
        "\"same_hdr\":%s,\"bound_delta\":%d,\"ids\":%zu,\"max_id\":%u",
        mi, m.module, m.block, m.pos, m.g,
        static_cast<unsigned long long>(m.size), KindName(m.kind),
        m.dup_member == kNone ? -1 : static_cast<int>(m.dup_member),
        m.arx2_bytes, m.cmd_bits, m.num_bases, m.num_spans,
        static_cast<unsigned long long>(m.copied_words),
        static_cast<unsigned long long>(m.literal_words),
        static_cast<unsigned long long>(m.patches),
        m.same_hdr ? "true" : "false", m.bound_delta, m.ids.size(), m.max_id);
    o += buf;
    o += extra + "}\n";
    for (uint32_t b = m.first_base; b < m.first_base + m.num_bases; ++b) {
      const Base& base = t.bases[b];
      std::snprintf(buf, sizeof buf,
                    "{\"type\":\"base\",\"member\":%u,\"slot\":%u,"
                    "\"base_member\":%u,\"g\":%u,\"shared\":%s,\"remap\":%s,"
                    "\"map_size\":%u,\"runs\":%u,\"overrides\":%u,"
                    "\"remap_bits\":%.3f}\n",
                    mi, b - m.first_base, base.member, base.g,
                    base.shared ? "true" : "false",
                    base.remap ? "true" : "false", base.map_size,
                    base.num_runs, base.num_ovs, base.remap_bits);
      o += buf;
    }
    for (uint32_t s = m.first_span; s < m.first_span + m.num_spans; ++s) {
      const Span& sp = t.spans[s];
      std::snprintf(buf, sizeof buf,
                    "{\"type\":\"span\",\"member\":%u,\"span\":%u,\"copy\":%s,"
                    "\"slot\":%u,\"src\":%u,\"at\":%u,\"len\":%u,"
                    "\"src_expected\":%s,\"res_off\":%u,\"patches\":%u,"
                    "\"ids_inherited\":%u,\"bits\":%.3f}\n",
                    mi, s, sp.copy ? "true" : "false", sp.slot, sp.src, sp.at,
                    sp.len, sp.src_expected ? "true" : "false", sp.res_off,
                    sp.num_patches, sp.ie - sp.ib, sp.bits);
      o += buf;
      for (uint32_t p = sp.first_patch; p < sp.first_patch + sp.num_patches;
           ++p) {
        const Patch& pt = t.patches[p];
        std::snprintf(buf, sizeof buf,
                      "{\"type\":\"patch\",\"member\":%u,\"span\":%u,"
                      "\"off\":%u,\"dst\":%u,\"base_word\":%u,\"mapped\":%u,"
                      "\"actual\":%u,\"delta\":%d,\"same_delta\":%s,"
                      "\"at_id\":%s,\"target_id\":%s,\"pos_bits\":%.3f,\"value_bits\":%.3f}\n",
                      mi, s, pt.off, sp.at + pt.off, pt.base_word, pt.mapped,
                      pt.actual, static_cast<int32_t>(pt.delta),
                      pt.same_delta ? "true" : "false",
                      pt.at_id ? "true" : "false",
                      pt.target_id ? "true" : "false", pt.pos_bits,
                      pt.value_bits);
        o += buf;
      }
    }
  }
  return o;
}

}  // namespace arixv_trace

#ifdef ARIXV_JOINT_BENCH
#include "arxp_live_bake.inc"
#endif
