// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: see arxp_patch_value_exp.h and
// docs/development/arxp-patch-value-experiment.md.

#include "arxp_patch_value_exp.h"
#include "arxp_joint.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pack_bulk.h"
#include "range_coder.h"

namespace arixv_trace {
namespace patch_exp {

namespace bulk = ::arixv::pack::bulk;
using ::arixv::Prob;
using ::arixv::RangeDecoder;
using ::arixv::RangeEncoder;

namespace {

inline double BitCost(uint32_t v0, int bit) {
  const double scale = static_cast<double>(::arixv::kProbScale);
  double p0 = static_cast<double>(v0) / scale;
  if (p0 <= 0.0) p0 = 0.5 / scale;
  if (p0 >= 1.0) p0 = 1.0 - 0.5 / scale;
  return -std::log2(bit ? 1.0 - p0 : p0);
}

struct CostCoder {
  static constexpr bool kEncoding = true;
  double bits = 0.0;
  int Bit(Prob& p, int b) {
    bits += BitCost(p.value(), b);
    p.Update(b);
    return b;
  }
  int Direct(int b) {
    bits += 1.0;
    return b;
  }
};

struct EncCoder {
  static constexpr bool kEncoding = true;
  RangeEncoder& rc;
  double bits = 0.0;
  explicit EncCoder(RangeEncoder& r) : rc(r) {}
  int Bit(Prob& p, int b) {
    bits += BitCost(p.value(), b);
    rc.EncodeBit(p, b);
    return b;
  }
  int Direct(int b) {
    bits += 1.0;
    rc.EncodeBitDirect(b);
    return b;
  }
};

struct DecCoder {
  static constexpr bool kEncoding = false;
  RangeDecoder rc;
  double bits = 0.0;
  DecCoder(const uint8_t* p, size_t n) : rc(p, n) {}
  int Bit(Prob& p, int) {
    const uint32_t v = p.value();
    const int b = rc.DecodeBit(p);
    bits += BitCost(v, b);
    return b;
  }
  int Direct(int) {
    bits += 1.0;
    return rc.DecodeBitDirect();
  }
};

template <class C>
uint32_t CodeGamma(C& c, bulk::GammaModel& g, uint32_t v) {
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
uint32_t CodeFull(C& c, bulk::FullU32Model& m, uint32_t v) {
  if (c.Bit(m.is_zero, v == 0 ? 1 : 0)) return 0;
  if (!c.Bit(m.is_high, (v & 0x80000000u) ? 1 : 0)) {
    return CodeGamma(c, m.lo, v);
  }
  uint32_t out = 0x80000000u;
  for (int b = 30; b >= 0; --b) {
    out |= static_cast<uint32_t>(c.Direct(static_cast<int>((v >> b) & 1u))) << b;
  }
  return out;
}

template <class C>
uint32_t CodeNonZeroFull(C& c, bulk::FullU32Model& m, uint32_t v) {
  if (!c.Bit(m.is_high, (v & 0x80000000u) ? 1 : 0)) {
    return CodeGamma(c, m.lo, v);
  }
  uint32_t out = 0x80000000u;
  for (int b = 30; b >= 0; --b) {
    out |= static_cast<uint32_t>(c.Direct(static_cast<int>((v >> b) & 1u))) << b;
  }
  return out;
}

// Bijective signed non-zero 32-bit delta coding: 1 adaptive sign bit +
// non-zero magnitude in [1, 2^31]. Handles INT32_MIN (0x80000000u) cleanly.
template <class C>
uint32_t CodeSignedNonZeroDelta(C& c, Prob& sign_p, bulk::FullU32Model& mag_m,
                                uint32_t delta) {
  const int want_neg = (delta & 0x80000000u) ? 1 : 0;
  const int neg = c.Bit(sign_p, want_neg);
  const uint32_t want_mag = want_neg ? (0u - delta) : delta;
  const uint32_t mag = CodeNonZeroFull(c, mag_m, want_mag);
  return neg ? (0u - mag) : mag;
}

// Adaptive binary tree over index in [0, count), count >= 1, count <= 16.
template <class C>
size_t CodeIndexTree(C& c, Prob* tree, size_t idx, size_t count) {
  size_t lo = 0;
  size_t hi = count;
  size_t node = 1;
  while (hi - lo > 1) {
    const size_t mid = lo + (hi - lo) / 2;
    const int bit = c.Bit(tree[node], idx >= mid ? 1 : 0);
    if (bit) {
      lo = mid;
      node = 2 * node + 1;
    } else {
      hi = mid;
      node = 2 * node;
    }
  }
  return lo;
}

size_t VarSize(uint64_t v) {
  size_t n = 1;
  while (v >= 0x80) {
    v >>= 7;
    ++n;
  }
  return n;
}

void PushMru(uint32_t* arr, uint8_t& len, uint8_t cap, uint32_t v) {
  for (uint8_t i = 0; i < len; ++i) {
    if (arr[i] == v) {
      for (uint8_t j = i; j > 0; --j) arr[j] = arr[j - 1];
      arr[0] = v;
      return;
    }
  }
  const uint8_t n = len < cap ? len++ : static_cast<uint8_t>(cap - 1);
  for (uint8_t j = n; j > 0; --j) arr[j] = arr[j - 1];
  arr[0] = v;
}

// Fixed-size direct-mapped cache with O(1) generation-counter reset per member.
// 1024 entries × 12 bytes = 12 KiB per block, zero heap churn across members.
class FixedBaseCache {
 public:
  static constexpr uint32_t kEntries = 1024;
  static constexpr uint32_t kMask = kEntries - 1;

  struct Entry {
    uint32_t gen = 0;
    uint32_t key = 0;
    uint32_t val = 0;
  };

  FixedBaseCache() : table_(kEntries) {}

  void Clear() {
    if (++gen_ == 0) {
      for (Entry& e : table_) e.gen = 0;
      gen_ = 1;
    }
  }

  void Put(uint32_t slot, uint32_t base_val, uint32_t final_val) {
    const uint32_t k = MakeKey(slot, base_val);
    table_[Hash(k) & kMask] = {gen_, k, final_val};
  }

  bool Get(uint32_t slot, uint32_t base_val, uint32_t* out) const {
    const uint32_t k = MakeKey(slot, base_val);
    const Entry& e = table_[Hash(k) & kMask];
    if (e.gen == gen_ && e.key == k) {
      *out = e.val;
      return true;
    }
    return false;
  }

 private:
  static uint32_t MakeKey(uint32_t slot, uint32_t base_val) {
    return (slot << 24) ^ base_val;
  }
  static uint32_t Hash(uint32_t k) {
    k ^= k >> 16;
    k *= 0x7feb352du;
    k ^= k >> 15;
    return k;
  }
  std::vector<Entry> table_;
  uint32_t gen_ = 1;
};

// ---- Rich PatchPredictor for unmodified arxp_trace::ScorePatchValues --------
class RichTracePredictor : public PatchPredictor {
 public:
  const char* Name() const override { return "rich-trace"; }

  void BeginMember(const MemberStart& ms) override {
    cache_.Clear();
    slots_.assign(ms.num_bases, SlotState{});
    nrec_ids_ = 0;
    have_last_ = false;
  }

  size_t Predict(const PatchContext& c, uint32_t* out, size_t max) override {
    size_t n = 0;
    auto add = [&](uint32_t v) {
      if (n < max && v != c.mapped) {
        for (size_t i = 0; i < n; ++i) {
          if (out[i] == v) return;
        }
        out[n++] = v;
      }
    };
    const SlotState& sl = slots_[c.slot];
    uint32_t lv = 0;
    if (cache_.Get(c.slot, c.base_value, &lv)) add(lv);
    if (c.pdelta != 0) add(c.mapped + c.pdelta);
    // Base-neighbor interpolation (+-1..4).
    uint32_t iv = 0;
    for (uint32_t d = 1; d <= 4; ++d) {
      if (cache_.Get(c.slot, c.base_value - d, &iv)) {
        add(iv + d);
        break;
      }
      if (cache_.Get(c.slot, c.base_value + d, &iv)) {
        add(iv - d);
        break;
      }
    }
    if (sl.have_bf) add(sl.last_f + (c.base_value - sl.last_b));
    for (uint8_t k = 1; k < sl.ndeltas; ++k) add(c.mapped + sl.deltas[k]);
    if (have_last_) add(last_actual_ + 1);
    if (nrec_ids_ > 0) add(rec_ids_[0] + 1);
    for (uint8_t k = 0; k < nrec_ids_; ++k) add(rec_ids_[k]);
    return n;
  }

  void Learn(const PatchContext& c, uint32_t actual) override {
    SlotState& sl = slots_[c.slot];
    const uint32_t delta = actual - c.mapped;
    PushMru(sl.deltas, sl.ndeltas, 4, delta);
    if (c.at_id) {
      cache_.Put(c.slot, c.base_value, actual);
      sl.have_bf = true;
      sl.last_b = c.base_value;
      sl.last_f = actual;
    }
    last_actual_ = actual;
    have_last_ = true;
  }

  void ObserveSpan(const SpanObservation& ob) override {
    SlotState& sl = slots_[ob.slot];
    for (size_t i = 0; i < ob.num_pairs; ++i) {
      const uint32_t bv = ob.pairs[i].base_value;
      const uint32_t fv = ob.pairs[i].final_value;
      cache_.Put(ob.slot, bv, fv);
      sl.have_bf = true;
      sl.last_b = bv;
      sl.last_f = fv;
      PushMru(rec_ids_, nrec_ids_, 4, fv);
    }
  }

 private:
  struct SlotState {
    uint32_t deltas[4] = {};
    uint8_t ndeltas = 0;
    bool have_bf = false;
    uint32_t last_b = 0;
    uint32_t last_f = 0;
  };
  FixedBaseCache cache_;
  std::vector<SlotState> slots_;
  uint32_t rec_ids_[4] = {};
  uint8_t nrec_ids_ = 0;
  uint32_t last_actual_ = 0;
  bool have_last_ = false;
};

// ---- Practical decoder-available causal predictor & coder -------------------
struct ModeParams {
  bool use_cache = true;
  bool cache_patch_only = false;
  uint32_t interp_radius = 8;
  bool use_t2 = true;
  size_t t2_cap = 12;
  bool use_bf_near_anchor = true;
  bool per_block_opt = false;
};

ModeParams ParamsFor(PracticalMode mode) {
  ModeParams p;
  switch (mode) {
    case PracticalMode::kNoCache:
      p.use_cache = false;
      p.cache_patch_only = true;
      p.interp_radius = 0;
      p.use_t2 = true;
      p.t2_cap = 8;
      p.use_bf_near_anchor = true;
      p.per_block_opt = false;
      break;
    case PracticalMode::kPatchOnly:
      p.use_cache = true;
      p.cache_patch_only = true;
      p.interp_radius = 4;
      p.use_t2 = true;
      p.t2_cap = 8;
      p.use_bf_near_anchor = true;
      p.per_block_opt = false;
      break;
    case PracticalMode::kTier1:
      p.use_cache = true;
      p.cache_patch_only = false;
      p.interp_radius = 4;
      p.use_t2 = false;
      p.t2_cap = 0;
      p.use_bf_near_anchor = false;
      p.per_block_opt = false;
      break;
    case PracticalMode::kTier2:
      p.use_cache = true;
      p.cache_patch_only = false;
      p.interp_radius = 8;
      p.use_t2 = true;
      p.t2_cap = 12;
      p.use_bf_near_anchor = true;
      p.per_block_opt = false;
      break;
    case PracticalMode::kTier2BlockOpt:
      p.use_cache = true;
      p.cache_patch_only = false;
      p.interp_radius = 8;
      p.use_t2 = true;
      p.t2_cap = 12;
      p.use_bf_near_anchor = true;
      p.per_block_opt = true;
      break;
  }
  return p;
}

// Per-block adaptive probability models for practical modes.
// Total size: ~480 bytes (2 × FullU32Model + small Prob arrays).
struct PracticalModels {
  // Tier-1 sources:
  //   0: !at_id existing slot.map[base_word] lookup
  //   1: agreement (learned_exact == same_delta)
  //   2: learned_exact (from FixedBaseCache)
  //   3: same_delta (mapped + slot.pdelta)
  //   4: learned_interp_1 (cache[base_word +- 1] -+ 1)
  //   5: learned_interp_near (cache[base_word +- 2..R] -+ d)
  //   6: alternative supplied by the caller (span-local map experiment:
  //      the remap table's value where a local map overrides it)
  Prob t1_prob[2][7];
  Prob t2_hit_prob[2];
  Prob t2_idx_tree[32];  // shared adaptive bit-tree for up to 16 Tier-2 cands
  bulk::FullU32Model esc_model[2];  // 0: at_id, 1: !at_id
  Prob esc_sign[2];
};

struct MemberCausalState {
  struct SlotHist {
    uint32_t pdelta = 0;
    uint32_t deltas[8] = {};
    uint8_t ndeltas = 0;
    uint32_t raw_deltas[4] = {};
    uint8_t nraw = 0;
    bool have_bf = false;
    uint32_t last_b = 0;
    uint32_t last_f = 0;
  };
  std::vector<SlotHist> slots;
  uint32_t mem_deltas[4] = {};
  uint8_t nmem_deltas = 0;
  uint32_t rec_actuals[6] = {};
  uint8_t nrec_actuals = 0;
  uint32_t rec_ids[6] = {};
  uint8_t nrec_ids = 0;
  uint32_t lit_ids[4] = {};
  uint8_t nlit_ids = 0;
  uint32_t last_actual = 0;
  bool have_last = false;

  void Reset(uint32_t num_bases) {
    slots.assign(num_bases, SlotHist{});
    nmem_deltas = 0;
    nrec_actuals = 0;
    nrec_ids = 0;
    nlit_ids = 0;
    last_actual = 0;
    have_last = false;
  }
};

struct CandidatePlan {
  uint32_t t1_vals[8] = {};
  uint8_t t1_srcs[8] = {};
  size_t nt1 = 0;
  uint32_t t2_vals[16] = {};
  size_t nt2 = 0;
  uint32_t escape_anchor = 0;
  bool has_nonid_remap = false;
};

// Purely causal candidate generation from decoder-available state only.
CandidatePlan BuildCandidates(const ModeParams& p, const PracticalModels& md,
                              const FixedBaseCache& cache,
                              const MemberCausalState& ms, uint32_t slot,
                              uint32_t base_word, uint32_t mapped, bool at_id,
                              const std::vector<uint32_t>& smap) {
  CandidatePlan plan;
  const auto& sl = ms.slots[slot];
  const int id_ctx = at_id ? 1 : 0;

  plan.has_nonid_remap = !at_id && !smap.empty() && base_word < smap.size() &&
                         smap[base_word] != base_word;
  const uint32_t nonid_remapped =
      plan.has_nonid_remap ? smap[base_word] : mapped;

  auto add_t1 = [&](uint32_t v, uint8_t src) {
    if (v == mapped || plan.nt1 >= 8) return;
    for (size_t k = 0; k < plan.nt1; ++k) {
      if (plan.t1_vals[k] == v) return;
    }
    plan.t1_vals[plan.nt1] = v;
    plan.t1_srcs[plan.nt1] = src;
    ++plan.nt1;
  };

  if (plan.has_nonid_remap) add_t1(nonid_remapped, 0);

  uint32_t lv = 0;
  const bool got_learned =
      p.use_cache && cache.Get(slot, base_word, &lv) && lv != mapped;
  const bool got_same = sl.pdelta != 0;
  const uint32_t sv = mapped + sl.pdelta;

  if (got_learned && got_same && lv == sv) {
    add_t1(lv, 1);
  } else {
    // Causal dynamic order: smaller Prob::value() => higher P(hit == 1).
    const bool same_first =
        md.t1_prob[id_ctx][3].value() < md.t1_prob[id_ctx][2].value();
    if (same_first) {
      if (got_same) add_t1(sv, 3);
      if (got_learned) add_t1(lv, 2);
    } else {
      if (got_learned) add_t1(lv, 2);
      if (got_same) add_t1(sv, 3);
    }
  }

  bool have_interp = false;
  uint32_t interp_v = 0;
  if (p.use_cache && p.interp_radius > 0) {
    uint32_t iv = 0;
    if (cache.Get(slot, base_word - 1, &iv)) {
      interp_v = iv + 1;
      have_interp = true;
      add_t1(interp_v, 4);
    } else if (cache.Get(slot, base_word + 1, &iv)) {
      interp_v = iv - 1;
      have_interp = true;
      add_t1(interp_v, 4);
    }
    if (!have_interp && p.interp_radius >= 2) {
      for (uint32_t d = 2; d <= p.interp_radius; ++d) {
        if (cache.Get(slot, base_word - d, &iv)) {
          interp_v = iv + d;
          have_interp = true;
          break;
        }
        if (cache.Get(slot, base_word + d, &iv)) {
          interp_v = iv - d;
          have_interp = true;
          break;
        }
      }
      if (have_interp) add_t1(interp_v, 5);
    }
  }

  auto add_t2 = [&](uint32_t v) {
    if (plan.nt2 >= p.t2_cap || plan.nt2 >= 16 || v == mapped) return;
    for (size_t k = 0; k < plan.nt1; ++k) {
      if (plan.t1_vals[k] == v) return;
    }
    for (size_t k = 0; k < plan.nt2; ++k) {
      if (plan.t2_vals[k] == v) return;
    }
    plan.t2_vals[plan.nt2++] = v;
  };

  bool have_near_bf = false;
  uint32_t near_bf_v = 0;
  if (sl.have_bf) {
    const int32_t diff = static_cast<int32_t>(base_word - sl.last_b);
    if (diff >= -16 && diff <= 16) {
      near_bf_v = sl.last_f + static_cast<uint32_t>(diff);
      have_near_bf = (near_bf_v != mapped);
    }
  }

  if (p.use_t2) {
    if (sl.have_bf) add_t2(sl.last_f + (base_word - sl.last_b));
    if (sl.nraw > 0) add_t2(base_word + sl.raw_deltas[0]);
    for (uint8_t k = 1; k < std::min<uint8_t>(sl.ndeltas, 4); ++k) {
      add_t2(mapped + sl.deltas[k]);
    }
    if (ms.nmem_deltas > 0) add_t2(mapped + ms.mem_deltas[0]);
    if (ms.have_last) {
      add_t2(ms.last_actual + 1);
      add_t2(ms.last_actual);
      add_t2(ms.last_actual - 1);
    }
    if (ms.nrec_ids > 0) add_t2(ms.rec_ids[0] + 1);
    for (uint8_t k = 1; k < std::min<uint8_t>(ms.nrec_actuals, 3); ++k) {
      add_t2(ms.rec_actuals[k]);
    }
    for (uint8_t k = 0; k < std::min<uint8_t>(ms.nrec_ids, 2); ++k) {
      add_t2(ms.rec_ids[k]);
    }
    for (uint8_t k = 0; k < std::min<uint8_t>(ms.nlit_ids, 2); ++k) {
      add_t2(ms.lit_ids[k]);
    }
  }

  auto was_tested = [&](uint32_t v) {
    if (v == mapped) return true;
    for (size_t k = 0; k < plan.nt1; ++k) {
      if (plan.t1_vals[k] == v) return true;
    }
    for (size_t k = 0; k < plan.nt2; ++k) {
      if (plan.t2_vals[k] == v) return true;
    }
    return false;
  };

  // Every chosen escape anchor is guaranteed to have already been tested
  // (or equal `mapped`, which a patch never equals), so actual != anchor
  // holds unconditionally on escape.
  plan.escape_anchor = mapped;
  if (!at_id && plan.has_nonid_remap && was_tested(nonid_remapped)) {
    plan.escape_anchor = nonid_remapped;
  } else if (at_id && have_interp && was_tested(interp_v)) {
    plan.escape_anchor = interp_v;
  } else if (at_id && p.use_bf_near_anchor && have_near_bf &&
             was_tested(near_bf_v)) {
    plan.escape_anchor = near_bf_v;
  }
  return plan;
}

template <class C>
uint32_t CodePracticalPatch(C& c, PracticalModels& md, const CandidatePlan& plan,
                            bool at_id, uint32_t actual_in,
                            uint64_t* t1_hits = nullptr,
                            uint64_t* t2_hits = nullptr,
                            uint64_t* escapes = nullptr) {
  const int id_ctx = at_id ? 1 : 0;
  for (size_t k = 0; k < plan.nt1; ++k) {
    const int want = (C::kEncoding && plan.t1_vals[k] == actual_in) ? 1 : 0;
    const int bit = c.Bit(md.t1_prob[id_ctx][plan.t1_srcs[k]], want);
    if (bit) {
      if (t1_hits) ++(*t1_hits);
      return plan.t1_vals[k];
    }
  }
  if (plan.nt2 > 0) {
    size_t want_idx = plan.nt2;
    if (C::kEncoding) {
      for (size_t k = 0; k < plan.nt2; ++k) {
        if (plan.t2_vals[k] == actual_in) {
          want_idx = k;
          break;
        }
      }
    }
    const int bit = c.Bit(md.t2_hit_prob[id_ctx], want_idx < plan.nt2 ? 1 : 0);
    if (bit) {
      const size_t idx = CodeIndexTree(c, md.t2_idx_tree, want_idx, plan.nt2);
      if (t2_hits) ++(*t2_hits);
      return plan.t2_vals[idx];
    }
  }
  if (escapes) ++(*escapes);
  const int esc_ctx = at_id ? 0 : 1;
  const uint32_t want_delta = C::kEncoding ? (actual_in - plan.escape_anchor) : 0;
  const uint32_t delta = CodeSignedNonZeroDelta(
      c, md.esc_sign[esc_ctx], md.esc_model[esc_ctx], want_delta);
  return plan.escape_anchor + delta;
}

template <class C>
uint32_t CodeBaselinePatch(C& c, bulk::Models& md, uint32_t mapped,
                           uint32_t* pdelta, uint32_t actual_in) {
  const uint32_t want_delta = C::kEncoding ? (actual_in - mapped) : 0;
  const int same = c.Bit(md.patch_same_delta,
                         (C::kEncoding && want_delta == *pdelta) ? 1 : 0);
  if (!same) {
    const uint32_t zz = CodeFull(
        c, md.patch_delta,
        C::kEncoding ? bulk::ZigZag(static_cast<int32_t>(want_delta)) : 0);
    *pdelta = static_cast<uint32_t>(bulk::UnZigZag(zz));
  }
  return mapped + *pdelta;
}

void UpdateCausalAfterPatch(const ModeParams& p, FixedBaseCache& cache,
                            MemberCausalState& ms, uint32_t slot,
                            uint32_t base_word, uint32_t mapped, bool at_id,
                            bool has_nonid_remap, uint32_t actual) {
  auto& sl = ms.slots[slot];
  const uint32_t delta = actual - mapped;
  const uint32_t raw_delta = actual - base_word;
  sl.pdelta = delta;
  PushMru(sl.deltas, sl.ndeltas, 8, delta);
  PushMru(sl.raw_deltas, sl.nraw, 4, raw_delta);
  PushMru(ms.mem_deltas, ms.nmem_deltas, 4, delta);
  PushMru(ms.rec_actuals, ms.nrec_actuals, 6, actual);
  if (at_id || has_nonid_remap) {
    if (p.use_cache) cache.Put(slot, base_word, actual);
    sl.have_bf = true;
    sl.last_b = base_word;
    sl.last_f = actual;
  }
  ms.last_actual = actual;
  ms.have_last = true;
}

// Reconstructs and replays a single block's patch values for CostCoder,
// EncCoder, or DecCoder. In DecCoder mode (`!C::kEncoding`), never reads
// `pt.actual` or `t.modules[m.module]` beyond already-decoded words: builds a
// causal copy of each delta member's body in lockstep as spans and patches are
// decoded, and compares every decoded patch word with `pt.actual`.
template <class C>
bool ReplayBlockPractical(const Trace& t, uint32_t bi, const ModeParams& p,
                          bool use_baseline_mode, C& coder,
                          FixedBaseCache& cache, uint64_t* t1_hits,
                          uint64_t* t2_hits, uint64_t* escapes,
                          uint64_t* copied_id_updates,
                          uint64_t* literal_id_updates,
                          CausalObserver* observer) {
  const Block& blk = t.blocks[bi];
  PracticalModels pmd{};
  bulk::Models bmd{};
  MemberCausalState ms;
  std::vector<uint32_t> dec_body;

  for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members;
       ++mi) {
    const Member& m = t.members[mi];
    if (m.kind != Kind::kDelta) continue;
    const uint32_t body_words = static_cast<uint32_t>(m.size / 4 - 5);
    const uint32_t* ref_body =
        reinterpret_cast<const uint32_t*>(t.modules[m.module].data()) + 5;
    if (!C::kEncoding) dec_body.assign(body_words, 0);

    std::vector<std::vector<uint32_t>> slot_maps(m.num_bases);
    for (uint32_t b = 0; b < m.num_bases; ++b) {
      if (t.bases[m.first_base + b].remap) {
        detail::BuildRemapTable(t, m.first_base + b, &slot_maps[b]);
      }
    }
    if (p.use_cache) cache.Clear();
    ms.Reset(m.num_bases);
    std::vector<uint32_t> base_pdelta(m.num_bases, 0);

    for (uint32_t s = m.first_span; s < m.first_span + m.num_spans; ++s) {
      const Span& sp = t.spans[s];
      if (!sp.copy) {
        const uint32_t* src_lit = t.residuals[bi].data() + sp.res_off;
        if (!C::kEncoding) {
          std::memcpy(dec_body.data() + sp.at, src_lit, 4 * size_t{sp.len});
        }
        if (!use_baseline_mode && p.use_t2) {
          const uint8_t* lit_body = reinterpret_cast<const uint8_t*>(
              C::kEncoding ? ref_body : dec_body.data());
          std::vector<uint32_t> lids;
          uint32_t dummy_max = 0;
          bulk::ScanRange(lit_body, sp.at, sp.len, &lids, &dummy_max);
          for (uint32_t pos : lids) {
            const uint32_t v = (C::kEncoding ? ref_body : dec_body.data())[pos];
            PushMru(ms.rec_ids, ms.nrec_ids, 6, v);
            PushMru(ms.lit_ids, ms.nlit_ids, 4, v);
            if (literal_id_updates) ++(*literal_id_updates);
          }
        }
        continue;
      }

      const Base& base = t.bases[m.first_base + sp.slot];
      const Member& bm = t.members[base.member];
      const uint32_t* bbody =
          reinterpret_cast<const uint32_t*>(t.modules[bm.module].data()) + 5;
      const auto& smap = slot_maps[sp.slot];

      if (!C::kEncoding) {
        std::memcpy(dec_body.data() + sp.at, bbody + sp.src, 4 * size_t{sp.len});
        if (!smap.empty()) {
          for (uint32_t i = sp.ib; i < sp.ie; ++i) {
            const uint32_t bp = bm.ids[i];
            const uint32_t rel = bp - sp.src;
            dec_body[sp.at + rel] = smap[bbody[bp]];
          }
        }
      }

      const uint32_t* live_body = C::kEncoding ? ref_body : dec_body.data();
      auto& sl = ms.slots[sp.slot];
      uint32_t id_idx = sp.ib;

      for (uint32_t pi = sp.first_patch; pi < sp.first_patch + sp.num_patches;
           ++pi) {
        const Patch& pt = t.patches[pi];
        if (!use_baseline_mode) {
          while (id_idx < sp.ie && bm.ids[id_idx] < sp.src + pt.off) {
            const uint32_t bp = bm.ids[id_idx];
            const uint32_t bv = bbody[bp];
            const uint32_t fv = live_body[sp.at + (bp - sp.src)];
            PushMru(ms.rec_ids, ms.nrec_ids, 6, fv);
            if (p.use_cache && !p.cache_patch_only) {
              cache.Put(sp.slot, bv, fv);
              if (copied_id_updates) ++(*copied_id_updates);
            }
            sl.have_bf = true;
            sl.last_b = bv;
            sl.last_f = fv;
            ++id_idx;
          }
        }

        const double bits_before = coder.bits;
        uint32_t decoded = 0;
        if (use_baseline_mode) {
          decoded = CodeBaselinePatch(coder, bmd, pt.mapped,
                                      &base_pdelta[sp.slot],
                                      C::kEncoding ? pt.actual : 0);
        } else {
          const CandidatePlan plan =
              BuildCandidates(p, pmd, cache, ms, sp.slot, pt.base_word,
                              pt.mapped, pt.at_id, smap);
          if (observer) {
            CausalDecision d;
            d.block = bi;
            d.member = mi;
            d.slot = sp.slot;
            d.dst = sp.at + pt.off;
            d.base_word = pt.base_word;
            d.mapped = pt.mapped;
            d.at_id = pt.at_id;
            d.num_t1 = static_cast<uint32_t>(plan.nt1);
            for (size_t k = 0; k < plan.nt1; ++k) {
              d.t1_vals[k] = plan.t1_vals[k];
              d.t1_srcs[k] = plan.t1_srcs[k];
            }
            d.num_t2 = static_cast<uint32_t>(plan.nt2);
            for (size_t k = 0; k < plan.nt2; ++k) d.t2_vals[k] = plan.t2_vals[k];
            d.escape_anchor = plan.escape_anchor;
            observer->OnPredict(d);
          }
          decoded = CodePracticalPatch(coder, pmd, plan, pt.at_id,
                                       C::kEncoding ? pt.actual : 0, t1_hits,
                                       t2_hits, escapes);
          if (!C::kEncoding) {
            if (decoded != pt.actual) return false;
            dec_body[sp.at + pt.off] = decoded;
          }
          UpdateCausalAfterPatch(p, cache, ms, sp.slot, pt.base_word, pt.mapped,
                                 pt.at_id, plan.has_nonid_remap, decoded);
        }
        if (!C::kEncoding && use_baseline_mode) {
          if (decoded != pt.actual) return false;
          dec_body[sp.at + pt.off] = decoded;
        }
        if (observer) observer->OnAfterPatch(decoded, coder.bits - bits_before);
      }

      if (!use_baseline_mode) {
        while (id_idx < sp.ie) {
          const uint32_t bp = bm.ids[id_idx];
          const uint32_t bv = bbody[bp];
          const uint32_t fv = live_body[sp.at + (bp - sp.src)];
          PushMru(ms.rec_ids, ms.nrec_ids, 6, fv);
          if (p.use_cache && !p.cache_patch_only) {
            cache.Put(sp.slot, bv, fv);
            if (copied_id_updates) ++(*copied_id_updates);
          }
          sl.have_bf = true;
          sl.last_b = bv;
          sl.last_f = fv;
          ++id_idx;
        }
      }
    }
  }
  return true;
}

void AddRow(Report* r, const std::string& name, CostKind kind, double value,
            const char* unit) {
  r->rows.push_back({name, kind, value, unit});
}

Report MakePracticalReport(const PracticalScore& s) {
  Report r;
  r.experiment = s.name;
  AddRow(&r, "patches", CostKind::kCount, static_cast<double>(s.patches),
         "count");
  AddRow(&r, "patches_at_id", CostKind::kCount,
         static_cast<double>(s.id_patches), "count");
  AddRow(&r, "hits.tier1", CostKind::kEstimate, static_cast<double>(s.t1_hits),
         "count");
  AddRow(&r, "hits.tier2", CostKind::kEstimate, static_cast<double>(s.t2_hits),
         "count");
  AddRow(&r, "escapes", CostKind::kEstimate, static_cast<double>(s.escapes),
         "count");
  AddRow(&r, "work.copied_id_updates", CostKind::kCount,
         static_cast<double>(s.copied_id_updates), "count");
  AddRow(&r, "work.literal_id_updates", CostKind::kCount,
         static_cast<double>(s.literal_id_updates), "count");
  AddRow(&r, "blocks_with_patches", CostKind::kCount,
         static_cast<double>(s.blocks_with_patches), "count");
  AddRow(&r, "blocks_using_new", CostKind::kEstimate,
         static_cast<double>(s.blocks_using_new), "count");
  AddRow(&r, "blocks_regressed", CostKind::kEstimate,
         static_cast<double>(s.blocks_regressed), "count");
  AddRow(&r, "worst_block_net", CostKind::kEstimate, s.worst_block_net_bytes,
         "bytes");
  AddRow(&r, "baseline_patch_values", CostKind::kModelBits,
         s.baseline_bits / 8.0, "bytes");
  AddRow(&r, "replayed_patch_values", CostKind::kEstimate, s.replay_bits / 8.0,
         "bytes");
  AddRow(&r, "coding_saving", CostKind::kEstimate, s.coding_saving_bytes,
         "bytes");
  AddRow(&r, "hypothetical.mode_signal", CostKind::kEstimate,
         s.mode_signal_bits / 8.0, "bytes");
  AddRow(&r, "hypothetical.framing_change", CostKind::kEstimate,
         static_cast<double>(s.framing_bytes), "bytes");
  AddRow(&r, "net_saving_if_adopted", CostKind::kEstimate, s.net_bytes,
         "bytes");
  if (s.roundtrip_checked) {
    AddRow(&r, "roundtrip_ok", CostKind::kCount, s.roundtrip_ok ? 1.0 : 0.0,
           "count");
    AddRow(&r, "encoded_patch_stream_bytes", CostKind::kEstimate,
           static_cast<double>(s.encoded_patch_stream_bytes), "bytes");
  }
  r.notes.push_back(
      "causal decoder-available estimate: replaces patch_same_delta and "
      "patch_delta only; no base instruction framing; charges 1 mode bit per "
      "coded block with patches plus command-length varint framing delta");
  return r;
}

Report MakePatchScoreReport(const std::string& exp_name, const PatchScore& s,
                            bool format_option) {
  Report r;
  r.experiment = exp_name;
  AddRow(&r, "patches", CostKind::kCount, static_cast<double>(s.patches),
         "count");
  AddRow(&r, "patches_at_id", CostKind::kCount,
         static_cast<double>(s.id_patches), "count");
  for (size_t k = 0; k < s.hits.size(); ++k) {
    AddRow(&r, "hits.rank" + std::to_string(k), CostKind::kEstimate,
           static_cast<double>(s.hits[k]), "count");
  }
  AddRow(&r, "escapes", CostKind::kEstimate, static_cast<double>(s.escapes),
         "count");
  AddRow(&r, "baseline_patch_values", CostKind::kModelBits,
         s.baseline_bits / 8.0, "bytes");
  AddRow(&r, "replayed_patch_values", CostKind::kEstimate, s.replay_bits / 8.0,
         "bytes");
  AddRow(&r, "coding_saving", CostKind::kEstimate, s.coding_saving_bytes,
         "bytes");
  if (!format_option) {
    AddRow(&r, "baseline_reproduced", CostKind::kCount,
           s.baseline_reproduced ? 1.0 : 0.0, "count");
  } else {
    AddRow(&r, "hypothetical.mode_signal", CostKind::kEstimate,
           s.mode_signal_bits / 8.0, "bytes");
    AddRow(&r, "hypothetical.framing_change", CostKind::kEstimate,
           static_cast<double>(s.framing_bytes), "bytes");
    AddRow(&r, "net_saving_if_adopted", CostKind::kEstimate, s.net_bytes,
           "bytes");
  }
  return r;
}

}  // namespace

std::unique_ptr<PatchPredictor> MakeRichTracePredictor() {
  return std::make_unique<RichTracePredictor>();
}

const char* PracticalModeName(PracticalMode mode) {
  switch (mode) {
    case PracticalMode::kNoCache:
      return "practical-nocache";
    case PracticalMode::kPatchOnly:
      return "practical-patchonly";
    case PracticalMode::kTier1:
      return "practical-tier1";
    case PracticalMode::kTier2:
      return "practical-tier2";
    case PracticalMode::kTier2BlockOpt:
      return "practical-tier2-blkopt";
  }
  return "practical-unknown";
}

PracticalScore ScorePracticalPatchValues(const Trace& t, PracticalMode mode,
                                         bool verify_roundtrip,
                                         CausalObserver* observer) {
  const ModeParams p = ParamsFor(mode);
  PracticalScore sc;
  sc.name = PracticalModeName(mode);
  sc.mode = mode;
  sc.roundtrip_checked = verify_roundtrip;
  sc.roundtrip_ok = verify_roundtrip;

  FixedBaseCache cache;
  bool have_block_net = false;

  for (uint32_t bi = 0; bi < t.blocks.size(); ++bi) {
    const Block& blk = t.blocks[bi];
    if (blk.stored) continue;

    uint64_t blk_patches = 0;
    uint64_t blk_id_patches = 0;
    double blk_base_bits = 0.0;
    for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members;
         ++mi) {
      const Member& m = t.members[mi];
      if (m.kind != Kind::kDelta) continue;
      for (uint32_t s = m.first_span; s < m.first_span + m.num_spans; ++s) {
        const Span& sp = t.spans[s];
        if (!sp.copy) continue;
        for (uint32_t pi = sp.first_patch; pi < sp.first_patch + sp.num_patches;
             ++pi) {
          ++blk_patches;
          blk_id_patches += t.patches[pi].at_id;
          blk_base_bits += t.patches[pi].value_bits;
        }
      }
    }
    if (!blk_patches) continue;

    ++sc.blocks_with_patches;
    sc.patches += blk_patches;
    sc.id_patches += blk_id_patches;
    sc.baseline_bits += blk_base_bits;

    CostCoder cc;
    uint64_t bt1 = 0, bt2 = 0, besc = 0, bcid = 0, blid = 0;
    ReplayBlockPractical(t, bi, p, /*use_baseline_mode=*/false, cc, cache,
                         &bt1, &bt2, &besc, &bcid, &blid, observer);

    bool use_baseline = false;
    double chosen_bits = cc.bits;
    if (p.per_block_opt && blk_base_bits < cc.bits) {
      use_baseline = true;
      chosen_bits = blk_base_bits;
      sc.escapes += blk_patches;
    } else {
      ++sc.blocks_using_new;
      sc.t1_hits += bt1;
      sc.t2_hits += bt2;
      sc.escapes += besc;
      sc.copied_id_updates += bcid;
      sc.literal_id_updates += blid;
    }

    sc.replay_bits += chosen_bits;
    sc.mode_signal_bits += 1.0;

    const double est_bits = blk.cmd_model_bits - blk_base_bits + chosen_bits + 1.0;
    const double est_bytes = static_cast<double>(blk.cmd_bytes) +
                             (est_bits - blk.cmd_model_bits) / 8.0;
    const int64_t blk_framing =
        static_cast<int64_t>(VarSize(static_cast<uint64_t>(
            est_bytes > 0.0 ? std::ceil(est_bytes) : 0.0))) -
        static_cast<int64_t>(VarSize(blk.cmd_bytes));
    sc.framing_bytes += blk_framing;

    const double blk_net =
        (blk_base_bits - chosen_bits - 1.0) / 8.0 - static_cast<double>(blk_framing);
    if (blk_net < -1e-9) ++sc.blocks_regressed;
    if (!have_block_net || blk_net < sc.worst_block_net_bytes) {
      sc.worst_block_net_bytes = blk_net;
      have_block_net = true;
    }

    if (verify_roundtrip) {
      std::vector<uint8_t> encoded;
      {
        RangeEncoder rc(encoded);
        EncCoder enc(rc);
        ReplayBlockPractical(t, bi, p, use_baseline, enc, cache, nullptr,
                             nullptr, nullptr, nullptr, nullptr, nullptr);
        rc.Flush();
      }
      sc.encoded_patch_stream_bytes += encoded.size();
      DecCoder dec(encoded.data(), encoded.size());
      const bool ok = ReplayBlockPractical(
          t, bi, p, use_baseline, dec, cache, nullptr, nullptr, nullptr,
          nullptr, nullptr, nullptr);
      if (!ok || dec.rc.exhausted() || dec.rc.consumed_size() != encoded.size()) {
        sc.roundtrip_ok = false;
      }
    }
  }

