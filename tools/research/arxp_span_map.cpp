// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
// RESEARCH ONLY: span-local ID mapping on the rich-local patch stream
// (docs/development/arxp-span-local-map.md). Trusted, self-generated
// inputs only; no input hardening beyond what the round trip needs.
//
// One coder per coded block replaces the hybrid positions + Tier 1 values
// of each copy span. It walks the span in word order and decides, at each
// inherited ID site, whether the final word deviates from a local
// prediction, so the position contexts can use every final word already
// decoded in the span:
//
//  * The prediction is the remap table, except (with `repeat`) at a site
//    whose base value occurred earlier in the same span: there it is the
//    final word of that earlier occurrence (a temporary map that lives for
//    one span and needs no signalling).
//  * Repeat sites form two lazy classes (earlier occurrence on or off the
//    table). Other sites follow the hybrid scheme: flags at hot sites
//    (member history patched last time) and lazily consumed skip lists for
//    cold classes. With `near`, a first occurrence close above (or below)
//    the base value of the span's last deviation gets an adaptive flag
//    instead, with the distance as context.
//  * Values use Tier 1 with the prediction as `mapped`; where the temporary
//    map overrides the table, the table value is an extra first candidate.
//
// Each lazy class codes its deviation count, then skips as its sites are
// reached. Without `lazy_ctx` the counts precede the walk (for the classes
// that can occur); with it, each count is coded at the class's first site
// with "has the span deviated yet" as context. Patches outside ID sites
// keep the hybrid coding (count, skips over the non-site words), coded
// before the walk; their values are interleaved in word order as in Tier 1.
//
// With `sel:` (arxp_span_map_main.cpp) the bake picks this stream or the
// rich-local one per coded block (ARXK block mode bit 4).
#include "arxp_span_map.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "pack_bulk.h"

namespace arixv_trace::span_map {
namespace bulk = ::arixv::pack::bulk;
using ::arixv::Prob;
using ::arixv::RangeDecoder;
using ::arixv::RangeEncoder;
using joint::Copy;
using joint::Patches;
using joint::Words;

Stats g_stats;
bool g_collect = true;
DebugLog* g_debug = nullptr;
size_t g_debug_pos = 0;
bool g_debug_failed = false;

namespace {
double BitCost(uint32_t v0, int bit) {
  const double scale = static_cast<double>(::arixv::kProbScale);
  double p0 = static_cast<double>(v0) / scale;
  if (p0 <= 0) p0 = 0.5 / scale;
  if (p0 >= 1) p0 = 1 - 0.5 / scale;
  return -std::log2(bit ? 1 - p0 : p0);
}

struct EncC {
  static constexpr bool kEncoding = true;
  RangeEncoder& rc;
  double* acc = nullptr;
  int Bit(Prob& p, int b) {
    if (acc) *acc += BitCost(p.value(), b);
    rc.EncodeBit(p, b);
    return b;
  }
  int Direct(int b) {
    if (acc) *acc += 1;
    rc.EncodeBitDirect(b);
    return b;
  }
};
struct DecC {
  static constexpr bool kEncoding = false;
  RangeDecoder& rc;
  double* acc = nullptr;
  int Bit(Prob& p, int) { return rc.DecodeBit(p); }
  int Direct(int) { return rc.DecodeBitDirect(); }
};

// Same binarization as the position study (γ, two modelled mantissa bits).
template <class C>
uint32_t Gamma(C& c, bulk::GammaModel& g, uint32_t v) {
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
    const int bit =
        depth < 2 ? c.Bit(g.mant[len][depth], want) : c.Direct(want);
    out = (out << 1) | static_cast<uint32_t>(bit);
  }
  return out;
}
template <class C>
uint32_t U32(C& c, bulk::GammaModel& g, uint32_t v) {
  return Gamma(c, g, v + 1u) - 1u;
}
uint32_t SiteBucket(size_t n) {
  return n == 0 ? 0 : n == 1 ? 1 : n < 4 ? 2 : n < 8 ? 3 : n < 16 ? 4 : 5;
}

// Lazy classes: 0..3 cold (history unseen/unpatched x remapped), 4..5
// repeat (earlier occurrence on / off the table).
constexpr int kCold = 4, kLazy = 6;
// Near-new flag contexts.
constexpr int kNearBuckets = 7;
int NearBucket(int64_t d) {
  if (d <= -5) return 0;
  if (d <= -2) return 1;
  if (d == -1) return 2;
  if (d == 1) return 3;
  if (d == 2) return 4;
  if (d <= 4) return 5;
  return 6;
}

class Coder final : public joint::PatchStream {
 public:
  explicit Coder(const Options& o) : o_(o) {
    if (g_collect) values_.SetHitCounter(g_stats.hits);
  }

