// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
#include <cstring>
#include <stdexcept>

#include "arxp_live.h"
#include "platform.h"
namespace arixv_trace::joint {
using namespace remap_exp;
namespace {
void ExtractSeenBits(const uint64_t* seen, size_t nwords, size_t max_out,
                     Words& scratch, Words& out) {
  if (scratch.size() < max_out) scratch.resize(max_out);
  uint32_t* const beg = scratch.data();
  uint32_t* dst = beg;
  for (size_t i = 0; i < nwords; ++i) {
    uint64_t w = seen[i];
    if (w == 0) continue;
    const uint32_t base = static_cast<uint32_t>(i << 6);
    while (w) {
      *dst++ = base + static_cast<uint32_t>(arixv::Ctz64(w));
      w &= w - 1;
    }
  }
  out.assign(beg, dst);
}
}  // namespace
struct Tables::State {
  bool graph;
  uint32_t bi;
  uint8_t stage;
  RemapScoreOptions opts;
  RemapModels md{};
  std::unique_ptr<RemapPredictor> pred;
  const std::vector<Words>* shared_distinct = nullptr;
  std::unordered_map<uint32_t, Words> cache;
  std::vector<uint64_t> seen_scratch;
  Words distinct_scratch;
  std::vector<Words> local_maps;
  struct Undo {
    uint32_t slot, start, count;
  };
  std::vector<Undo> local_undo;
  uint32_t* LocalMap(uint32_t slot, uint32_t n) {
    if (local_maps.size() <= slot) local_maps.resize(slot + 1);
    Words& m = local_maps[slot];
    if (m.size() < n) {
      const size_t old = m.size();
      m.resize(n);
      for (size_t i = old; i < n; ++i) m[i] = static_cast<uint32_t>(i);
    }
    return m.data();
  }
  void RestoreLocal() {
    for (const Undo& u : local_undo) {
      uint32_t* m = local_maps[u.slot].data();
      for (uint32_t x = u.start; x < u.start + u.count; ++x) m[x] = x;
    }
    local_undo.clear();
  }
  const Words& Distinct(uint32_t key, const Trace& t) {
    auto r = cache.try_emplace(key);
    uint64_t scans = 0, words = 0;
    if (r.second)
      ComputeBaseDistinct(t, key, graph, &r.first->second, &scans, &words);
    return r.first->second;
  }
  const Words& Distinct(const rctx::BaseView& b) {
    if (!graph && b.shared && shared_distinct &&
        b.key < shared_distinct->size()) {
      return (*shared_distinct)[b.key];
    }
    auto r = cache.try_emplace(b.key);
    auto& out = r.first->second;
    if (!r.second) return out;
    const uint32_t ms = b.map_size;
    if (ms == 0) return out;
    const size_t nwords = (size_t{ms} + 63u) >> 6;
    seen_scratch.assign(nwords, 0ull);
    uint64_t* const seen = seen_scratch.data();
    const uint32_t* const body = b.body;
    if (graph) {
      for (size_t i = 0; i < b.body_words; ++i) {
        const uint32_t v = body[i];
        if (v < ms) seen[v >> 6] |= uint64_t{1} << (v & 63u);
      }
    } else {
      const uint32_t* const ids = b.ids;
      const size_t nids = b.num_ids;
      for (size_t i = 0; i < nids; ++i) {
        const uint32_t v = body[ids[i]];
        seen[v >> 6] |= uint64_t{1} << (v & 63u);
      }
    }
    ExtractSeenBits(seen, nwords, ms, distinct_scratch, out);
    return out;
  }
  void Encode(RangeEncoder& rc, const Trace& t, uint32_t mi) {
    EncCoder ec(rc);
    std::vector<PriorCandidate> cands;
    const Member& m = t.members[mi];
    const int bsign = m.bound_delta > 0 ? 1 : (m.bound_delta < 0 ? 2 : 0);

    pred->BeginMember(mi, m.num_bases);
    std::vector<std::vector<uint32_t>> active_per_slot;
    std::vector<std::vector<IdPair>> span_pairs_per_slot;
    CollectMemberSpans(t, mi, opts.tier1_lookups, &active_per_slot,
                       &span_pairs_per_slot);

    for (uint32_t sl = 0; sl < m.num_bases; ++sl) {
      const uint32_t bidx = m.first_base + sl;
      const Base& base = t.bases[bidx];
      const uint32_t ms = t.members[base.member].max_id + 1;
      const int sc_ctx = sl == 0 ? 0 : 1;
      const auto& bdist = Distinct(base.member, t);

      RemapSlotContext rctx{
          bi,          stage,         mi,
          sl,          m.num_bases,   base.member,
          ms,          m.bound_delta, bdist.empty() ? nullptr : bdist.data(),
          bdist.size()};
      cands.clear();
      pred->PredictRemap(rctx, &cands);

      Prob& use_rm = opts.use_local_coder ? md.uses_remap : md.base.uses_remap;
      ec.Bit(use_rm, base.remap ? 1 : 0);

      std::vector<uint32_t> recon_map(ms);
      std::vector<uint32_t> recon_partial(ms, kNone);
      std::vector<Run> recon_runs;
      std::vector<Override> recon_ovs;
      if (!base.remap) {
        for (uint32_t x = 0; x < ms; ++x) {
          recon_map[x] = x;
          recon_partial[x] = x;
        }
      } else {
        std::vector<uint32_t> target_map;
        detail::BuildRemapTable(t, bidx, &target_map);
        int cand_idx = -1;
        SegmentedRemap sr;
        SelectAndSegmentSlot(t, bidx, opts, active_per_slot[sl], target_map,
                             bdist, cands, &cand_idx, &sr);
        if (!cands.empty()) {
          ec.Bit(md.use_prior[sc_ctx], cand_idx >= 0 ? 1 : 0);
          if (cand_idx >= 0 && cands.size() > 1) {
            CodeU32(ec, md.cand_idx, static_cast<uint32_t>(cand_idx));
          }
        }
        if (!CodeSegmentedBody(ec, md, opts, bdist, ms, bsign, cand_idx >= 0,
                               &sr, nullptr)) {
          throw std::runtime_error("remap encode failed");
        }
        const PriorCandidate* chosen =
            cand_idx >= 0 ? &cands[static_cast<size_t>(cand_idx)] : nullptr;
        ApplyResidual(ms, chosen, sr, !graph, &recon_map, &recon_partial,
                      &recon_runs, &recon_ovs);
      }

      RemapSlotObservation robs{
          mi,
          sl,
          base.member,
          ms,
          base.remap,
          recon_runs.empty() ? nullptr : recon_runs.data(),
          recon_runs.size(),
          recon_ovs.empty() ? nullptr : recon_ovs.data(),
          recon_ovs.size(),
          recon_partial.data()};
      pred->ObserveRemapSlot(robs);
    }

    std::vector<SlotSpanPairs> ssp(m.num_bases);
    for (uint32_t sl = 0; sl < m.num_bases; ++sl) {
      const Base& base = t.bases[m.first_base + sl];
      ssp[sl] = {base.member, t.members[base.member].max_id + 1,
                 span_pairs_per_slot[sl].data(),
                 span_pairs_per_slot[sl].size()};
    }
    pred->ObserveFinishedMember({mi, m.max_id, ssp.data(), ssp.size()});
  }
};
Tables::Tables(bool graph, uint32_t bi, uint8_t stage,
               const Stage1Snapshot* snap,
               const std::vector<Words>* shared_distinct)
    : state(new State) {
  auto& s = *state;
  s.graph = graph;
  s.bi = bi;
  s.stage = stage;
  s.shared_distinct = shared_distinct;
  GetRemapScoreOptions(
      graph ? "remap-prior-s1s2-1cand-wide" : "remap-local-exact", &s.opts);
  if (graph) {
    s.pred = CreateDefaultPredictor(s.opts);
    s.pred->ResetForBlock(bi, stage, snap);
  }
}
Tables::~Tables() = default;
Stage1SnapshotPtr Tables::Snapshot() {
  if (!state->pred) state->pred = CreateDefaultPredictor(state->opts);
  return state->pred->ExportStage1Snapshot();
}
void Tables::Encode(RangeEncoder& rc, const Trace& t, uint32_t mi) {
  if (!state->pred) state->pred = CreateDefaultPredictor(state->opts);
  state->Encode(rc, t, mi);
}
namespace {
inline int32_t DecSignedLocal(RangeDecoder& rc, SignedGammaModel& m, int sctx) {
  if (rc.DecodeBit(m.is_zero)) return 0;
  const int neg = rc.DecodeBit(m.is_neg[sctx]);
  if (neg) {
    if (rc.DecodeBit(m.is_min)) return static_cast<int32_t>(0x80000000u);
    return static_cast<int32_t>(0u - bulk::DecGamma(rc, m.mag));
  }
  return static_cast<int32_t>(bulk::DecGamma(rc, m.mag));
}
}  // namespace

void BuildDistinctIds(const bulk::Member& m, Words& out,
                      std::vector<uint64_t>& seen_buf, Words& scratch) {
  out.clear();
  if (!m.indexed || !m.nids) return;
  const uint32_t ms = m.max_id + 1;
  if (ms == 0) return;
  const size_t nwords = (size_t{ms} + 63u) >> 6;
  seen_buf.assign(nwords, 0ull);
  uint64_t* const seen = seen_buf.data();
  const uint32_t* const body = reinterpret_cast<const uint32_t*>(m.bytes) + 5;
  const uint32_t* const ids = m.ids;
  const uint32_t nids = m.nids;
  for (uint32_t i = 0; i < nids; ++i) {
    const uint32_t v = body[ids[i]];
    seen[v >> 6] |= uint64_t{1} << (v & 63u);
  }
  ExtractSeenBits(seen, nwords, ms, scratch, out);
}

bool Tables::DecodeLocal(RangeDecoder& rc, const rctx::MemberView& v,
                         int32_t bound, const uint32_t** map_ptrs,
                         uint32_t* map_sizes) {
  auto& s = *state;
  s.RestoreLocal();
  auto& md = s.md;
  const int bsign = bound > 0 ? 1 : (bound < 0 ? 2 : 0);
  for (uint32_t sl = 0; sl < v.num_bases; ++sl) {
    if (!rc.DecodeBit(md.uses_remap)) {
      map_ptrs[sl] = nullptr;
      map_sizes[sl] = 0;
      continue;
    }
    const auto& b = v.bases[sl];
    const uint32_t ms = b.map_size;
    const Words& dist = s.Distinct(b);
    const bool use_rank = !dist.empty();
    uint32_t* const map = s.LocalMap(sl, ms);
    const uint32_t nruns = bulk::DecU32(rc, md.num_runs);
    uint32_t pe_raw = 0, pe_rk = 0;
    int32_t pd = 0;
    int prev_rsign = bsign;
    for (uint32_t i = 0; i < nruns; ++i) {
      const uint32_t rskip = bulk::DecU32(rc, md.run_skip[i > 0 ? 1 : 0]);
      const uint32_t rcnt = use_rank ? bulk::DecU32(rc, md.run_cnt)
                                     : bulk::DecGamma(rc, md.run_cnt);
      const uint32_t rs = i == 0 ? rskip : pe_rk + rskip;
      uint32_t start = 0, count = 0, re = 0;
      if (use_rank) {
        re = rs + rcnt;
        if (re >= dist.size()) return false;
        start = dist[rs];
        const uint32_t end_id = dist[re];
        if (end_id < start || end_id >= ms) return false;
        count = end_id - start + 1;
      } else {
        start = rs;
        count = rcnt;
        if (uint64_t{start} + count > ms) return false;
      }
      const uint32_t raw_skip = start - pe_raw;
      int32_t dd = 0;
      if (i > 0 && raw_skip > 0 && raw_skip <= 16 &&
          rc.DecodeBit(md.run_tgt_contig)) {
        dd = -static_cast<int32_t>(raw_skip);
      } else {
        dd = DecSignedLocal(rc, md.run_dd, i == 0 ? bsign : prev_rsign);
      }
      const int32_t d = static_cast<int32_t>(static_cast<uint32_t>(pd) +
                                             static_cast<uint32_t>(dd));
      s.local_undo.push_back({sl, start, count});
      for (uint32_t x = start; x < start + count; ++x) {
        map[x] = x + static_cast<uint32_t>(d);
      }
      if (dd > 0) prev_rsign = 1;
      else if (dd < 0) prev_rsign = 2;
      pe_raw = start + count;
      pe_rk = use_rank ? (re + 1) : pe_raw;
      pd = d;
    }
    const uint32_t novs = bulk::DecU32(rc, md.num_ovs);
    uint32_t po_rk = 0;
    int32_t pod = 0;
    int prev_osign = bsign;
    for (uint32_t i = 0; i < novs; ++i) {
      const uint32_t rskip = bulk::DecU32(rc, md.ov_skip[i > 0 ? 1 : 0]);
      const uint32_t rk_id = i == 0 ? rskip : po_rk + rskip + 1;
      uint32_t id = rk_id;
      if (use_rank) {
        if (rk_id >= dist.size()) return false;
        id = dist[rk_id];
      }
      if (id >= ms) return false;
      const int32_t dd =
          DecSignedLocal(rc, md.ov_dd, i == 0 ? bsign : prev_osign);
      const int32_t d = static_cast<int32_t>(static_cast<uint32_t>(pod) +
                                             static_cast<uint32_t>(dd));
      s.local_undo.push_back({sl, id, 1});
      map[id] = id + static_cast<uint32_t>(d);
      if (dd > 0) prev_osign = 1;
      else if (dd < 0) prev_osign = 2;
      po_rk = rk_id;
      pod = d;
    }
    map_ptrs[sl] = map;
    map_sizes[sl] = ms;
  }
  return !rc.exhausted();
}
bool Tables::Decode(RangeDecoder& rc, const rctx::MemberView& v, int32_t bound,
                    std::vector<Words>& maps) {
  auto& s = *state;
  if (!s.pred) s.pred = CreateDefaultPredictor(s.opts);
  DecCoder dc(rc);
  auto& md = s.md;
  s.pred->BeginMember(v.member, v.num_bases);
  std::vector<PriorCandidate> cands;
  maps.resize(v.num_bases);
  for (uint32_t sl = 0; sl < v.num_bases; ++sl) {
    auto& b = v.bases[sl];
    auto ms = b.map_size;
    auto& dist = s.Distinct(b);
    cands.clear();
    s.pred->PredictRemap({s.bi, s.stage, v.member, sl, uint32_t(v.num_bases),
                          b.key, ms, bound, dist.data(), dist.size()},
                         &cands);
    bool use = dc.Bit(md.uses_remap, 0);
    Words partial(ms, kNone);
    std::vector<Run> runs;
    std::vector<Override> ovs;
    if (use) {
      bool prior = !cands.empty() && dc.Bit(md.use_prior[sl != 0], 0);
      SegmentedRemap sr;
      if (cands.size() > 1 || !CodeSegmentedBody(dc, md, s.opts, dist, ms,
                                                 bound > 0   ? 1
                                                 : bound < 0 ? 2
                                                             : 0,
                                                 prior, &sr, nullptr))
        return false;
      ApplyResidual(ms, prior ? &cands[0] : nullptr, sr, !s.graph, &maps[sl],
                    &partial, &runs, &ovs);
    } else if (s.graph) {
      for (uint32_t i = 0; i < ms; ++i) partial[i] = i;
    }
    if (s.graph)
      s.pred->ObserveRemapSlot({v.member, sl, b.key, ms, use, runs.data(),
                                runs.size(), ovs.data(), ovs.size(),
                                partial.data()});
  }
  return !rc.exhausted();
}
void Tables::Finish(const rctx::MemberView& v, uint32_t max_id) {
  if (!state->graph) return;
  std::vector<std::vector<IdPair>> pairs(v.num_bases);
  for (size_t j = 0; j < v.num_spans; ++j) {
    auto& sp = v.spans[j];
    if (!sp.copy) continue;
    auto& b = v.bases[sp.slot];
    if (!b.num_ids) continue;
    auto end = b.ids + b.num_ids;
    for (auto p = std::lower_bound(b.ids, end, sp.src);
         p != end && *p < sp.src + sp.len; ++p)
      pairs[sp.slot].push_back({b.body[*p], sp.words[*p - sp.src]});
  }
  std::vector<SlotSpanPairs> slots;
  for (size_t i = 0; i < v.num_bases; ++i)
    slots.push_back({v.bases[i].key, v.bases[i].map_size, pairs[i].data(),
                     pairs[i].size()});
  state->pred->ObserveFinishedMember(
      {v.member, max_id, slots.data(), slots.size()});
}
}  // namespace arixv_trace::joint