  sc.coding_saving_bytes = (sc.baseline_bits - sc.replay_bits) / 8.0;
  sc.net_bytes = sc.coding_saving_bytes - sc.mode_signal_bits / 8.0 -
                 static_cast<double>(sc.framing_bytes);
  return sc;
}

OptimisticBounds ScoreOptimisticBounds(const Trace& t) {
  OptimisticBounds ob;

  // Oracle bound 2 computes an optimistic upper bound on causal prediction +
  // coding using:
  //   - unbounded per-member and per-block maps;
  //   - base instruction framing (word_in_inst context, unavailable in
  //     pack_bulk.cpp);
  //   - wide Tier-1, Tier-2, next-remapped, and preceding-word candidates;
  //   - per-member empirical binary entropy for candidate hit/miss decisions
  //     (zero distribution transmission cost) and per-block empirical order-0
  //     entropy for escaped deltas (zero distribution cost), plus oracle
  //     per-block min(baseline, oracle) with zero mode signalling.
  auto binary_entropy = [](uint64_t ones, uint64_t total) -> double {
    if (ones == 0 || ones == total) return 0.0;
    const double p = static_cast<double>(ones) / static_cast<double>(total);
    return -static_cast<double>(ones) * std::log2(p) -
           static_cast<double>(total - ones) * std::log2(1.0 - p);
  };

  for (uint32_t bi = 0; bi < t.blocks.size(); ++bi) {
    const Block& blk = t.blocks[bi];
    if (blk.stored) continue;

    double blk_base_bits = 0.0;
    uint64_t blk_patches = 0;
    double blk_decision_bits = 0.0;
    std::map<uint32_t, uint64_t> blk_esc_hist[2];
    uint64_t blk_esc_tot[2] = {0, 0};

    std::unordered_map<uint64_t, uint32_t> blk_map;
    for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members;
         ++mi) {
      const Member& m = t.members[mi];
      if (m.kind != Kind::kDelta) continue;
      const uint32_t* body =
          reinterpret_cast<const uint32_t*>(t.modules[m.module].data()) + 5;
      std::vector<std::vector<uint32_t>> slot_maps(m.num_bases);
      for (uint32_t b = 0; b < m.num_bases; ++b) {
        if (t.bases[m.first_base + b].remap) {
          detail::BuildRemapTable(t, m.first_base + b, &slot_maps[b]);
        }
      }

      std::unordered_map<uint64_t, uint32_t> umap;
      std::unordered_map<uint64_t, uint32_t> mapped_map;
      struct SlotHist {
        uint32_t pdelta = 0;
        uint32_t deltas[8] = {};
        uint8_t ndeltas = 0;
        uint32_t raw_deltas[4] = {};
        uint8_t nraw = 0;
        bool have_bf = false;
        uint32_t last_b = 0;
        uint32_t last_f = 0;
      };
      std::vector<SlotHist> sh(m.num_bases);
      uint32_t mem_deltas[8] = {};
      uint8_t nmem_deltas = 0;
      uint32_t rec_actuals[8] = {};
      uint8_t nrec_actuals = 0;
      uint32_t rec_ids[12] = {};
      uint8_t nrec_ids = 0;
      uint32_t lit_ids[8] = {};
      uint8_t nlit_ids = 0;
      uint32_t last_actual = 0;
      bool have_last = false;

      // Per-member binary decision counters: (ctx = at_id + 2*wi_bucket, src)
      // and per-member Tier-2 index histogram.
      std::map<uint32_t, std::pair<uint64_t, uint64_t>> mem_bin;  // (ones, tot)
      std::map<uint32_t, uint64_t> mem_t2_idx;
      uint64_t mem_t2_tot = 0;

      for (uint32_t s = m.first_span; s < m.first_span + m.num_spans; ++s) {
        const Span& sp = t.spans[s];
        if (!sp.copy) {
          std::vector<uint32_t> lids;
          uint32_t dummy = 0;
          bulk::ScanRange(reinterpret_cast<const uint8_t*>(body), sp.at, sp.len,
                          &lids, &dummy);
          for (uint32_t pos : lids) {
            PushMru(rec_ids, nrec_ids, 12, body[pos]);
            PushMru(lit_ids, nlit_ids, 8, body[pos]);
          }
          continue;
        }
        const Base& base = t.bases[m.first_base + sp.slot];
        const Member& bm = t.members[base.member];
        const uint32_t* bbody =
            reinterpret_cast<const uint32_t*>(t.modules[bm.module].data()) + 5;
        const auto& smap = slot_maps[sp.slot];
        auto& sl = sh[sp.slot];
        uint32_t id_idx = sp.ib;

        for (uint32_t pi = sp.first_patch; pi < sp.first_patch + sp.num_patches;
             ++pi) {
          const Patch& pt = t.patches[pi];
          while (id_idx < sp.ie && bm.ids[id_idx] < sp.src + pt.off) {
            const uint32_t bp = bm.ids[id_idx];
            const uint32_t bv = bbody[bp];
            const uint32_t fv = body[sp.at + (bp - sp.src)];
            PushMru(rec_ids, nrec_ids, 12, fv);
            umap[(uint64_t{base.member} << 32) | bv] = fv;
            sl.have_bf = true;
            sl.last_b = bv;
            sl.last_f = fv;
            ++id_idx;
          }

          ++ob.patches;
          ++blk_patches;
          ob.baseline_bits += pt.value_bits;
          blk_base_bits += pt.value_bits;

          uint32_t wi_bucket = 3;
          {
            const uint32_t sp_pos = sp.src + pt.off;
            const auto it = std::upper_bound(bm.inst_begin.begin(),
                                             bm.inst_begin.end(), sp_pos);
            const uint32_t ib = it == bm.inst_begin.begin() ? 0 : *(it - 1);
            const uint32_t wi = sp_pos - ib;
            wi_bucket = wi < 3 ? wi : 3;
          }
          const uint32_t ctx = (pt.at_id ? 1u : 0u) + 2u * wi_bucket;

          const bool has_nonid_remap = !pt.at_id && !smap.empty() &&
                                       pt.base_word < smap.size() &&
                                       smap[pt.base_word] != pt.base_word;
          const uint32_t nonid_remapped =
              has_nonid_remap ? smap[pt.base_word] : pt.mapped;

          // Tier-1 high-confidence candidates
          std::vector<std::pair<uint32_t, uint32_t>> t1;
          auto add_t1 = [&](uint32_t v, uint32_t src) {
            if (v == pt.mapped) return;
            for (const auto& kv : t1) {
              if (kv.first == v) return;
            }
            t1.push_back({v, src});
          };

          const uint64_t key = (uint64_t{base.member} << 32) | pt.base_word;
          if (has_nonid_remap) add_t1(nonid_remapped, 0);
          auto it_u = umap.find(key);
          const bool got_u = it_u != umap.end() && it_u->second != pt.mapped;
          const bool got_s = sl.pdelta != 0;
          if (got_u && got_s && it_u->second == pt.mapped + sl.pdelta) {
            add_t1(it_u->second, 1);
          } else {
            if (got_u) add_t1(it_u->second, 2);
            if (got_s) add_t1(pt.mapped + sl.pdelta, 3);
          }

          bool have_interp = false;
          uint32_t interp_v = 0;
          for (uint32_t d = 1; d <= 8; ++d) {
            auto i1 = umap.find((uint64_t{base.member} << 32) | (pt.base_word - d));
            if (i1 != umap.end()) {
              interp_v = i1->second + d;
              have_interp = true;
              add_t1(interp_v, d == 1 ? 4 : 5);
              break;
            }
            auto i2 = umap.find((uint64_t{base.member} << 32) | (pt.base_word + d));
            if (i2 != umap.end()) {
              interp_v = i2->second - d;
              have_interp = true;
              add_t1(interp_v, d == 1 ? 4 : 5);
              break;
            }
          }

          // Wide Tier-2 candidates (unbounded maps, next-remapped, neighbors)
          std::vector<uint32_t> t2;
          auto add_t2 = [&](uint32_t v) {
            if (v == pt.mapped) return;
            for (const auto& kv : t1) {
              if (kv.first == v) return;
            }
            if (std::find(t2.begin(), t2.end(), v) != t2.end()) return;
            t2.push_back(v);
          };
          if (sl.have_bf) add_t2(sl.last_f + (pt.base_word - sl.last_b));
          if (sl.nraw > 0) add_t2(pt.base_word + sl.raw_deltas[0]);
          for (uint8_t k = 1; k < sl.ndeltas; ++k) add_t2(pt.mapped + sl.deltas[k]);
          for (uint8_t k = 0; k < std::min<uint8_t>(nmem_deltas, 4); ++k) {
            add_t2(pt.mapped + mem_deltas[k]);
          }
          auto it_mm = mapped_map.find((uint64_t{base.member} << 32) | pt.mapped);
          if (it_mm != mapped_map.end()) add_t2(it_mm->second);
          auto it_bm = blk_map.find(key);
          if (it_bm != blk_map.end()) add_t2(it_bm->second);
          if (have_last) {
            add_t2(last_actual + 1);
            add_t2(last_actual);
            add_t2(last_actual - 1);
          }
          if (nrec_ids > 0) add_t2(rec_ids[0] + 1);
          for (uint8_t k = 1; k < std::min<uint8_t>(nrec_actuals, 6); ++k) {
            add_t2(rec_actuals[k]);
          }
          for (uint8_t k = 0; k < std::min<uint8_t>(nrec_ids, 8); ++k) {
            add_t2(rec_ids[k]);
          }
          for (uint8_t k = 0; k < std::min<uint8_t>(nlit_ids, 6); ++k) {
            add_t2(lit_ids[k]);
          }
          {
            uint32_t ni = id_idx;
            while (ni < sp.ie && bm.ids[ni] <= sp.src + pt.off) ++ni;
            if (ni < sp.ie) {
              const uint32_t nb = bbody[bm.ids[ni]];
              const uint32_t nm =
                  (!smap.empty() && nb < smap.size()) ? smap[nb] : nb;
              add_t2(nm - (nb - pt.base_word));
            }
          }
          const uint32_t dst = sp.at + pt.off;
          for (uint32_t k = 1; k <= 8 && k <= dst; ++k) add_t2(body[dst - k]);

          bool hit = false;
          for (const auto& kv : t1) {
            const bool b = (kv.first == pt.actual);
            auto& entry = mem_bin[(ctx << 4) | kv.second];
            entry.first += b ? 1 : 0;
            entry.second += 1;
            if (b) {
              hit = true;
              break;
            }
          }
          if (!hit && !t2.empty()) {
            size_t found = t2.size();
            for (size_t k = 0; k < t2.size(); ++k) {
              if (t2[k] == pt.actual) {
                found = k;
                break;
              }
            }
            const bool b = found < t2.size();
            auto& entry = mem_bin[(ctx << 4) | 15u];
            entry.first += b ? 1 : 0;
            entry.second += 1;
            if (b) {
              ++mem_t2_idx[static_cast<uint32_t>(found)];
              ++mem_t2_tot;
              hit = true;
            }
          }
          if (hit) {
            ++ob.rich_hits;
          } else {
            ++ob.rich_escapes;
            uint32_t anchor = pt.mapped;
            if (!pt.at_id && has_nonid_remap) anchor = nonid_remapped;
            else if (pt.at_id && have_interp) anchor = interp_v;
            const uint32_t zz =
                bulk::ZigZag(static_cast<int32_t>(pt.actual - anchor));
            const int ectx = pt.at_id ? 0 : 1;
            ++blk_esc_hist[ectx][zz];
            ++blk_esc_tot[ectx];
          }

          // Causal updates
          const uint32_t delta = pt.actual - pt.mapped;
          const uint32_t raw_delta = pt.actual - pt.base_word;
          sl.pdelta = delta;
          PushMru(sl.deltas, sl.ndeltas, 8, delta);
          PushMru(sl.raw_deltas, sl.nraw, 4, raw_delta);
          PushMru(mem_deltas, nmem_deltas, 8, delta);
          PushMru(rec_actuals, nrec_actuals, 8, pt.actual);
          umap[key] = pt.actual;
          mapped_map[(uint64_t{base.member} << 32) | pt.mapped] = pt.actual;
          if (pt.at_id || has_nonid_remap) {
            sl.have_bf = true;
            sl.last_b = pt.base_word;
            sl.last_f = pt.actual;
          }
          last_actual = pt.actual;
          have_last = true;
        }
        while (id_idx < sp.ie) {
          const uint32_t bp = bm.ids[id_idx];
          const uint32_t bv = bbody[bp];
          const uint32_t fv = body[sp.at + (bp - sp.src)];
          PushMru(rec_ids, nrec_ids, 12, fv);
          umap[(uint64_t{base.member} << 32) | bv] = fv;
          sl.have_bf = true;
          sl.last_b = bv;
          sl.last_f = fv;
          ++id_idx;
        }
      }
      for (const auto& kv : umap) blk_map[kv.first] = kv.second;

      // Accumulate per-member decision entropy.
      for (const auto& kv : mem_bin) {
        blk_decision_bits += binary_entropy(kv.second.first, kv.second.second);
      }
      if (mem_t2_tot > 0) {
        for (const auto& kv : mem_t2_idx) {
          const double p =
              static_cast<double>(kv.second) / static_cast<double>(mem_t2_tot);
          blk_decision_bits += -static_cast<double>(kv.second) * std::log2(p);
        }
      }
    }

    if (!blk_patches) continue;

    // Accumulate per-block escape empirical order-0 entropy.
    double blk_esc_bits = 0.0;
    for (int ectx = 0; ectx < 2; ++ectx) {
      if (!blk_esc_tot[ectx]) continue;
      for (const auto& kv : blk_esc_hist[ectx]) {
        const double p = static_cast<double>(kv.second) /
                         static_cast<double>(blk_esc_tot[ectx]);
        blk_esc_bits += -static_cast<double>(kv.second) * std::log2(p);
      }
    }

    // Bound 1: zero patch-value bits.
    {
      const double est_bits = blk.cmd_model_bits - blk_base_bits;
      const double est_bytes = static_cast<double>(blk.cmd_bytes) +
                               (est_bits - blk.cmd_model_bits) / 8.0;
      ob.zero_val_framing_bytes +=
          static_cast<int64_t>(VarSize(static_cast<uint64_t>(
              est_bytes > 0.0 ? std::ceil(est_bytes) : 0.0))) -
          static_cast<int64_t>(VarSize(blk.cmd_bytes));
    }

    // Bound 2: optimistic per-member decision + per-block escape empirical
    // entropy (oracle per-block best-of-two, zero mode bit, zero table cost).
    {
      const double chosen =
          std::min(blk_base_bits, blk_decision_bits + blk_esc_bits);
      ob.rich_static_bits += chosen;
      const double est_bits = blk.cmd_model_bits - blk_base_bits + chosen;
      const double est_bytes = static_cast<double>(blk.cmd_bytes) +
                               (est_bits - blk.cmd_model_bits) / 8.0;
      ob.rich_static_framing_bytes +=
          static_cast<int64_t>(VarSize(static_cast<uint64_t>(
              est_bytes > 0.0 ? std::ceil(est_bytes) : 0.0))) -
          static_cast<int64_t>(VarSize(blk.cmd_bytes));
    }
  }

