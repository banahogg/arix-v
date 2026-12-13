// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
// Research only: counts for span-local ID mapping predictors
// (docs/development/arxp-span-local-map.md). Counts are `count` or
// `oracle`; no bytes are produced here.
#include <algorithm>
#include <cstdio>
#include <map>
#include <unordered_map>

#include "arxp_patch_pos.h"
#include "arxp_span_map.h"

namespace arixv_trace::span_map {

namespace {
struct Key {
  uint64_t v;
  bool operator==(const Key& o) const { return v == o.v; }
};
struct KeyHash {
  size_t operator()(const Key& k) const { return std::hash<uint64_t>()(k.v); }
};
uint64_t K(uint32_t slot, uint32_t b) { return (uint64_t(slot) << 32) | b; }
}  // namespace

void Analyze(const Trace& t, Counts* c, std::vector<uint64_t>* hist) {
  if (hist) hist->assign(42, 0);
  // Per member state.
  uint32_t member = kNone;
  std::unordered_map<uint64_t, uint32_t> last;       // last final value
  std::unordered_map<uint64_t, uint32_t> last_prev;  // last in earlier span
  std::unordered_map<uint64_t, uint32_t> stick;      // last value (any span)
  // Modal per member: collected per member and evaluated at member end.
  std::map<uint64_t, std::map<uint32_t, uint32_t>> member_hist;
  std::unordered_map<uint64_t, uint32_t> member_table;
  auto flush_member = [&] {
    for (auto& [k, h] : member_hist) {
      uint32_t best = 0, tot = 0;
      for (auto& [v, n] : h) {
        best = std::max(best, n);
        tot += n;
      }
      c->modal_member_misses += tot - best;
    }
    member_hist.clear();
  };
  std::vector<uint32_t> finals;
  pos::ForEachSpan(t, [&](const pos::SpanInput& in,
                          const std::vector<uint32_t>& offs,
                          const std::vector<uint32_t>& vals) {
    if (in.member != member) {
      flush_member();
      member = in.member;
      last.clear();
      last_prev.clear();
      ++c->members;
    }
    ++c->spans;
    const size_t ns = in.sites.size();
    finals.resize(ns);
    size_t p = 0;
    uint32_t id_p = 0;
    for (size_t i = 0; i < ns; ++i) {
      const auto& s = in.sites[i];
      while (p < offs.size() && offs[p] < s.rel) ++p;
      if (p < offs.size() && offs[p] == s.rel) {
        finals[i] = vals[p];
        ++id_p;
      } else {
        finals[i] = s.mapped;
      }
    }
    c->sites += ns;
    c->id_patches += id_p;
    c->patches += offs.size();
    if (id_p) ++c->spans_with_id_patches;
    // Free per-span oracle: modal final per base value in the span.
    std::unordered_map<uint32_t, std::unordered_map<uint32_t, uint32_t>> grp;
    for (size_t i = 0; i < ns; ++i) ++grp[in.sites[i].base_value][finals[i]];
    for (auto& [b, h] : grp) {
      uint32_t best = 0, tot = 0, best_v = 0;
      for (auto& [v, n] : h) {
        if (n > best || (n == best && v < best_v)) best = n, best_v = v;
        tot += n;
      }
      c->free_span_misses += tot - best;
      // Mapped value for this base.
      uint32_t mapped = 0;
      for (auto& s : in.sites)
        if (s.base_value == b) {
          mapped = s.mapped;
          break;
        }
      if (best_v != mapped) {
        ++c->free_span_groups_changed;
        c->free_span_groups_changed_sites += tot;
      }
    }
    // Causal predictors.
    std::unordered_map<uint32_t, uint32_t> in_span;
    bool span_have_d = false;
    uint32_t span_d = 0, span_r = 0, span_lb = 0, span_maxdev = 0;
    for (size_t i = 0; i < ns; ++i) {
      const auto& s = in.sites[i];
      const uint64_t k = K(in.slot, s.base_value);
      const uint32_t f = finals[i];
      member_hist[k][f]++;
      // C1: last value across the member (including this span).
      auto it = last.find(k);
      uint32_t pred1 = it != last.end() ? it->second : s.mapped;
      if (pred1 != f) ++c->c1_misses;
      if (f != s.mapped && pred1 == f) ++c->c1_fixed;
      if (f == s.mapped && pred1 != f) ++c->c1_broken;
      // C3: last decoded occurrence in an earlier span.
      auto jt = last_prev.find(k);
      uint32_t pred3 = jt != last_prev.end() ? jt->second : s.mapped;
      if (pred3 != f) ++c->c3_misses;
      if (f != s.mapped && pred3 == f) ++c->c3_fixed;
      if (f == s.mapped && pred3 != f) ++c->c3_broken;
      // C2: within-span temporary map.
      auto kt = in_span.find(s.base_value);
      uint32_t pred2 = kt != in_span.end() ? kt->second : s.mapped;
      if (pred2 != f) ++c->c2_misses;
      if (f != s.mapped && pred2 == f) ++c->c2_fixed;
      if (f == s.mapped && pred2 != f) ++c->c2_broken;
      // C4: within-span only after an exception (a patch) was seen.
      // Same as C2 here because unpatched sites set the table value.
      if (kt == in_span.end() && span_have_d && hist) {
        // feature: signed distance of b to the last deviating base value,
        // bucketed; whether the site follows the delta.
        const int64_t dist = int64_t(s.base_value) - int64_t(span_lb);
        int bk = dist < -64 ? 0 : dist < -8 ? 1 : dist < 0 ? 2 : dist == 0 ? 3
               : dist <= 8 ? 4 : dist <= 64 ? 5 : 6;
        const bool above = s.base_value > span_maxdev;
        const int cls = f == s.mapped + span_d ? 0 : f == s.mapped ? 1 : 2;
        ++(*hist)[(bk * 2 + above) * 3 + cls];
      }
      if (kt == in_span.end()) {
        // First occurrence of b in this span.
        ++c->first_sites;
        const bool hasL = it != last.end() && it->second != s.mapped;
        if (hasL) ++c->first_contested;
        if (f == s.mapped) {
          ++(hasL ? c->first_contested_table : c->first_table);
        } else if (hasL && f == it->second) {
          ++c->first_contested_last;
        } else {
          // Not table, not member last.
          ++(hasL ? c->first_contested_other : c->first_other);
          if (span_have_d && f == s.mapped + span_d) ++c->first_other_tdelta;
          else if (span_have_d && f == s.base_value + span_r) ++c->first_other_rdelta;
          else {
            bool nb = false;
            for (uint32_t d = 1; d <= 4 && !nb; ++d) {
              auto a = in_span.find(s.base_value - d);
              if (a != in_span.end() && a->second + d == f) nb = true;
              auto b2 = in_span.find(s.base_value + d);
              if (b2 != in_span.end() && b2->second - d == f) nb = true;
            }
            if (nb) ++c->first_other_interp;
          }
        }
      }
      if (f != s.mapped) {
        span_have_d = true;
        span_d = f - s.mapped;
        span_r = f - s.base_value;
        span_lb = s.base_value;
        span_maxdev = std::max(span_maxdev, s.base_value);
      }
      in_span[s.base_value] = f;
      last[k] = f;
    }
    for (size_t i = 0; i < ns; ++i)
      last_prev[K(in.slot, in.sites[i].base_value)] = finals[i];
  });
  flush_member();
}

}  // namespace arixv_trace::span_map