  void Encode(RangeEncoder& rc, const Copy& copy, Patches& p) override {
    EncC c{rc};
    Span(c, copy, p);
    if (g_debug) (*g_debug)[{copy.member, span_in_member_}] = DebugRecord(copy, p);
  }
  bool Decode(RangeDecoder& rc, const Copy& copy, Patches& p) override {
    DecC c{rc};
    Span(c, copy, p);
    if (g_debug) {
      const auto rec = DebugRecord(copy, p);
      auto it = g_debug->find({copy.member, span_in_member_});
      if (it == g_debug->end() || it->second != rec) {
        std::fprintf(stderr, "span %u/%u mismatch slot %u src %u len %u\n",
                     copy.member, span_in_member_, copy.slot, copy.src,
                     copy.len);
        g_debug = nullptr;
        g_debug_failed = true;
      }
      ++g_debug_pos;
    }
    return !rc.exhausted();
  }

 private:
  static std::vector<uint32_t> DebugRecord(const Copy& copy, const Patches& p) {
    std::vector<uint32_t> rec = {copy.slot, copy.src, copy.len};
    rec.insert(rec.end(), p.offsets.begin(), p.offsets.end());
    rec.insert(rec.end(), p.values.begin(), p.values.end());
    return rec;
  }
  struct SiteState {
    uint32_t rel, base, table, pred, final_value;
    uint8_t cls;  // 0..5 lazy class, 6 hot flag, 7 near flag
    bool first;   // first occurrence of its base value in the span
  };

  void Prepare(const Copy& copy) {
    ++span_in_member_;
    if (copy.member != member_) {
      span_in_member_ = 0;
      member_ = copy.member;
      member_max_ = member_max_dev_ = last_dev_ = 0;
      have_last_ = false;
      hm_.assign(copy.slots, {});
      values_.BeginMember(copy.slots);
    }
    auto& h = hm_[copy.slot];
    if (h.size() < size_t{copy.max_id} + 1) h.resize(size_t{copy.max_id} + 1);
    if (o_.repeat && temp_.size() < size_t{copy.max_id} + 1) {
      temp_.resize(size_t{copy.max_id} + 1, Temp{0, 0});
      if (g_collect)
        g_stats.temp_entries = std::max<uint64_t>(g_stats.temp_entries,
                                                  temp_.size());
    }
    ++gen_;
    sites_.resize(copy.ie - copy.ib);
    for (uint32_t j = copy.ib; j < copy.ie; ++j) {
      SiteState& s = sites_[j - copy.ib];
      s.rel = copy.ids[j] - copy.src;
      std::memcpy(&s.base, copy.source + 4ull * s.rel, 4);
      s.table = copy.map.empty() ? s.base : copy.map[s.base];
      // Pre-pass: first occurrences need only the base values. Lazy
      // counts need no class supersets, so the walk alone finds repeats.
      if (o_.repeat && !o_.lazy_ctx) {
        s.first = temp_[s.base].gen != gen_;
        temp_[s.base].gen = gen_;
      } else {
        s.first = true;
      }
    }
    ++gen_;  // the walk uses a fresh generation for the temporary map
  }

  uint8_t Hist(uint32_t slot, uint32_t b) const {
    const auto& h = hm_[slot];
    return b < h.size() ? h[b] : 0;
  }
  int ColdClass(uint32_t slot, const SiteState& s) const {
    return Hist(slot, s.base) * 2 + (s.table != s.base ? 1 : 0);
  }

