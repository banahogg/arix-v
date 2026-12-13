// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
#pragma once
#include <algorithm>
#include <cstring>
#include "arxp_live.h"

namespace arixv_trace::joint {
// Fused decoder for the fixed Hybrid position + Tier-1 value patch stream.
// Bit-for-bit identical to HybridTier1::Decode, with generation-stamped member
// history, single-pass unpatched spans, and lazy Tier-1 candidate evaluation.
class HybridTier1Decoder {
 public:
  bool DecodeSpan(arixv::RangeDecoder& rc, uint32_t member, uint32_t num_slots,
                  uint32_t slot, uint32_t map_size, uint32_t len,
                  const uint32_t* bbody, uint32_t* dst, const uint32_t* b_ids,
                  uint32_t src, uint32_t ib, uint32_t ie, const uint32_t* map,
                  uint32_t slot_map_size) {
    if (member != cur_member_) BeginMember(member, num_slots);
    const uint32_t ns = ie - ib;
    const uint8_t unpatched_tag = gen_;
    const uint8_t hot_tag = static_cast<uint8_t>(gen_ + 1);

    const bool has_hot = slot_has_hot_[slot];
    bool hot = false;
    if (has_hot && ns > 0) {
      const uint8_t* const hm = hm_[slot].data();
      for (uint32_t j = ib; j < ie; ++j) {
        if (hm[bbody[b_ids[j]]] == hot_tag) {
          hot = true;
          break;
        }
      }
    }

    const uint32_t bucket = ns == 0 ? 0 : ns == 1 ? 1 : ns < 4 ? 2
                          : ns < 8 ? 3 : ns < 16 ? 4 : 5;
    const bool has = rc.DecodeBit(has_ctx_[bucket * 2 + (hot ? 1 : 0)]) != 0;
    if (!has) {
      if (ns > 0) {
        if (has_hot) {
          uint8_t* const hm = hm_[slot].data();
          if (map) {
            for (uint32_t j = ib; j < ie; ++j) {
              const uint32_t bp = b_ids[j];
              const uint32_t bv = bbody[bp];
              dst[bp - src] = map[bv];
              hm[bv] = unpatched_tag;
            }
          } else {
            for (uint32_t j = ib; j < ie; ++j) {
              hm[bbody[b_ids[j]]] = unpatched_tag;
            }
          }
          pending_spans_.push_back(
              {slot, map_size, bbody, b_ids, ib, ie, map, false});
        } else {
          if (map) {
            for (uint32_t j = ib; j < ie; ++j) {
              const uint32_t bp = b_ids[j];
              dst[bp - src] = map[bbody[bp]];
            }
          }
          pending_spans_.push_back(
              {slot, map_size, bbody, b_ids, ib, ie, map, true});
        }
      }
      return !rc.exhausted();
    }

    if (!pending_spans_.empty()) FlushPendingSpans();
    auto& hvec = hm_[slot];
    if (hvec.size() < map_size) hvec.resize(map_size, 0);
    uint8_t* const hm = hvec.data();

    ids_.clear();
    const size_t stride = size_t{ns} + 16u;
    if (cold_storage_.size() < stride * 4u) {
      cold_storage_.resize(stride * 4u);
    }
    uint32_t* const cbase[4] = {
        cold_storage_.data(),
        cold_storage_.data() + stride,
        cold_storage_.data() + stride * 2u,
        cold_storage_.data() + stride * 3u,
    };
    uint32_t* c0 = cbase[0];
    uint32_t* c1 = cbase[1];
    uint32_t* c2 = cbase[2];
    uint32_t* c3 = cbase[3];
    const uint32_t* const span_ids = b_ids + ib;

    if (!has_hot) {
      if (map) {
        for (uint32_t i = 0; i < ns; ++i) {
          const uint32_t bp = span_ids[i];
          const uint32_t bv = bbody[bp];
          const uint32_t mv = map[bv];
          dst[bp - src] = mv;
          if (hm[bv] == unpatched_tag) {
            if (mv != bv) *c3++ = i;
            else *c2++ = i;
          } else {
            if (mv != bv) *c1++ = i;
            else *c0++ = i;
          }
        }
      } else {
        for (uint32_t i = 0; i < ns; ++i) {
          const uint32_t bv = bbody[span_ids[i]];
          if (hm[bv] == unpatched_tag) *c2++ = i;
          else *c0++ = i;
        }
      }
    } else {
      int prev = -1;
      if (map) {
        for (uint32_t i = 0; i < ns; ++i) {
          const uint32_t bp = span_ids[i];
          const uint32_t bv = bbody[bp];
          const uint32_t mv = map[bv];
          dst[bp - src] = mv;
          const uint8_t tag = hm[bv];
          if (tag == hot_tag) {
            const uint32_t ctx =
                static_cast<uint32_t>(prev + 1) * 2u + (mv != bv ? 1u : 0u);
            const int b = rc.DecodeBit(flag_[ctx]);
            if (b) ids_.push_back(i);
            prev = b;
          } else if (tag == unpatched_tag) {
            if (mv != bv) *c3++ = i;
            else *c2++ = i;
          } else {
            if (mv != bv) *c1++ = i;
            else *c0++ = i;
          }
        }
      } else {
        for (uint32_t i = 0; i < ns; ++i) {
          const uint32_t bv = bbody[span_ids[i]];
          const uint8_t tag = hm[bv];
          if (tag == hot_tag) {
            const uint32_t ctx = static_cast<uint32_t>(prev + 1) * 2u;
            const int b = rc.DecodeBit(flag_[ctx]);
            if (b) ids_.push_back(i);
            prev = b;
          } else if (tag == unpatched_tag) {
            *c2++ = i;
          } else {
            *c0++ = i;
          }
        }
      }
    }

    uint32_t* const cend[4] = {c0, c1, c2, c3};
    bool any_cold = false;
    for (int cls = 0; cls < 4; ++cls) {
      const uint32_t csz = static_cast<uint32_t>(cend[cls] - cbase[cls]);
      if (csz == 0) continue;
      const uint32_t ncold = bulk::DecU32(rc, cold_[cls]);
      if (ncold) {
        any_cold = true;
        const uint32_t* const cs = cbase[cls];
        uint32_t p = 0;
        for (uint32_t k = 0; k < ncold; ++k) {
          const uint32_t skip = bulk::DecU32(rc, cold_skip_[cls]);
          const uint32_t v = k == 0 ? skip : p + 1 + skip;
          if (v >= csz) return false;
          ids_.push_back(cs[v]);
          p = v;
        }
      }
    }
    if (any_cold && ids_.size() > 1) std::sort(ids_.begin(), ids_.end());

    const uint32_t non_words = len - ns;
    uint32_t nnon = 0;
    if (non_words) {
      nnon = ids_.empty() ? bulk::DecGamma(rc, nnon1_)
                          : bulk::DecU32(rc, nnon_);
    }
    const uint8_t cgen = cache_.Gen();
    const uint32_t slot_xor = slot << 24;
    uint32_t& pdelta = slot_pdelta_[slot];
    uint32_t site = 0;
    const bool fast_id_only = (nnon == 0);
    if (!fast_id_only) {
      offs_.clear();
      non_idx_.clear();
      uint32_t p = 0;
      for (uint32_t k = 0; k < nnon; ++k) {
        const uint32_t skip = bulk::DecU32(rc, nonskip_);
        const uint32_t v = k == 0 ? skip : p + 1 + skip;
        if (v >= non_words) return false;
        non_idx_.push_back(v);
        p = v;
      }
      size_t a = 0, k = 0;
      for (uint32_t j : non_idx_) {
        uint32_t abs_off = src + j + static_cast<uint32_t>(k);
        while (k < ns && span_ids[k] <= abs_off) {
          ++k;
          ++abs_off;
        }
        while (a < ids_.size() && span_ids[ids_[a]] < abs_off) {
          offs_.push_back(span_ids[ids_[a++]] - src);
        }
        offs_.push_back(abs_off - src);
      }
      while (a < ids_.size()) offs_.push_back(span_ids[ids_[a++]] - src);
      for (size_t i = 0; i < offs_.size(); ++i) {
        if (offs_[i] >= len || (i && offs_[i - 1] >= offs_[i])) return false;
      }
    }
    const size_t npatches = fast_id_only ? ids_.size() : offs_.size();
    for (size_t i = 0; i < npatches; ++i) {
      uint32_t off, abs_off, target_site;
      bool at_id;
      if (fast_id_only) {
        target_site = ids_[i];
        abs_off = span_ids[target_site];
        off = abs_off - src;
        at_id = true;
      } else {
        off = offs_[i];
        abs_off = src + off;
        target_site = site;
        while (target_site < ns && span_ids[target_site] < abs_off) {
          ++target_site;
        }
        at_id = (target_site < ns && span_ids[target_site] == abs_off);
      }
      if (site < target_site) {
        if (map) {
          for (; site < target_site; ++site) {
            const uint32_t bv = bbody[span_ids[site]];
            cache_.PutFast(cgen, slot_xor, bv, map[bv]);
            hm[bv] = unpatched_tag;
          }
        } else {
          for (; site < target_site; ++site) {
            const uint32_t bv = bbody[span_ids[site]];
            cache_.PutFast(cgen, slot_xor, bv, bv);
            hm[bv] = unpatched_tag;
          }
        }
      }
      const uint32_t base_word = bbody[abs_off];
      const uint32_t mapped =
          at_id ? (map ? map[base_word] : base_word) : base_word;
      bool has_nonid_remap = false;
      const uint32_t actual = DecodeTier1Value(
          rc, slot, base_word, mapped, at_id, map, slot_map_size, pdelta,
          &has_nonid_remap);
      dst[off] = actual;
      pdelta = actual - mapped;
      if (at_id || has_nonid_remap) {
        cache_.PutFast(cgen, slot_xor, base_word, actual);
      }
      if (at_id) {
        hm[base_word] = hot_tag;
        slot_has_hot_[slot] = true;
        ++site;
      }
    }
    if (site < ns) {
      if (slot_has_hot_[slot]) {
        for (uint32_t s = site; s < ns; ++s) {
          hm[bbody[span_ids[s]]] = unpatched_tag;
        }
        pending_spans_.push_back(
            {slot, map_size, bbody, b_ids, ib + site, ie, map, false});
      } else {
        pending_spans_.push_back(
            {slot, map_size, bbody, b_ids, ib + site, ie, map, true});
      }
    }
    return !rc.exhausted();
  }