  ob.zero_val_net_bytes =
      ob.baseline_bits / 8.0 - static_cast<double>(ob.zero_val_framing_bytes);
  ob.rich_static_net_bytes =
      (ob.baseline_bits - ob.rich_static_bits) / 8.0 -
      static_cast<double>(ob.rich_static_framing_bytes);
  return ob;
}

std::vector<Report> RunPatchValueSuite(const Trace& t, bool verify_roundtrip) {
  std::vector<Report> out;
  {
    auto p = MakeNullPredictor();
    PatchScoreOptions opts;
    opts.as_format_option = false;
    out.push_back(MakePatchScoreReport("patch-null",
                                       ScorePatchValues(t, *p, opts), false));
  }
  {
    auto p = MakeLearnedMapPredictor();
    out.push_back(MakePatchScoreReport("patch-learned",
                                       ScorePatchValues(t, *p), true));
  }
  {
    auto p = MakeRichTracePredictor();
    out.push_back(MakePatchScoreReport("patch-rich-trace",
                                       ScorePatchValues(t, *p), true));
  }
  for (PracticalMode m : {PracticalMode::kNoCache, PracticalMode::kPatchOnly,
                          PracticalMode::kTier1, PracticalMode::kTier2,
                          PracticalMode::kTier2BlockOpt}) {
    out.push_back(
        MakePracticalReport(ScorePracticalPatchValues(t, m, verify_roundtrip)));
  }
  {
    const OptimisticBounds ob = ScoreOptimisticBounds(t);
    Report r;
    r.experiment = "oracle-bounds";
    AddRow(&r, "patches", CostKind::kCount, static_cast<double>(ob.patches),
           "count");
    AddRow(&r, "baseline_patch_values", CostKind::kModelBits,
           ob.baseline_bits / 8.0, "bytes");
    AddRow(&r, "oracle.zero_val_framing", CostKind::kOracle,
           static_cast<double>(ob.zero_val_framing_bytes), "bytes");
    AddRow(&r, "oracle.zero_val_ceiling", CostKind::kOracle,
           ob.zero_val_net_bytes, "bytes");
    AddRow(&r, "oracle.rich_hits", CostKind::kOracle,
           static_cast<double>(ob.rich_hits), "count");
    AddRow(&r, "oracle.rich_escapes", CostKind::kOracle,
           static_cast<double>(ob.rich_escapes), "count");
    AddRow(&r, "oracle.rich_static_bytes", CostKind::kOracle,
           ob.rich_static_bits / 8.0, "bytes");
    AddRow(&r, "oracle.rich_static_framing", CostKind::kOracle,
           static_cast<double>(ob.rich_static_framing_bytes), "bytes");
    AddRow(&r, "oracle.rich_static_net", CostKind::kOracle,
           ob.rich_static_net_bytes, "bytes");
    r.notes.push_back(
        "oracle bounds (not achievable by a practical decoder): "
        "zero_val_ceiling assumes 0 bits per patch value; rich_static uses "
        "unbounded member/block maps, base instruction framing, per-member "
        "binary decision entropy and per-block escape empirical order-0 "
        "entropy with zero distribution cost and oracle per-block best-of-two "
        "with zero mode signalling");
    out.push_back(std::move(r));
  }
  return out;
}

}  // namespace patch_exp
}  // namespace arixv_trace