  template <class C>
  void Span(C& c, const Copy& copy, Patches& p) {
    Prepare(copy);
    const uint32_t slot = copy.slot;
    const size_t ns = sites_.size();
    const uint32_t non_words = copy.len - static_cast<uint32_t>(ns);
    // Encoder: final words at sites; other patches as non-site indices.
    non_idx_.clear();
    non_val_.clear();
    non_off_.clear();
    for (int cls = 0; cls < kLazy; ++cls) {
      lazy_left_[cls] = 0;
      lazy_coded_n_[cls] = 0;
    }
    if (C::kEncoding) {
      // Unpatched sites keep the table word (0xffffffff is a valid patch).
      for (auto& s : sites_) s.final_value = s.table;
      size_t k = 0;
      for (size_t i = 0; i < p.offsets.size(); ++i) {
        const uint32_t off = p.offsets[i];
        while (k < ns && sites_[k].rel < off) ++k;
        if (k < ns && sites_[k].rel == off) {
          sites_[k++].final_value = p.values[i];
        } else {
          non_idx_.push_back(off - static_cast<uint32_t>(k));
          non_val_.push_back(p.values[i]);
        }
      }
    }
    // Static classes known before the walk.
    bool any_hot = false, any_repeat = false;
    bool cold_possible[kCold] = {};
    bool flag_possible = false;
    if (o_.lazy_ctx) {
      // Only the has_patches context is needed before the walk.
      for (auto& s : sites_)
        if (Hist(slot, s.base) == 2) {
          any_hot = true;
          break;
        }
    } else for (auto& s : sites_) {
      if (!s.first) {
        any_repeat = true;
        if (!o_.r_dev_only) continue;
        // May take the table path if the earlier occurrence is on table.
      }
      if (Hist(slot, s.base) == 2) {
        any_hot = true;
        flag_possible = true;
      } else {
        cold_possible[ColdClass(slot, s)] = true;
        if (o_.near) flag_possible = true;  // may become a near flag
      }
    }
    // Encoder dry run: predictions, classes, deviations.
    uint32_t lazy_count[kLazy] = {};
    uint64_t dev_sites = 0;
    if (C::kEncoding) {
      Walk(copy, [&](SiteState& s, bool, int64_t) {
        if (s.final_value != s.pred) {
          ++dev_sites;
          if (s.cls < kLazy) ++lazy_count[s.cls];
        }
      });
    }
    const bool has_any = C::kEncoding ? (dev_sites || !non_idx_.empty()) : 0;
    std::copy(lazy_count, lazy_count + kLazy, lazy_count_);
    c.acc = &g_stats.has_bits;
    Prob& hp = has_[SiteBucket(ns) * 2 + (any_hot ? 1 : 0)];
    const int has = c.Bit(hp, has_any);
    if (C::kEncoding) {
      ++g_stats.spans;
      g_stats.sites += ns;
    }
    if (!C::kEncoding) {
      p.offsets.clear();
      p.values.clear();
    }
    if (!has) {
      // No deviation: every site keeps its table word (a repeat predicts
      // its earlier, on-table occurrence). Observe them for Tier 1.
      auto& h = hm_[slot];
      for (auto& st : sites_) {
        st.final_value = st.table;
        values_.Observe(slot, st.base, st.table);
        h[st.base] = 1;
        if (g_collect) member_max_ = std::max(member_max_, st.table);
      }
      return;
    }
    // Lazy class counts.
    bool lazy_coded[kLazy] = {};
    uint32_t total_lazy = 0;
    for (int cls = 0; cls < kLazy; ++cls) {
      const bool possible = cls < kCold    ? cold_possible[cls]
                            : cls == 4     ? any_repeat && !o_.r_dev_only
                                           : any_repeat && !o_.r_merge;
      if (!possible && !o_.lazy_ctx) continue;
      lazy_coded[cls] = true;
      lazy_pending_[cls] = kNone;
      lazy_index_[cls] = 0;
      if (o_.lazy_ctx) {
        // Coded at the class's first site in the walk.
        lazy_left_[cls] = kNone;
        continue;
      }
      c.acc = &g_stats.lazy_count_bits[cls];
      lazy_left_[cls] = U32(c, lazy_n_[cls], lazy_count[cls]);
      total_lazy += lazy_left_[cls];
      lazy_pending_[cls] = kNone;
      lazy_index_[cls] = 0;
    }
    // Encoder: per lazy class, the class indices of the deviations, in
    // order (from the dry run).
    for (auto& v : lazy_dev_idx_) v.clear();
    if (C::kEncoding) {
      uint32_t idx[kLazy] = {};
      Walk(copy, [&](SiteState& s, bool, int64_t) {
        if (s.cls < kLazy) {
          if (s.final_value != s.pred) lazy_dev_idx_[s.cls].push_back(idx[s.cls]);
          ++idx[s.cls];
        }
      });
    }
    // Non-site patch positions.
    uint32_t nnon = 0;
    c.acc = &g_stats.non_pos_bits;
    if (non_words) {
      const uint32_t want = static_cast<uint32_t>(non_idx_.size());
      if (o_.lazy_ctx) {
        // With no ID sites every patch is a non-site patch.
        nnon = ns ? U32(c, nnon_[0], want) : Gamma(c, nnon1_, want);
      } else if (total_lazy == 0 && !flag_possible)
        nnon = Gamma(c, nnon1_, want);
      else
        nnon = U32(c, nnon_[total_lazy ? 0 : 1], want);
    }
    {
      uint32_t prev = 0;
      if (!C::kEncoding) non_idx_.clear();
      for (uint32_t i = 0; i < nnon; ++i) {
        const uint32_t want =
            C::kEncoding ? non_idx_[i] - (i ? prev + 1 : 0) : 0;
        const uint32_t skip = U32(c, nonskip_, want);
        const uint32_t v = i == 0 ? skip : prev + 1 + skip;
        if (!C::kEncoding) non_idx_.push_back(v);
        prev = v;
      }
    }
    // Non-site patch word offsets.
    non_off_.clear();
    {
      size_t k = 0;
      for (uint32_t j : non_idx_) {
        uint32_t off = j + static_cast<uint32_t>(k);
        while (k < ns && sites_[k].rel <= off) {
          ++k;
          off = j + static_cast<uint32_t>(k);
        }
        non_off_.push_back(off);
      }
    }
    // The walk: flags, lazy skips and values in word order.
    size_t nj = 0;
    int prev_hot = -1;
    auto code_non = [&](uint32_t until) {
      while (nj < non_off_.size() && non_off_[nj] < until) {
        uint32_t base;
        std::memcpy(&base, copy.source + 4ull * non_off_[nj], 4);
        if constexpr (C::kEncoding) {
          values_.Encode(c.rc, copy.map, slot, base, base, false, kNone,
                             non_val_[nj], &g_stats.value_non_bits);
        } else {
          non_val_.push_back(
              values_.Decode(c.rc, copy.map, slot, base, base, false, kNone));
        }
        ++nj;
      }
    };
    if (!C::kEncoding) non_val_.clear();
    Walk(copy, [&](SiteState& s, bool, int64_t ndist) {
      code_non(s.rel);
      int dev;
      const int want = C::kEncoding ? s.final_value != s.pred : 0;
      if (s.cls == 6) {
        c.acc = &g_stats.hot_bits;
        uint32_t x = (2u * 3u + static_cast<uint32_t>(prev_hot + 1)) * 2u +
                     (s.table != s.base ? 1u : 0u);
        if (o_.hot_dev && have_dev_) x += 18;
        dev = c.Bit(hot_[x], want);
        prev_hot = dev;
      } else if (s.cls == 7) {
        c.acc = &g_stats.near_bits;
        const int above = ndist > 0 && s.base > max_dev_base_ ? 1 : 0;
        dev = c.Bit(near_[NearBucket(ndist) * 2 + above], want);
      } else {
        const int cls = s.cls;
        if (lazy_left_[cls] == kNone) {
          c.acc = &g_stats.lazy_count_bits[cls];
          lazy_left_[cls] = U32(c, lazy_ctx_n_[cls][have_dev_ ? 1 : 0],
                                C::kEncoding ? lazy_count_[cls] : 0);
        }
        c.acc = &g_stats.lazy_skip_bits[cls];
        if (!lazy_left_[cls]) {
          dev = 0;
        } else {
          if (lazy_pending_[cls] == kNone) {
            const uint32_t want_skip =
                C::kEncoding ? lazy_dev_idx_[cls][lazy_coded_n_[cls]] -
                                   lazy_index_[cls]
                             : 0;
            lazy_pending_[cls] = U32(c, lazy_skip_[cls], want_skip);
          }
          dev = lazy_pending_[cls] == 0;
          if (dev) {
            --lazy_left_[cls];
            ++lazy_coded_n_[cls];
            lazy_pending_[cls] = kNone;
          } else {
            --lazy_pending_[cls];
          }
        }
        ++lazy_index_[cls];
      }
      if (dev) {
        const uint32_t alt = s.pred != s.table ? s.table : kNone;
        if constexpr (C::kEncoding) {
          const uint64_t esc0 = g_stats.hits[15];
          values_.Encode(c.rc, copy.map, slot, s.base, s.pred, true, alt,
                         s.final_value, &g_stats.value_bits);
          if (g_stats.hits[15] != esc0) {
            const uint32_t a = s.final_value;
            auto near = [&](uint32_t anchor, int r) {
              const int64_t d = int64_t{a} - int64_t{anchor};
              return d >= -r && d <= r;
            };
            g_stats.esc[0]++;
            if (a == member_max_ + 1) g_stats.esc[1]++;
            if (near(member_max_ + 1, 16)) g_stats.esc[2]++;
            if (have_last_ && a == last_dev_ + 1) g_stats.esc[3]++;
            if (have_last_ && near(last_dev_ + 1, 16)) g_stats.esc[4]++;
            if (a > member_max_) g_stats.esc[5]++;
            if (a == member_max_dev_ + 1) g_stats.esc[6]++;
            if (near(member_max_dev_ + 1, 16)) g_stats.esc[7]++;
            auto lg = [&](uint32_t anchor) {
              const int64_t d = int64_t{a} - int64_t{anchor};
              return std::log2(double(d < 0 ? -d : d) + 1);
            };
            g_stats.esc_log[0] += lg(s.pred);
            g_stats.esc_log[1] += lg(s.pred + span_delta_);
            g_stats.esc_log[2] += lg(s.pred + prev_span_delta_);
            g_stats.esc_log[3] += lg(member_max_ + 1);
            g_stats.esc_log[4] += lg(s.base + span_raw_);
            g_stats.esc_log[5] += std::min({lg(s.pred), lg(s.pred + span_delta_),
                                            lg(s.pred + prev_span_delta_)});
          }
          ++g_stats.devs;
          ++g_stats.devs_by_cls[s.cls];
        } else {
          s.final_value =
              values_.Decode(c.rc, copy.map, slot, s.base, s.pred, true, alt);
        }
      } else {
        s.final_value = s.pred;
        values_.Observe(slot, s.base, s.pred);
      }
    });
    code_non(copy.len);
    for (int cls = 0; cls < kLazy; ++cls) lazy_coded_n_[cls] = 0;
    (void)lazy_coded;
    Finish(copy, p, !C::kEncoding);
  }