 private:
  struct Cache {
    static constexpr uint32_t kEntries = 1024;
    static constexpr uint32_t kMask = kEntries - 1;
    struct Entry {
      uint32_t key = 0;
      uint32_t val = 0;
    };
    Entry table[kEntries]{};
    uint8_t entry_gen[kEntries]{};
    uint8_t gen = 1;
    void Clear() {
      if (++gen == 0) {
        std::memset(entry_gen, 0, sizeof(entry_gen));
        gen = 1;
      }
    }
    uint8_t Gen() const { return gen; }
    static ARIXV_FORCE_INLINE uint32_t Hash(uint32_t k) {
      k ^= k >> 16;
      k *= 0x7feb352du;
      k ^= k >> 15;
      return k;
    }
    ARIXV_FORCE_INLINE void PutFast(uint8_t cgen, uint32_t slot_xor,
                                    uint32_t base_val, uint32_t final_val) {
      const uint32_t k = slot_xor ^ base_val;
      const uint32_t idx = Hash(k) & kMask;
      table[idx] = {k, final_val};
      entry_gen[idx] = cgen;
    }
    ARIXV_FORCE_INLINE bool Get(uint32_t slot, uint32_t base_val,
                                uint32_t* out) const {
      const uint32_t k = (slot << 24) ^ base_val;
      const uint32_t idx = Hash(k) & kMask;
      if (entry_gen[idx] == gen && table[idx].key == k) {
        *out = table[idx].val;
        return true;
      }
      return false;
    }
  };