// Tier 1 has no literal dependency. Visit inherited ID sites in source
// order, making each final value available only after decoding its patch.
namespace arixv_trace {
namespace joint {
struct Values::State {
  patch_exp::PracticalModels models{};
  patch_exp::MemberCausalState history;
  patch_exp::FixedBaseCache cache;
  uint32_t member = kNone;

  template <class C>
  void Code(C& coder, const Copy& copy, const pos::SpanInput& in, Patches& patches) {
    const auto params = patch_exp::ParamsFor(patch_exp::PracticalMode::kTier1);
    if (member != copy.member) {
      member = copy.member;
      history.Reset(copy.slots);
      cache.Clear();
    }
    auto& slot = history.slots[copy.slot];
    size_t site = 0;
    auto observe = [&](uint32_t until) {
      while (site < in.sites.size() && in.sites[site].rel < until) {
        const auto& id = in.sites[site++];
        cache.Put(copy.slot, id.base_value, id.mapped);
        slot.have_bf = true;
        slot.last_b = id.base_value;
        slot.last_f = id.mapped;
      }
    };
    patches.values.resize(patches.offsets.size());
    for (size_t i = 0; i < patches.offsets.size(); ++i) {
      const uint32_t off = patches.offsets[i];
      observe(off);
      const bool at_id = site < in.sites.size() && in.sites[site].rel == off;
      uint32_t base;
      std::memcpy(&base, copy.source + 4ull * off, 4);
      const uint32_t mapped = at_id ? in.sites[site++].mapped : base;
      const auto plan = patch_exp::BuildCandidates(
          params, models, cache, history, copy.slot, base, mapped, at_id, copy.map);
      const uint32_t actual = patch_exp::CodePracticalPatch(
          coder, models, plan, at_id, C::kEncoding ? patches.values[i] : 0);
      patches.values[i] = actual;
      patch_exp::UpdateCausalAfterPatch(params, cache, history, copy.slot, base,
                                       mapped, at_id, plan.has_nonid_remap, actual);
    }
    observe(copy.len);
  }
};

Values::Values() : state_(new State) {}
Values::~Values() = default;
void Values::Encode(arixv::RangeEncoder& rc, const Copy& copy,
                    const pos::SpanInput& in, Patches& patches) {
  patch_exp::EncCoder c(rc);
  state_->Code(c, copy, in, patches);
}
void Values::Decode(arixv::RangeDecoder& rc, const Copy& copy,
                    const pos::SpanInput& in, Patches& patches) {
  // Use the caller's range state, including every preceding command.
  struct Reader {
    enum { kEncoding = false };
    arixv::RangeDecoder& rc;
    int Bit(arixv::Prob& p, int) { return rc.DecodeBit(p); }
    int Direct(int) { return rc.DecodeBitDirect(); }
  } c{rc};
  state_->Code(c, copy, in, patches);
}
}  // namespace joint
}  // namespace arixv_trace