namespace arixv_trace::span_map {
// Non-site patches: which copied words outside the inherited ID positions
// get patched, by a decoder-visible class of the copied word w.
//  0 other; 1 w seen at an earlier ID site of this span (on table);
//  2 seen, deviated; 3 w not seen but remapped by the table (map[w] != w);
//  4 w < map size, identity.
void AnalyzeNonSite(const Trace& t, uint64_t words[5], uint64_t patched[5],
                    uint64_t hit_tmp[5]) {
  std::vector<uint32_t> map, gen, val;
  uint32_t g = 0;
  for (const Member& m : t.members) {
    if (m.kind != Kind::kDelta) continue;
    for (uint32_t si = m.first_span; si < m.first_span + m.num_spans; ++si) {
      const Span& sp = t.spans[si];
      if (!sp.copy) continue;
      const Base& b = t.bases[m.first_base + sp.slot];
      const Member& bm = t.members[b.member];
      const uint32_t* body =
          reinterpret_cast<const uint32_t*>(t.modules[bm.module].data()) + 5;
      map.clear();
      if (b.remap) detail::BuildRemapTable(t, m.first_base + sp.slot, &map);
      if (gen.size() < bm.max_id + 1u) gen.resize(bm.max_id + 1u), val.resize(bm.max_id + 1u);
      ++g;
      size_t pi = sp.first_patch, pe = sp.first_patch + sp.num_patches;
      uint32_t k = sp.ib;
      for (uint32_t w = 0; w < sp.len; ++w) {
        const uint32_t pos = sp.src + w;
        while (pi < pe && t.patches[pi].off < w) ++pi;
        const bool is_p = pi < pe && t.patches[pi].off == w;
        const uint32_t bw = body[pos];
        if (k < sp.ie && bm.ids[k] == pos) {
          ++k;
          const uint32_t tab = map.empty() || bw >= map.size() ? bw : map[bw];
          const uint32_t fin = is_p ? t.patches[pi].actual : tab;
          if (bw < gen.size()) gen[bw] = g, val[bw] = fin;
          continue;
        }
        int cls = 0;
        if (bw < gen.size() && gen[bw] == g) {
          const uint32_t tab = map.empty() || bw >= map.size() ? bw : map[bw];
          cls = val[bw] == tab ? 1 : 2;
        } else if (!map.empty() && bw < map.size()) {
          cls = map[bw] != bw ? 3 : 4;
        }
        ++words[cls];
        if (is_p) {
          ++patched[cls];
          const uint32_t a = t.patches[pi].actual;
          if ((cls == 1 || cls == 2) && a == val[bw]) ++hit_tmp[cls];
          if (cls == 3 && a == map[bw]) ++hit_tmp[cls];
        }
      }
    }
  }
}
}  // namespace arixv_trace::span_map