  struct PendingSpan {
    uint32_t slot;
    uint32_t map_size;
    const uint32_t* bbody;
    const uint32_t* b_ids;
    uint32_t ib;
    uint32_t ie;
    const uint32_t* map;
    bool need_hm;
  };

  ARIXV_NOINLINE void FlushPendingSpans() {
    const uint8_t unpatched_tag = gen_;
    const uint8_t cgen = cache_.Gen();
    for (const PendingSpan& ps : pending_spans_) {
      const uint32_t* const bbody = ps.bbody;
      const uint32_t* const b_ids = ps.b_ids;
      const uint32_t* const map = ps.map;
      const uint32_t slot_xor = ps.slot << 24;
      if (ps.need_hm) {
        auto& hvec = hm_[ps.slot];
        if (hvec.size() < ps.map_size) hvec.resize(ps.map_size, 0);
        uint8_t* const hm = hvec.data();
        if (map) {
          for (uint32_t j = ps.ib; j < ps.ie; ++j) {
            const uint32_t bv = bbody[b_ids[j]];
            hm[bv] = unpatched_tag;
            cache_.PutFast(cgen, slot_xor, bv, map[bv]);
          }
        } else {
          for (uint32_t j = ps.ib; j < ps.ie; ++j) {
            const uint32_t bv = bbody[b_ids[j]];
            hm[bv] = unpatched_tag;
            cache_.PutFast(cgen, slot_xor, bv, bv);
          }
        }
      } else {
        if (map) {
          for (uint32_t j = ps.ib; j < ps.ie; ++j) {
            const uint32_t bv = bbody[b_ids[j]];
            cache_.PutFast(cgen, slot_xor, bv, map[bv]);
          }
        } else {
          for (uint32_t j = ps.ib; j < ps.ie; ++j) {
            const uint32_t bv = bbody[b_ids[j]];
            cache_.PutFast(cgen, slot_xor, bv, bv);
          }
        }
      }
    }
    pending_spans_.clear();
  }