  // Visits sites in order, setting pred and cls and keeping the span's
  // temporary map and last deviation. f(site, first, near_distance) runs
  // before the site's final word is known to the walk; the walk then reads
  // s.final_value (set by f in the decoder, given in the encoder).
  template <class F>
  void Walk(const Copy& copy, F&& f) {
    ++gen_;
    if (have_dev_) prev_span_delta_ = span_delta_;
    have_dev_ = false;
    max_dev_base_ = 0;
    const uint32_t slot = copy.slot;
    for (auto& s : sites_) {
      s.pred = s.table;
      int64_t ndist = 0;
      if (o_.repeat && temp_[s.base].gen == gen_ &&
          (!o_.r_dev_only || temp_[s.base].val != s.table)) {
        s.pred = temp_[s.base].val;
        s.cls = s.pred != s.table && !o_.r_merge ? 5 : 4;
      } else if (Hist(slot, s.base) == 2) {
        s.cls = 6;
      } else {
        s.cls = static_cast<uint8_t>(ColdClass(slot, s));
        if (o_.near && have_dev_) {
          ndist = int64_t{s.base} - int64_t{dev_base_};
          if (ndist != 0 && ndist >= (o_.near_pos ? 1 : -8) && ndist <= 8)
            s.cls = 7;
        }
      }
      f(s, s.first, ndist);
      if (o_.repeat) {
        temp_[s.base] = {gen_, s.final_value};
      }
      if (s.final_value != s.table) {
        span_delta_ = s.final_value - s.table;
        span_raw_ = s.final_value - s.base;
        have_dev_ = true;
        dev_base_ = s.base;
        max_dev_base_ = std::max(max_dev_base_, s.base);
      }
    }
  }

