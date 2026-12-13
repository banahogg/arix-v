// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: see arxp_patch_pos.h and
// docs/development/arxp-patch-positions.md.

#include "arxp_patch_pos.h"
#include "arxp_joint.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "pack_bulk.h"
#include "range_coder.h"

namespace arixv_trace {
namespace pos {

namespace bulk = ::arixv::pack::bulk;
using ::arixv::Prob;
using ::arixv::RangeDecoder;
using ::arixv::RangeEncoder;
using bulk::GammaModel;

// ---- Roles ----------------------------------------------------------------------
// Opcode class (8) x operand word (1, 2, 3, 4+).
uint8_t detail::RoleOf(uint32_t op, uint32_t word) {
  uint32_t cls;
  if (op == 3 || (op >= 5 && op <= 8) || op == 15 || op == 16 || op == 71 ||
      op == 72 || op == 332 || op == 333) {
    cls = 0;  // debug, annotation, entry points
  } else if (op >= 19 && op <= 39) {
    cls = 1;  // types
  } else if (op >= 41 && op <= 52) {
    cls = 2;  // constants
  } else if (op == 59 || (op >= 61 && op <= 68)) {
    cls = 3;  // variables, loads, stores, access chains
  } else if (op >= 54 && op <= 57) {
    cls = 4;  // functions and calls
  } else if (op >= 245 && op <= 255) {
    cls = 5;  // control flow, phi
  } else if (op == 12 || (op >= 79 && op <= 83)) {
    cls = 6;  // extended instructions, composites
  } else {
    cls = 7;
  }
  const uint32_t w = word == 0 ? 0 : std::min<uint32_t>(word, 4) - 1;
  return static_cast<uint8_t>(cls * 4 + w);
}

// ---- Scheme specs ------------------------------------------------------------------
bool ParseScheme(const std::string& spec, Scheme* out, std::string* err) {
  Scheme s;
  s.spec = spec;
  std::string head = spec, ctx;
  const size_t colon = spec.find(':');
  if (colon != std::string::npos) {
    head = spec.substr(0, colon);
    ctx = spec.substr(colon + 1);
  }
  auto strip = [&](const char* suffix, bool* flag) {
    const size_t at = head.find(suffix);
    if (at != std::string::npos) {
      *flag = true;
      head.erase(at, std::string(suffix).size());
    }
  };
  strip("+has", &s.ctx_has);
  strip("/k", &s.count_first);
  strip("/3", &s.split);
  if (head == "base") {
    s.kind = Scheme::kBaseline;
  } else if (head == "idskip") {
    s.kind = Scheme::kIdSkip;
  } else if (head == "flags") {
    s.kind = Scheme::kFlags;
  } else if (head == "hybrid") {
    s.kind = Scheme::kHybrid;
  } else if (head == "oracle-id") {
    s.kind = Scheme::kOracleId;
  } else {
    *err = "unknown scheme kind in '" + spec + "'";
    return false;
  }
  if (s.count_first && s.kind != Scheme::kFlags) {
    *err = "/k applies to flags only: '" + spec + "'";
    return false;
  }
  size_t at = 0;
  while (at < ctx.size()) {
    size_t end = ctx.find(',', at);
    if (end == std::string::npos) end = ctx.size();
    const std::string c = ctx.substr(at, end - at);
    if (c == "hm") s.ctx |= kHistMember;
    else if (c == "hb") s.ctx |= kHistBlock;
    else if (c == "role") s.ctx |= kRole;
    else if (c == "prev") s.ctx |= kPrev;
    else if (c == "remap") s.ctx |= kRemapped;
    else if (c == "gap") s.ctx |= kGap;
    else if (c == "tgt") s.ctx |= kTarget;
    else if (!c.empty()) {
      *err = "unknown context '" + c + "' in '" + spec + "'";
      return false;
    }
    at = end + 1;
  }
  if (s.split && s.kind != Scheme::kHybrid) {
    *err = "/3 applies to hybrid only: '" + spec + "'";
    return false;
  }
  if (s.ctx && (s.kind == Scheme::kBaseline || s.kind == Scheme::kIdSkip ||
                s.kind == Scheme::kOracleId)) {
    *err = "contexts apply to flags and hybrid only: '" + spec + "'";
    return false;
  }
  *out = s;
  return true;
}

bool NeedsFraming(const Scheme& s) { return (s.ctx & kRole) != 0; }
bool Decodable(const Scheme& s) { return s.kind != Scheme::kOracleId; }

namespace {

// ---- Coders ------------------------------------------------------------------------
// Costs are -log2 of the probability of the coded bit before the update,
// exactly as in arxp_trace.cpp, so a replay of the pack's own coding
// repeats the pack's symbol costs bit for bit.
inline double BitCost(uint32_t v0, int bit) {
  const double scale = static_cast<double>(::arixv::kProbScale);
  double p0 = static_cast<double>(v0) / scale;
  if (p0 <= 0) p0 = 0.5 / scale;
  if (p0 >= 1) p0 = 1 - 0.5 / scale;
  return -std::log2(bit ? 1 - p0 : p0);
}

struct CostC {
  static constexpr bool kEncoding = true;
  double bits = 0;
  uint64_t decisions = 0;
  int Bit(Prob& p, int b) {
    bits += BitCost(p.value(), b);
    p.Update(b);
    ++decisions;
    return b;
  }
  int Direct(int b) {
    bits += 1;
    ++decisions;
    return b;
  }
};

struct EncC {
  static constexpr bool kEncoding = true;
  RangeEncoder& rc;
  double bits = 0;
  uint64_t decisions = 0;
  explicit EncC(RangeEncoder& r) : rc(r) {}
  int Bit(Prob& p, int b) {
    bits += BitCost(p.value(), b);
    rc.EncodeBit(p, b);
    ++decisions;
    return b;
  }
  int Direct(int b) {
    bits += 1;
    ++decisions;
    rc.EncodeBitDirect(b);
    return b;
  }
};

struct DecC {
  static constexpr bool kEncoding = false;
  RangeDecoder& rc;
  double bits = 0;
  uint64_t decisions = 0;
  explicit DecC(RangeDecoder& r) : rc(r) {}
  int Bit(Prob& p, int) {
    const uint32_t v = p.value();
    const int b = rc.DecodeBit(p);
#ifndef ARIXV_JOINT_BENCH
    bits += BitCost(v, b);
#else
    (void)v;
#endif
    ++decisions;
    return b;
  }
  int Direct(int) {
    bits += 1;
    ++decisions;
    return rc.DecodeBitDirect();
  }
};

template <class C>
uint32_t Gamma(C& c, GammaModel& g, uint32_t v) {
  const uint32_t n = C::kEncoding ? bulk::BitWidth(v) : 0;
  uint32_t len = 1;
  while (len < 32) {
    if (!c.Bit(g.len[len], n > len ? 1 : 0)) break;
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
uint32_t U32(C& c, GammaModel& g, uint32_t v) {
  return Gamma(c, g, v + 1u) - 1u;
}

constexpr uint32_t kRoles = 32;
constexpr uint32_t kHasBuckets = 6;
constexpr uint32_t kTgtWords = (bulk::kMaxMapId + 63) / 64;

uint32_t SiteBucket(size_t n) {
  return n == 0 ? 0 : n == 1 ? 1 : n < 4 ? 2 : n < 8 ? 3 : n < 16 ? 4 : 5;
}

// The coder of one block's patch positions. One instance per block (the
// command models are fresh per block); all its state comes from the
// SpanInputs it is given and from the positions and values of spans it has
// already coded.
class PosCoder {
 public:
  explicit PosCoder(const Scheme& s) : s_(s) {
    radix_ = 1;
    if (s_.ctx & kHistMember) radix_ *= 3;
    if (s_.ctx & kHistBlock) radix_ *= 3;
    if (s_.ctx & kRole) radix_ *= kRoles;
    if (s_.ctx & kPrev) radix_ *= 3;
    if (s_.ctx & kRemapped) radix_ *= 2;
    if (s_.ctx & kGap) radix_ *= 3;
    if (s_.ctx & kTarget) radix_ *= 2;
    flag_.resize(radix_);
    flag_counts_.assign(2 * size_t{radix_}, 0);
  }

  // Codes (encoding) or decodes into *offs the span's ascending patch
  // offsets.
  template <class C>
  void Span(C& c, const SpanInput& in, std::vector<uint32_t>* offs);
  // Reveals the span's final patched words (the decoder has decoded the
  // values by now) and updates history.
  void EndSpan(const SpanInput& in, const std::vector<uint32_t>& offs,
               const std::vector<uint32_t>& vals);

  // Baseline: has_patches, num_patches, patch_skip, each summed per symbol
  // from zero in stream order (as the trace reader sums field_bits).
  double field_bits[3] = {0, 0, 0};
  double total_bits = 0;
  double flag_bits = 0;  // adaptive cost of site flags
  std::vector<uint64_t> flag_counts_;
  uint64_t site_visits = 0, site_visits_no_remap = 0, history_updates = 0;
  uint64_t member_state_peak = 0, block_state_bytes = 0;

 private:
  bool History() const {
    return (s_.ctx & (kHistMember | kHistBlock)) || s_.kind == Scheme::kHybrid ||
           s_.ctx_has;
  }
  // History state of a site before this span: 0 unseen, 1 unpatched last
  // time, 2 patched last time.
  uint8_t Hm(const Site& st) const {
    const std::vector<uint8_t>& h = hm_[slot_];
    return st.base_value < h.size() ? h[st.base_value] : 0;
  }
  uint8_t Hb(const Site& st) const {
    return st.base_value < hb_cur_->size() ? (*hb_cur_)[st.base_value] : 0;
  }
  // The history class used for hot sites and the has_patches context:
  // member history (also when no history context is named), and block
  // history with hb; the larger state wins.
  uint8_t HistState(const Site& st) const {
    const bool use_m = (s_.ctx & kHistMember) ||
                       !(s_.ctx & (kHistMember | kHistBlock));
    const bool use_b = (s_.ctx & kHistBlock) != 0;
    return std::max<uint8_t>(use_m ? Hm(st) : 0, use_b ? Hb(st) : 0);
  }
  bool Hot(const Site& st) const { return HistState(st) == 2; }
  uint32_t FlagCtx(const Site& st, int prev) const {
    uint32_t x = 0;
    if (s_.ctx & kHistMember) x = x * 3 + Hm(st);
    if (s_.ctx & kHistBlock) x = x * 3 + Hb(st);
    if (s_.ctx & kRole) x = x * kRoles + st.role;
    if (s_.ctx & kPrev) x = x * 3 + static_cast<uint32_t>(prev + 1);
    if (s_.ctx & kRemapped) x = x * 2 + (st.mapped != st.base_value ? 1u : 0u);
    if (s_.ctx & kGap) x = x * 3 + st.gap;
    if (s_.ctx & kTarget) {
      const bool hit = st.mapped < bulk::kMaxMapId &&
                       ((tgt_[st.mapped >> 6] >> (st.mapped & 63)) & 1u);
      x = x * 2 + (hit ? 1u : 0u);
    }
    return x;
  }
  template <class C>
  int Flag(C& c, uint32_t ctx, int bit) {
    const double before = c.bits;
    const int b = c.Bit(flag_[ctx], bit);
    flag_bits += c.bits - before;
    ++flag_counts_[2 * size_t{ctx} + static_cast<size_t>(b)];
    return b;
  }
  // One symbol, its cost summed from zero, added to `acc`.
  template <class C, class G>
  uint32_t Sym(C& c, double* acc, G&& code) {
    const double total = c.bits;
    c.bits = 0;
    const uint32_t v = code();
    const double s = c.bits;
    c.bits = total + s;
    *acc += s;
    return v;
  }
  void BeginMember(const SpanInput& in) {
    member_ = in.member;
    hm_.assign(in.num_slots, {});
    uint64_t bytes = 0;
    if (s_.ctx & kTarget) {
      tgt_.assign(kTgtWords, 0);
      bytes += kTgtWords * 8;
    }
    member_state_bytes_ = bytes;
  }
  void Prepare(const SpanInput& in) {
    if (in.member != member_) BeginMember(in);
    slot_ = in.slot;
    if (History()) {
      std::vector<uint8_t>& h = hm_[slot_];
      if (h.empty()) {
        h.assign(size_t{in.base_max_id} + 1, 0);
        member_state_bytes_ += h.size();
      }
    }
    if (s_.ctx & kHistBlock) {
      std::vector<uint8_t>& hb = hb_[in.base_member];
      if (hb.empty()) {
        hb.assign(size_t{in.base_max_id} + 1, 0);
        block_state_bytes += hb.size();
      }
      hb_cur_ = &hb;
    }
    member_state_peak = std::max(member_state_peak, member_state_bytes_);
  }

  const Scheme s_;
  uint32_t radix_ = 1;
  // Models: fresh per block.
  Prob has_;
  Prob has_ctx_[kHasBuckets * 2];
  GammaModel num_, skip_;              // baseline
  GammaModel nid_, nnon_, nnon1_;      // counts
  GammaModel idskip_, nonskip_;        // skips
  GammaModel cold_[4], cold_skip_[4];  // hybrid cold classes
  std::vector<Prob> flag_;
  // History.
  uint32_t member_ = kNone, slot_ = 0;
  std::vector<std::vector<uint8_t>> hm_;
  std::unordered_map<uint32_t, std::vector<uint8_t>> hb_;
  std::vector<uint8_t>* hb_cur_ = nullptr;
  std::vector<uint64_t> tgt_;
  uint64_t member_state_bytes_ = 0;
  // Scratch.
  std::vector<uint8_t> patched_;
  // Retain capacity between spans, never the logical contents.
  std::vector<uint32_t> ids_, non_idx_, cold_sites_[4], cold_idx_[4];
};

// Codes ascending indices as γ0 skips (the index itself first, then the
// gap minus one).
template <class C>
void SkipList(C& c, GammaModel& g, std::vector<uint32_t>* idx, uint32_t n) {
  uint32_t prev = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t want = C::kEncoding ? (*idx)[i] - (i ? prev + 1 : 0) : 0;
    const uint32_t skip = U32(c, g, want);
    const uint32_t v = i == 0 ? skip : prev + 1 + skip;
    if (!C::kEncoding) idx->push_back(v);
    prev = v;
  }
}

template <class C>
void PosCoder::Span(C& c, const SpanInput& in, std::vector<uint32_t>* offs) {
  Prepare(in);
  const size_t ns = in.sites.size();
  const uint32_t non_words = in.len - static_cast<uint32_t>(ns);
  // Encoder side: which sites are patched, and the other patches as
  // indices over the span's non-site words.
  std::vector<uint32_t> id_idx;
  auto& non_idx = non_idx_;
  non_idx.clear();
  if (C::kEncoding) {
    size_t k = 0;
    for (uint32_t off : *offs) {
      while (k < ns && in.sites[k].rel < off) ++k;
      if (k < ns && in.sites[k].rel == off) {
        id_idx.push_back(static_cast<uint32_t>(k));
      } else {
        non_idx.push_back(off - static_cast<uint32_t>(k));
      }
    }
  }
  const uint32_t np = C::kEncoding ? static_cast<uint32_t>(offs->size()) : 0;

  // has_patches.
  int has;
  if (s_.kind == Scheme::kBaseline && !s_.ctx_has) {
    has = static_cast<int>(
        Sym(c, &field_bits[0], [&] { return uint32_t(c.Bit(has_, np > 0)); }));
  } else if (s_.ctx_has) {
    bool hot = false;
    for (size_t i = 0; i < ns && !hot; ++i) hot = Hot(in.sites[i]);
    site_visits += ns;
    if (!in.remap) site_visits_no_remap += ns;
    Prob& p = has_ctx_[SiteBucket(ns) * 2 + (hot ? 1 : 0)];
    has = static_cast<int>(
        Sym(c, &field_bits[0], [&] { return uint32_t(c.Bit(p, np > 0)); }));
  } else {
    has = static_cast<int>(
        Sym(c, &field_bits[0], [&] { return uint32_t(c.Bit(has_, np > 0)); }));
  }
  if (!C::kEncoding) offs->clear();
  if (!has) {
    total_bits = field_bits[0] + field_bits[1] + field_bits[2];
    return;
  }

  if (s_.kind == Scheme::kBaseline) {
    const uint32_t n = Sym(c, &field_bits[1], [&] { return Gamma(c, num_, np); });
    uint64_t off = 0;
    for (uint32_t i = 0; i < n; ++i) {
      const uint32_t want = C::kEncoding ? (*offs)[i] - (i ? static_cast<uint32_t>(off) + 1 : 0) : 0;
      const uint32_t skip = Sym(c, &field_bits[2], [&] { return U32(c, skip_, want); });
      off = i == 0 ? skip : off + skip + 1;
      if (!C::kEncoding) offs->push_back(static_cast<uint32_t>(off));
    }
    total_bits = field_bits[0] + field_bits[1] + field_bits[2];
    return;
  }

  double& acc = field_bits[1];
  auto& ids = ids_;  // patched site indices (decoded or given)
  ids.clear();
  // ID-site patches.
  if (s_.kind == Scheme::kOracleId) {
    ids = id_idx;  // free: not decodable, an optimistic bound
  } else if (s_.kind == Scheme::kIdSkip) {
    const uint32_t nid = ns ? Sym(c, &acc, [&] {
      return U32(c, nid_, static_cast<uint32_t>(id_idx.size()));
    }) : 0;
    ids = id_idx;
    if (!C::kEncoding) ids.clear();
    Sym(c, &acc, [&] { SkipList(c, idskip_, &ids, nid); return 0u; });
  } else if (s_.kind == Scheme::kFlags) {
    patched_.assign(ns, 0);
    if (C::kEncoding) for (uint32_t k : id_idx) patched_[k] = 1;
    if (!s_.ctx_has) {  // else already walked for has_patches
      site_visits += ns;
      if (!in.remap) site_visits_no_remap += ns;
    }
    if (s_.count_first) {
      const uint32_t nid = ns ? Sym(c, &acc, [&] {
        return U32(c, nid_, static_cast<uint32_t>(id_idx.size()));
      }) : 0;
      uint32_t left = nid;
      int prev = -1;
      for (size_t i = 0; i < ns && left; ++i) {
        int b;
        if (left == ns - i) {
          b = 1;  // forced
        } else {
          const uint32_t x = FlagCtx(in.sites[i], prev);
          b = static_cast<int>(Sym(c, &acc, [&] {
            return uint32_t(Flag(c, x, patched_[i]));
          }));
        }
        if (b) {
          ids.push_back(static_cast<uint32_t>(i));
          --left;
        }
        prev = b;
      }
    } else {
      int prev = -1;
      for (size_t i = 0; i < ns; ++i) {
        int b;
        if (i + 1 == ns && non_words == 0 && ids.empty()) {
          b = 1;  // forced: the span has patches and no other place
        } else {
          const uint32_t x = FlagCtx(in.sites[i], prev);
          b = static_cast<int>(Sym(c, &acc, [&] {
            return uint32_t(Flag(c, x, patched_[i]));
          }));
        }
        if (b) ids.push_back(static_cast<uint32_t>(i));
        prev = b;
      }
    }
  } else if (s_.kind == Scheme::kHybrid) {
    // Flags at hot sites; the cold sites as skip lists, one per history
    // class with /3 (unseen, unpatched last time), else one.
    if (!s_.ctx_has) {  // else already walked for has_patches
      site_visits += ns;
      if (!in.remap) site_visits_no_remap += ns;
    }
    patched_.assign(ns, 0);
    if (C::kEncoding) for (uint32_t k : id_idx) patched_[k] = 1;
    auto& cold_sites = cold_sites_;
    auto& cold_idx = cold_idx_;
    for (auto& list : cold_sites) list.clear();
    for (auto& list : cold_idx) list.clear();
    int prev = -1;
    for (size_t i = 0; i < ns; ++i) {
      const uint8_t h = HistState(in.sites[i]);
      if (h != 2) {
        const int cls = (s_.split ? h : 0) * 2 +
                        ((s_.ctx & kRemapped) &&
                                 in.sites[i].mapped != in.sites[i].base_value
                             ? 1
                             : 0);
        if (C::kEncoding && patched_[i]) {
          cold_idx[cls].push_back(static_cast<uint32_t>(cold_sites[cls].size()));
        }
        cold_sites[cls].push_back(static_cast<uint32_t>(i));
        continue;
      }
      const uint32_t x = FlagCtx(in.sites[i], prev);
      const int b = static_cast<int>(Sym(c, &acc, [&] {
        return uint32_t(Flag(c, x, patched_[i]));
      }));
      if (b) ids.push_back(static_cast<uint32_t>(i));
      prev = b;
    }
    for (int cls = 0; cls < 4; ++cls) {
      const uint32_t ncold = cold_sites[cls].empty() ? 0 : Sym(c, &acc, [&] {
        return U32(c, cold_[cls], static_cast<uint32_t>(cold_idx[cls].size()));
      });
      Sym(c, &acc, [&] {
        SkipList(c, cold_skip_[cls], &cold_idx[cls], ncold);
        return 0u;
      });
      for (uint32_t j : cold_idx[cls]) ids.push_back(cold_sites[cls][j]);
    }
    std::sort(ids.begin(), ids.end());
  }

  // Other patches: a count (at least one if nothing was patched yet), then
  // skips over the non-site words.
  uint32_t nnon = 0;
  if (non_words) {
    nnon = ids.empty()
               ? Sym(c, &acc, [&] {
                   return Gamma(c, nnon1_, static_cast<uint32_t>(non_idx.size()));
                 })
               : Sym(c, &acc, [&] {
                   return U32(c, nnon_, static_cast<uint32_t>(non_idx.size()));
                 });
  }
  Sym(c, &acc, [&] { SkipList(c, nonskip_, &non_idx, nnon); return 0u; });
  total_bits = field_bits[0] + field_bits[1] + field_bits[2];

  if (!C::kEncoding) {
    // Merge: site offsets and non-site indices back to word offsets.
    size_t a = 0, k = 0;
    uint32_t off = 0;
    for (uint32_t j : non_idx) {
      // The j-th non-site word.
      off = j + static_cast<uint32_t>(k);
      while (k < ns && in.sites[k].rel <= off) {
        ++k;
        off = j + static_cast<uint32_t>(k);
      }
      while (a < ids.size() && in.sites[ids[a]].rel < off) {
        offs->push_back(in.sites[ids[a++]].rel);
      }
      offs->push_back(off);
    }
    while (a < ids.size()) offs->push_back(in.sites[ids[a++]].rel);
  }
}

void PosCoder::EndSpan(const SpanInput& in, const std::vector<uint32_t>& offs,
                       const std::vector<uint32_t>& vals) {
  if (s_.ctx & kTarget) {
    for (uint32_t v : vals) {
      if (v < bulk::kMaxMapId) tgt_[v >> 6] |= uint64_t{1} << (v & 63);
    }
  }
  if (!History()) return;
  std::vector<uint8_t>& h = hm_[in.slot];
  size_t k = 0;
  for (const Site& st : in.sites) {
    while (k < offs.size() && offs[k] < st.rel) ++k;
    const uint8_t v = k < offs.size() && offs[k] == st.rel ? 2 : 1;
    if (st.base_value < h.size()) h[st.base_value] = v;
    if (hb_cur_ && st.base_value < hb_cur_->size()) (*hb_cur_)[st.base_value] = v;
  }
  history_updates += in.sites.size();
}

double StaticBits(const std::vector<uint64_t>& counts) {
  double bits = 0;
  for (size_t x = 0; x + 1 < counts.size(); x += 2) {
    const double n0 = static_cast<double>(counts[x]);
    const double n1 = static_cast<double>(counts[x + 1]);
    const double n = n0 + n1;
    if (n0 > 0) bits += n0 * std::log2(n / n0);
    if (n1 > 0) bits += n1 * std::log2(n / n1);
  }
  return bits;
}

size_t VarSize(uint64_t v) {
  size_t n = 1;
  while (v >= 0x80) {
    v >>= 7;
    ++n;
  }
  return n;
}

int64_t FramingDelta(const Block& blk, double delta_bits) {
  const double est = static_cast<double>(blk.cmd_bytes) + delta_bits / 8;
  return static_cast<int64_t>(
             VarSize(static_cast<uint64_t>(est > 0 ? std::ceil(est) : 0))) -
         static_cast<int64_t>(VarSize(blk.cmd_bytes));
}

// A span's inputs, offsets and final patched words.
struct SpanRecord {
  SpanInput in;
  std::vector<uint32_t> offs, vals;
};

}  // namespace

PosScore ScorePositions(const Trace& t, const Scheme& s) {
  PosScore sc;
  sc.spec = s.spec;
  sc.decodable = Decodable(s);
  Scheme base_s;
  base_s.kind = Scheme::kBaseline;
  std::unique_ptr<PosCoder> cur, ref;
  uint32_t cur_block = kNone;
  CostC c, cb;
  std::vector<uint64_t> flag_counts;
  double flag_bits = 0;
  std::vector<double> scheme_bits(t.blocks.size(), 0), base_rep(t.blocks.size(), 0);
  bool reproduced = true;
  auto finish = [&]() {
    if (!cur) return;
    const Block& blk = t.blocks[cur_block];
    for (int f = 0; f < 3; ++f) {
      if (ref->field_bits[f] != blk.field_bits[kHasPatches + f]) reproduced = false;
    }
    scheme_bits[cur_block] = cur->total_bits;
    base_rep[cur_block] = ref->total_bits;
    if (flag_counts.size() < cur->flag_counts_.size()) {
      flag_counts.resize(cur->flag_counts_.size(), 0);
    }
    for (size_t i = 0; i < cur->flag_counts_.size(); ++i) {
      flag_counts[i] += cur->flag_counts_[i];
    }
    flag_bits += cur->flag_bits;
    sc.block_static_flag_bits += StaticBits(cur->flag_counts_);
    sc.site_visits += cur->site_visits;
    sc.site_visits_no_remap += cur->site_visits_no_remap;
    sc.history_updates += cur->history_updates;
    sc.member_state_bytes = std::max(sc.member_state_bytes, cur->member_state_peak);
    sc.block_state_bytes = std::max(sc.block_state_bytes, cur->block_state_bytes);
  };
  // Distinct bases per block, for the framing proxy.
  std::unordered_set<uint32_t> bases_in_block;
  uint64_t block_ids = 0;
  ForEachSpan(t, [&](const SpanInput& in, const std::vector<uint32_t>& offs,
                     const std::vector<uint32_t>& vals) {
    if (in.block != cur_block) {
      finish();
      cur_block = in.block;
      cur = std::make_unique<PosCoder>(s);
      ref = std::make_unique<PosCoder>(base_s);
      bases_in_block.clear();
      block_ids = 0;
    }
    if (bases_in_block.insert(in.base_member).second) {
      block_ids += t.members[in.base_member].ids.size();
      if (NeedsFraming(s)) sc.framing_ids = std::max(sc.framing_ids, block_ids);
    }
    std::vector<uint32_t> o = offs;
    cur->Span(c, in, &o);
    std::vector<uint32_t> o2 = offs;
    ref->Span(cb, in, &o2);
    cur->EndSpan(in, offs, vals);
    ref->EndSpan(in, offs, vals);
    ++sc.spans;
    if (!in.remap) sc.sites_no_remap += in.sites.size();
    sc.patched_spans += !offs.empty();
    sc.patches += offs.size();
    sc.sites += in.sites.size();
    if (!offs.empty()) sc.sites_in_patched_spans += in.sites.size();
    size_t k = 0;
    for (uint32_t off : offs) {
      while (k < in.sites.size() && in.sites[k].rel < off) ++k;
      sc.id_patches += k < in.sites.size() && in.sites[k].rel == off;
    }
  });
  finish();
  sc.scheme_decisions = c.decisions;
  sc.baseline_decisions = cb.decisions;
  sc.baseline_reproduced = reproduced;
  for (uint32_t bi = 0; bi < t.blocks.size(); ++bi) {
    const Block& blk = t.blocks[bi];
    if (blk.stored) continue;
    bool has_delta = false;
    for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members; ++mi) {
      has_delta |= t.members[mi].kind == Kind::kDelta;
    }
    if (!has_delta) continue;
    ++sc.mode_blocks;
    const double base = blk.field_bits[kHasPatches] + blk.field_bits[kNumPatches] +
                        blk.field_bits[kPatchSkip];
    const double mine = scheme_bits[bi];
    sc.baseline_bits += base;
    sc.scheme_bits += mine;
    sc.blocks.push_back({bi, base, mine});
    const double always = mine - base + 1;
    sc.always_framing_bytes += FramingDelta(blk, always);
    const bool pick = mine + 1 < base + 1;  // both carry the mode bit
    sc.blocks_selected += pick;
    const double sel = (pick ? mine : base) - base + 1;
    sc.select_framing_bytes += FramingDelta(blk, sel);
    sc.select_net_bytes -= sel / 8;
  }
  sc.coding_saving_bytes = (sc.baseline_bits - sc.scheme_bits) / 8;
  sc.always_net_bytes = sc.coding_saving_bytes - sc.mode_blocks / 8.0 -
                        static_cast<double>(sc.always_framing_bytes);
  sc.select_net_bytes -= static_cast<double>(sc.select_framing_bytes);
  sc.free_bound_bytes = sc.baseline_bits / 8;
  // Static flag probabilities per context, whole pack and per block, with
  // the parameters free (oracle).
  sc.static_flag_bits = StaticBits(flag_counts);
  sc.adaptive_flag_bits = flag_bits;
  sc.static_saving_bytes =
      (sc.baseline_bits - (sc.scheme_bits - flag_bits + sc.static_flag_bits)) / 8;
  sc.block_static_saving_bytes =
      (sc.baseline_bits -
       (sc.scheme_bits - flag_bits + sc.block_static_flag_bits)) / 8;
  return sc;
}

bool RoundTrip(const Trace& t, const Scheme& s, std::string* err) {
  if (!Decodable(s)) {
    *err = s.spec + ": an oracle bound, not decodable";
    return false;
  }
  std::vector<SpanRecord> recs;
  uint32_t cur_block = kNone;
  bool ok = true;
  auto run = [&]() {
    if (recs.empty() || !ok) return;
    std::vector<uint8_t> bytes;
    {
      RangeEncoder rc(bytes);
      EncC c(rc);
      PosCoder pc(s);
      for (SpanRecord& r : recs) {
        std::vector<uint32_t> o = r.offs;
        pc.Span(c, r.in, &o);
        pc.EndSpan(r.in, r.offs, r.vals);
      }
      rc.Flush();
    }
    RangeDecoder rd(bytes.data(), bytes.size());
    DecC d(rd);
    PosCoder pd(s);
    std::vector<uint32_t> got;
    for (size_t i = 0; i < recs.size(); ++i) {
      const SpanRecord& r = recs[i];
      pd.Span(d, r.in, &got);
      if (got != r.offs) {
        char buf[160];
        std::snprintf(buf, sizeof buf,
                      "%s: block %u span %zu: decoded %zu offsets, want %zu",
                      s.spec.c_str(), cur_block, i, got.size(), r.offs.size());
        *err = buf;
        ok = false;
        return;
      }
      pd.EndSpan(r.in, got, r.vals);
    }
    recs.clear();
  };
  ForEachSpan(t, [&](const SpanInput& in, const std::vector<uint32_t>& offs,
                     const std::vector<uint32_t>& vals) {
    if (in.block != cur_block) {
      run();
      cur_block = in.block;
    }
    recs.push_back({in, offs, vals});
  });
  run();
  return ok;
}

std::string ScoreJson(const PosScore& sc, uint64_t pack_bytes) {
  char buf[2048];
  std::snprintf(
      buf, sizeof buf,
      "{\"spec\":\"%s\",\"pack_bytes\":%llu,\"spans\":%llu,\"patched_spans\":%llu,"
      "\"patches\":%llu,\"id_patches\":%llu,\"sites\":%llu,"
      "\"sites_in_patched_spans\":%llu,\"mode_blocks\":%u,"
      "\"baseline_bits\":%.3f,\"scheme_bits\":%.3f,\"baseline_reproduced\":%d,"
      "\"coding_saving_bytes\":%.3f,\"free_bound_bytes\":%.3f,"
      "\"static_flag_bits\":%.3f,\"adaptive_flag_bits\":%.3f,"
      "\"block_static_flag_bits\":%.3f,\"static_saving_bytes\":%.3f,"
      "\"block_static_saving_bytes\":%.3f,\"decodable\":%d,\"always_net_bytes\":%.3f,"
      "\"always_framing_bytes\":%lld,\"select_net_bytes\":%.3f,"
      "\"select_framing_bytes\":%lld,\"blocks_selected\":%u,"
      "\"baseline_decisions\":%llu,\"scheme_decisions\":%llu,"
      "\"site_visits\":%llu,\"site_visits_no_remap\":%llu,\"sites_no_remap\":%llu,"
      "\"history_updates\":%llu,\"member_state_bytes\":%llu,"
      "\"block_state_bytes\":%llu,\"framing_ids\":%llu}",
      sc.spec.c_str(), static_cast<unsigned long long>(pack_bytes),
      static_cast<unsigned long long>(sc.spans),
      static_cast<unsigned long long>(sc.patched_spans),
      static_cast<unsigned long long>(sc.patches),
      static_cast<unsigned long long>(sc.id_patches),
      static_cast<unsigned long long>(sc.sites),
      static_cast<unsigned long long>(sc.sites_in_patched_spans), sc.mode_blocks,
      sc.baseline_bits, sc.scheme_bits, sc.baseline_reproduced ? 1 : 0,
      sc.coding_saving_bytes, sc.free_bound_bytes, sc.static_flag_bits,
      sc.adaptive_flag_bits, sc.block_static_flag_bits, sc.static_saving_bytes,
      sc.block_static_saving_bytes, sc.decodable ? 1 : 0, sc.always_net_bytes,
      static_cast<long long>(sc.always_framing_bytes), sc.select_net_bytes,
      static_cast<long long>(sc.select_framing_bytes), sc.blocks_selected,
      static_cast<unsigned long long>(sc.baseline_decisions),
      static_cast<unsigned long long>(sc.scheme_decisions),
      static_cast<unsigned long long>(sc.site_visits),
      static_cast<unsigned long long>(sc.site_visits_no_remap),
      static_cast<unsigned long long>(sc.sites_no_remap),
      static_cast<unsigned long long>(sc.history_updates),
      static_cast<unsigned long long>(sc.member_state_bytes),
      static_cast<unsigned long long>(sc.block_state_bytes),
      static_cast<unsigned long long>(sc.framing_ids));
  return buf;
}

}  // namespace pos
}  // namespace arixv_trace

// Per-block adapter for the integrated command stream.
namespace arixv_trace {
namespace joint {
namespace {
pos::Scheme Hybrid() {
  pos::Scheme s;
  s.kind = pos::Scheme::kHybrid;
  s.split = s.ctx_has = true;
  s.ctx = pos::kHistMember | pos::kPrev | pos::kRemapped;
  return s;
}
}  // namespace
struct Positions::State {
  pos::PosCoder coder{Hybrid()};
};
Positions::Positions() : state_(new State) {}
Positions::~Positions() = default;
void Positions::Encode(arixv::RangeEncoder& rc, const pos::SpanInput& in, Words& offsets) {
  pos::EncC c(rc);
  state_->coder.Span(c, in, &offsets);
}
void Positions::Decode(arixv::RangeDecoder& rc, const pos::SpanInput& in, Words& offsets) {
  pos::DecC c(rc);
  state_->coder.Span(c, in, &offsets);
}
void Positions::Finish(const pos::SpanInput& in, const Patches& patches) {
  state_->coder.EndSpan(in, patches.offsets, patches.values);
}
}  // namespace joint
}  // namespace arixv_trace