  ARIXV_NOINLINE void BeginMember(uint32_t member, uint32_t num_slots) {
    cur_member_ = member;
    pending_spans_.clear();
    cache_.Clear();
    if (gen_ >= 254) {
      for (auto& h : hm_) std::fill(h.begin(), h.end(), uint8_t{0});
      gen_ = 2;
    } else {
      gen_ = static_cast<uint8_t>(gen_ + 2);
    }
    for (uint32_t s = 0; s < num_slots; ++s) {
      slot_pdelta_[s] = 0;
      slot_has_hot_[s] = false;
    }
  }

  ARIXV_NOINLINE static uint32_t DecNonZeroFull(arixv::RangeDecoder& rc,
                                                bulk::FullU32Model& m) {
    if (!rc.DecodeBit(m.is_high)) return bulk::DecGamma(rc, m.lo);
    uint32_t out = 0x80000000u;
    for (int b = 30; b >= 0; --b) {
      out |= static_cast<uint32_t>(rc.DecodeBitDirect()) << b;
    }
    return out;
  }

  ARIXV_NOINLINE uint32_t DecodeTier1Value(
      arixv::RangeDecoder& rc, uint32_t slot, uint32_t base_word,
      uint32_t mapped, bool at_id, const uint32_t* map, uint32_t map_size,
      uint32_t pdelta, bool* has_nonid_remap_out) {
    const int id_ctx = at_id ? 1 : 0;
    uint32_t tested[4];
    int ntested = 0;
    auto seen = [&](uint32_t v) -> bool {
      for (int i = 0; i < ntested; ++i)
        if (tested[i] == v) return true;
      return false;
    };

    const bool has_nonid_remap =
        !at_id && map != nullptr && base_word < map_size &&
        map[base_word] != base_word;
    *has_nonid_remap_out = has_nonid_remap;
    const uint32_t nonid_remapped = has_nonid_remap ? map[base_word] : mapped;
    if (has_nonid_remap) {
      if (rc.DecodeBit(t1_prob_[0][0])) return nonid_remapped;
      tested[ntested++] = nonid_remapped;
    }

    uint32_t lv = 0;
    const bool got_learned = cache_.Get(slot, base_word, &lv) && lv != mapped;
    const bool got_same = pdelta != 0;
    const uint32_t sv = mapped + pdelta;
    if (got_learned && got_same && lv == sv) {
      if (!seen(lv)) {
        if (rc.DecodeBit(t1_prob_[id_ctx][1])) return lv;
        tested[ntested++] = lv;
      }
    } else {
      const bool same_first =
          t1_prob_[id_ctx][3].value() < t1_prob_[id_ctx][2].value();
      if (same_first) {
        if (got_same && !seen(sv)) {
          if (rc.DecodeBit(t1_prob_[id_ctx][3])) return sv;
          tested[ntested++] = sv;
        }
        if (got_learned && !seen(lv)) {
          if (rc.DecodeBit(t1_prob_[id_ctx][2])) return lv;
          tested[ntested++] = lv;
        }
      } else {
        if (got_learned && !seen(lv)) {
          if (rc.DecodeBit(t1_prob_[id_ctx][2])) return lv;
          tested[ntested++] = lv;
        }
        if (got_same && !seen(sv)) {
          if (rc.DecodeBit(t1_prob_[id_ctx][3])) return sv;
          tested[ntested++] = sv;
        }
      }
    }

    bool have_interp = false;
    uint32_t interp_v = 0;
    uint32_t iv = 0;
    if (cache_.Get(slot, base_word - 1, &iv)) {
      interp_v = iv + 1;
      have_interp = true;
      if (interp_v != mapped && !seen(interp_v)) {
        if (rc.DecodeBit(t1_prob_[id_ctx][4])) return interp_v;
      }
    } else if (cache_.Get(slot, base_word + 1, &iv)) {
      interp_v = iv - 1;
      have_interp = true;
      if (interp_v != mapped && !seen(interp_v)) {
        if (rc.DecodeBit(t1_prob_[id_ctx][4])) return interp_v;
      }
    }
    if (!have_interp) {
      for (uint32_t d = 2; d <= 4; ++d) {
        if (cache_.Get(slot, base_word - d, &iv)) {
          interp_v = iv + d;
          have_interp = true;
          break;
        }
        if (cache_.Get(slot, base_word + d, &iv)) {
          interp_v = iv - d;
          have_interp = true;
          break;
        }
      }
      if (have_interp && interp_v != mapped && !seen(interp_v)) {
        if (rc.DecodeBit(t1_prob_[id_ctx][5])) return interp_v;
      }
    }

    const uint32_t anchor =
        (!at_id && has_nonid_remap) ? nonid_remapped
        : (at_id && have_interp)    ? interp_v
                                    : mapped;
    const int esc_ctx = at_id ? 0 : 1;
    const int neg = rc.DecodeBit(esc_sign_[esc_ctx]);
    const uint32_t mag = DecNonZeroFull(rc, esc_model_[esc_ctx]);
    return anchor + (neg ? (0u - mag) : mag);
  }