  void Finish(const Copy& copy, Patches& p, bool decoding) {
    if (g_collect) for (auto& s : sites_) {
      member_max_ = std::max(member_max_, s.final_value);
      if (s.final_value != s.table) {
        member_max_dev_ = std::max(member_max_dev_, s.final_value);
        last_dev_ = s.final_value;
        have_last_ = true;
      }
    }
    auto& h = hm_[copy.slot];
    for (auto& s : sites_)
      if (s.base < h.size()) h[s.base] = s.final_value != s.table ? 2 : 1;
    if (!decoding) return;
    // Decoder output: every word that differs from the copied+remapped one.
    size_t a = 0, j = 0;
    while (j < non_off_.size() || a < sites_.size()) {
      if (a < sites_.size() &&
          (j >= non_off_.size() || sites_[a].rel < non_off_[j])) {
        if (sites_[a].final_value != sites_[a].table) {
          p.offsets.push_back(sites_[a].rel);
          p.values.push_back(sites_[a].final_value);
        }
        ++a;
      } else {
        p.offsets.push_back(non_off_[j]);
        p.values.push_back(non_val_[j]);
        ++j;
      }
    }
  }

  const Options o_;
  uint32_t member_ = kNone, span_in_member_ = 0;
  uint32_t member_max_ = 0, member_max_dev_ = 0, last_dev_ = 0;
  bool have_last_ = false;
  std::vector<std::vector<uint8_t>> hm_;
  // The span's temporary map: generation stamp and final word per base ID.
  struct Temp {
    uint32_t gen, val;
  };
  std::vector<Temp> temp_;
  uint32_t gen_ = 0;
  bool have_dev_ = false;
  uint32_t span_delta_ = 0, span_raw_ = 0, prev_span_delta_ = 0;
  uint32_t dev_base_ = 0, max_dev_base_ = 0;
  joint::SiteValues values_;
  // Models, fresh per block.
  Prob has_[12];
  Prob hot_[3 * 3 * 2 * 2];
  Prob near_[kNearBuckets * 2];
  bulk::GammaModel lazy_n_[kLazy], lazy_skip_[kLazy];
  bulk::GammaModel lazy_ctx_n_[kLazy][2];
  uint32_t lazy_count_[kLazy] = {};
  bulk::GammaModel nnon_[2], nnon1_, nonskip_;
  // Span scratch.
  std::vector<SiteState> sites_;
  std::vector<uint32_t> non_idx_, non_val_, non_off_;
  std::vector<uint32_t> lazy_dev_idx_[kLazy];
  uint32_t lazy_left_[kLazy] = {}, lazy_pending_[kLazy] = {},
           lazy_index_[kLazy] = {}, lazy_coded_n_[kLazy] = {};
};
}  // namespace

std::unique_ptr<joint::PatchStream> MakeCoder(const Options& o) {
  return std::make_unique<Coder>(o);
}

}  // namespace arixv_trace::span_map