// Tier 1, one inherited site or patch at a time, for the span-local map
// experiment (docs/development/arxp-span-local-map.md). With no alternative
// and the table value as `mapped`, the calls reproduce Values exactly.
namespace arixv_trace {
namespace joint {
struct SiteValues::State {
  patch_exp::PracticalModels models{};
  patch_exp::MemberCausalState history;
  patch_exp::FixedBaseCache cache;
  const patch_exp::ModeParams params =
      patch_exp::ParamsFor(patch_exp::PracticalMode::kTier1);
  uint64_t* hits = nullptr;

  template <class C>
  uint32_t Code(C& coder, const Words& map, uint32_t slot, uint32_t base,
                uint32_t mapped, bool at_id, uint32_t alt, uint32_t actual) {
    auto plan = patch_exp::BuildCandidates(params, models, cache, history, slot,
                                           base, mapped, at_id, map);
    if (alt != kNone && alt != mapped) {
      bool dup = false;
      for (size_t k = 0; k < plan.nt1; ++k) dup |= plan.t1_vals[k] == alt;
      if (!dup) {
        const size_t n = std::min<size_t>(plan.nt1, 7);
        for (size_t k = n; k > 0; --k) {
          plan.t1_vals[k] = plan.t1_vals[k - 1];
          plan.t1_srcs[k] = plan.t1_srcs[k - 1];
        }
        plan.t1_vals[0] = alt;
        plan.t1_srcs[0] = 6;
        plan.nt1 = n + 1;
      }
    }
    const uint32_t v =
        patch_exp::CodePracticalPatch(coder, models, plan, at_id, actual);
    if (hits) {
      size_t src = 7;
      for (size_t k = 0; k < plan.nt1; ++k)
        if (plan.t1_vals[k] == v) {
          src = plan.t1_srcs[k];
          break;
        }
      ++hits[(at_id ? 8 : 0) + src];
    }
    patch_exp::UpdateCausalAfterPatch(params, cache, history, slot, base,
                                      mapped, at_id, plan.has_nonid_remap, v);
    return v;
  }
};
SiteValues::SiteValues() : state_(new State) {}
SiteValues::~SiteValues() = default;
void SiteValues::SetHitCounter(uint64_t* hits) { state_->hits = hits; }
void SiteValues::BeginMember(uint32_t slots) {
  state_->history.Reset(slots);
  state_->cache.Clear();
}
void SiteValues::Observe(uint32_t slot, uint32_t base, uint32_t value) {
  auto& s = *state_;
  s.cache.Put(slot, base, value);
  auto& h = s.history.slots[slot];
  h.have_bf = true;
  h.last_b = base;
  h.last_f = value;
}
uint32_t SiteValues::Encode(arixv::RangeEncoder& rc, const Words& map,
                            uint32_t slot, uint32_t base, uint32_t mapped,
                            bool at_id, uint32_t alt, uint32_t actual,
                            double* bits) {
  patch_exp::EncCoder c(rc);
  const uint32_t v = state_->Code(c, map, slot, base, mapped, at_id, alt, actual);
  if (bits) *bits += c.bits;
  return v;
}
uint32_t SiteValues::Decode(arixv::RangeDecoder& rc, const Words& map,
                            uint32_t slot, uint32_t base, uint32_t mapped,
                            bool at_id, uint32_t alt) {
  struct Reader {
    enum { kEncoding = false };
    arixv::RangeDecoder& rc;
    int Bit(arixv::Prob& p, int) { return rc.DecodeBit(p); }
    int Direct(int) { return rc.DecodeBitDirect(); }
  } c{rc};
  return state_->Code(c, map, slot, base, mapped, at_id, alt, 0);
}
}  // namespace joint
}  // namespace arixv_trace