  arixv::Prob has_ctx_[12]{};
  arixv::Prob flag_[6]{};
  bulk::GammaModel cold_[4]{}, cold_skip_[4]{};
  bulk::GammaModel nnon_{}, nnon1_{}, nonskip_{};
  arixv::Prob t1_prob_[2][6]{};
  bulk::FullU32Model esc_model_[2]{};
  arixv::Prob esc_sign_[2]{};
  Cache cache_;
  uint32_t cur_member_ = kNone;
  uint8_t gen_ = 2;
  uint32_t slot_pdelta_[bulk::kMaxBases]{};
  bool slot_has_hot_[bulk::kMaxBases]{};
  std::vector<uint8_t> hm_[bulk::kMaxBases];
  std::vector<PendingSpan> pending_spans_;
  std::vector<uint32_t> ids_, cold_storage_, non_idx_, offs_;
};


inline bool DecodeSpans(arixv::RangeDecoder& rc, bulk::Models& md,
                        HybridTier1Decoder* patches, rctx::MemberView& v,
                        uint32_t* body, const uint32_t* const* map_ptrs,
                        const uint32_t* map_sizes,
                        std::vector<rctx::SpanView>& spans,
                        std::vector<std::pair<uint32_t, uint32_t>>& ranges,
                        uint32_t& literals, uint32_t& copy_id_count) {
  using namespace bulk;
  const auto* bases = v.bases;
  const auto nb = v.num_bases;
  uint32_t expected[kMaxBases] = {};
  uint32_t id_cursor[kMaxBases] = {};
  uint32_t slot = 0, prev = 0;
  spans.clear();
  ranges.clear();
  for (uint32_t pos = 0; pos < v.body_words;) {
    prev = rc.DecodeBit(md.span_is_copy[prev]);
    if (prev && nb > 1 && rc.DecodeBit(md.switch_base))
      slot = DecU32(rc, md.base_slot);
    auto count = DecGamma(rc, md.span_len[prev]);
    if (slot >= nb || !count || count > v.body_words - pos) return false;
    if (!prev) {
      spans.push_back({false, false, pos, count});
      literals += count;
    } else {
      auto src = expected[slot];
      if (!rc.DecodeBit(md.src_is_expected))
        src += uint32_t(UnZigZag(DecFull(rc, md.src_delta)));
      auto& b = bases[slot];
      if (uint64_t(src) + count > b.body_words) return false;
      expected[slot] = src + count;
      auto dst = body + pos;
      std::memcpy(dst, b.body + src, 4ull * count);
      uint32_t ib = 0, ie = 0;
      if (b.num_ids) {
        const uint32_t* ip = b.ids;
        const uint32_t nids = b.num_ids;
        uint32_t idx = id_cursor[slot];
        if (idx > 0 && ip[idx - 1] >= src) {
          idx = static_cast<uint32_t>(std::lower_bound(ip, ip + idx, src) -
                                      ip);
        } else if (idx < nids && ip[idx] < src) {
          if (idx + 8 < nids && ip[idx + 8] < src) {
            idx = static_cast<uint32_t>(
                std::lower_bound(ip + idx + 8, ip + nids, src) - ip);
          } else {
            while (idx < nids && ip[idx] < src) ++idx;
          }
        }
        ib = idx;
        const uint32_t end_src = src + count;
        if (idx + 16 < nids && ip[idx + 16] < end_src) {
          ie = static_cast<uint32_t>(
              std::lower_bound(ip + idx + 16, ip + nids, end_src) - ip);
        } else {
          while (idx < nids && ip[idx] < end_src) ++idx;
          ie = idx;
        }
        id_cursor[slot] = ie;
        copy_id_count += ie - ib;
      }
      if (!patches->DecodeSpan(rc, v.member, nb, slot, b.map_size, count,
                               b.body, dst, b.ids, src, ib, ie,
                               map_ptrs[slot], map_sizes[slot]))
        return false;
      spans.push_back({true, true, pos, count, slot, src, dst});
      ranges.emplace_back(ib, ie);
    }
    pos += count;
  }
  v.spans = spans.data();
  v.num_spans = spans.size();
  return true;
}

template <typename Job>
void PublishShared(Job& j, bool need_shared_distinct, bool need_shared_starts) {
  std::vector<uint64_t> seen_buf;
  Words distinct_scratch;
  if (need_shared_distinct) j.own_distinct.resize(j.own.size());
  if (need_shared_starts) j.own_starts.resize(j.own.size());
  for (size_t k = 0; k < j.own.size(); ++k) {
    bulk::PublishStage1(&j.own[k], &j.scans[k]);
    if (need_shared_distinct && j.own[k].indexed) {
      BuildDistinctIds(j.own[k], j.own_distinct[k], seen_buf,
                       distinct_scratch);
      if (need_shared_starts) {
        const uint32_t* w =
            reinterpret_cast<const uint32_t*>(j.own[k].bytes) + 5;
        const uint32_t bw = static_cast<uint32_t>(j.own[k].size / 4 - 5);
        auto& st = j.own_starts[k];
        st.reserve(bw / 4 + 16);
        for (uint32_t p = 0; p < bw;) {
          const uint32_t wc = w[p] >> 16;
          if (wc - 1u >= bw - p) break;
          st.push_back(p);
          p += wc;
        }
      }
    }
  }
}

template <typename Directory>
std::vector<size_t> Stage2Order(const Directory& d) {
  const size_t n_s2 = d.lengths.size() - d.s1;
  std::vector<size_t> s2_order(n_s2);
  for (size_t i = 0; i < n_s2; ++i) s2_order[i] = d.s1 + i;
  std::stable_sort(s2_order.begin(), s2_order.end(), [&](size_t a, size_t b) {
    return d.lengths[a] > d.lengths[b];
  });
  return s2_order;
}
}  // namespace arixv_trace::joint