namespace arixv_trace::span_map {
// First-in-span inherited sites whose base value was deviated (final !=
// table) in the previous copy span of the same slot. r[ctx][0..2]: final
// equals the previous span's value / the table / other. ctx: 0 span source
// continues the previous span of the slot (src expected), 1 otherwise;
// +2 when the previous copy span of the member used another slot.
void AnalyzeCarry(const Trace& t, uint64_t r[4][3]) {
  std::vector<uint32_t> map;
  for (const Member& m : t.members) {
    if (m.kind != Kind::kDelta) continue;
    std::vector<std::unordered_map<uint32_t, uint32_t>> prev(m.num_bases);
    std::vector<uint32_t> prev_end(m.num_bases, kNone);
    uint32_t last_slot = kNone;
    for (uint32_t si = m.first_span; si < m.first_span + m.num_spans; ++si) {
      const Span& sp = t.spans[si];
      if (!sp.copy) continue;
      const Base& b = t.bases[m.first_base + sp.slot];
      const Member& bm = t.members[b.member];
      const uint32_t* body =
          reinterpret_cast<const uint32_t*>(t.modules[bm.module].data()) + 5;
      map.clear();
      if (b.remap) detail::BuildRemapTable(t, m.first_base + sp.slot, &map);
      const int ctx = (sp.src == prev_end[sp.slot] ? 0 : 1) +
                      (last_slot != sp.slot ? 2 : 0);
      std::unordered_map<uint32_t, uint32_t> cur;
      size_t pi = sp.first_patch, pe = sp.first_patch + sp.num_patches;
      for (uint32_t k = sp.ib; k < sp.ie; ++k) {
        const uint32_t pos = bm.ids[k], w = pos - sp.src;
        while (pi < pe && t.patches[pi].off < w) ++pi;
        const bool is_p = pi < pe && t.patches[pi].off == w;
        const uint32_t bw = body[pos];
        const uint32_t tab = map.empty() || bw >= map.size() ? bw : map[bw];
        const uint32_t fin = is_p ? t.patches[pi].actual : tab;
        if (!cur.count(bw)) {
          auto it = prev[sp.slot].find(bw);
          if (it != prev[sp.slot].end() && it->second != tab)
            ++r[ctx][fin == it->second ? 0 : fin == tab ? 1 : 2];
        }
        cur[bw] = fin;
      }
      prev[sp.slot] = std::move(cur);
      prev_end[sp.slot] = sp.src + sp.len;
      last_slot = sp.slot;
    }
  }
}
}  // namespace arixv_trace::span_map

namespace arixv_trace::span_map {
// Span-local runs. For each span, the distinct base values of its sites in
// ascending order with the first occurrence's deviation from the table.
// out: [0] deviating distinct values, [1] runs of equal table delta over
// consecutive distinct values, [2] same but the run must be contiguous in
// base value, [3] runs of equal raw delta (final - base), [4] spans with a
// deviation, [5] distinct values inside table-delta runs of length >= 2.
void AnalyzeRuns(const Trace& t, uint64_t out[6]) {
  std::vector<std::pair<uint32_t, uint32_t>> first;  // base, idx
  pos::ForEachSpan(t, [&](const pos::SpanInput& in,
                          const std::vector<uint32_t>& offs,
                          const std::vector<uint32_t>& vals) {
    struct V {
      uint32_t b, t, f;
    };
    std::vector<V> vs;
    std::unordered_map<uint32_t, size_t> seen;
    size_t p = 0;
    for (const auto& s : in.sites) {
      while (p < offs.size() && offs[p] < s.rel) ++p;
      const uint32_t f =
          p < offs.size() && offs[p] == s.rel ? vals[p] : s.mapped;
      if (seen.emplace(s.base_value, vs.size()).second)
        vs.push_back({s.base_value, s.mapped, f});
    }
    std::sort(vs.begin(), vs.end(), [](const V& a, const V& b) { return a.b < b.b; });
    bool any = false;
    uint32_t prev_d = 0, prev_r = 0, prev_b = 0, run_len = 0;
    bool in_run = false, in_rrun = false, in_crun = false;
    for (const V& v : vs) {
      const uint32_t d = v.f - v.t, r = v.f - v.b;
      if (d == 0) {
        in_run = in_rrun = in_crun = false;
        if (run_len >= 2) out[5] += run_len;
        run_len = 0;
        continue;
      }
      any = true;
      ++out[0];
      if (!(in_run && d == prev_d)) {
        ++out[1];
        if (run_len >= 2) out[5] += run_len;
        run_len = 0;
      }
      ++run_len;
      if (!(in_crun && d == prev_d && v.b == prev_b + 1)) ++out[2];
      if (!(in_rrun && r == prev_r)) ++out[3];
      in_run = in_rrun = in_crun = true;
      prev_d = d;
      prev_r = r;
      prev_b = v.b;
    }
    if (run_len >= 2) out[5] += run_len;
    if (any) ++out[4];
  });
}
}  // namespace arixv_trace::span_map
