// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
#include <stdexcept>

#include "arxp_live.h"
namespace arixv_trace::joint {
using namespace remap_exp;
struct Tables::State {
  bool graph;
  uint32_t bi;
  uint8_t stage;
  RemapScoreOptions opts;
  RemapModels md{};
  std::unique_ptr<RemapPredictor> pred;
  std::unordered_map<uint32_t, Words> cache;
  const Words& Distinct(uint32_t key, const Trace& t) {
    auto r = cache.try_emplace(key);
    uint64_t scans = 0, words = 0;
    if (r.second)
      ComputeBaseDistinct(t, key, graph, &r.first->second, &scans, &words);
    return r.first->second;
  }
  const Words& Distinct(const rctx::BaseView& b) {
    auto r = cache.try_emplace(b.key);
    auto& out = r.first->second;
    if (!r.second) return out;
    std::vector<uint64_t> bits((b.map_size + 63u) / 64u);
    for (size_t i = 0; i < (graph ? b.body_words : b.num_ids); ++i) {
      uint32_t v = b.body[graph ? i : b.ids[i]];
      if (v < b.map_size) bits[v / 64] |= uint64_t{1} << (v % 64);
    }
    for (size_t i = 0; i < bits.size(); ++i)
      for (auto mask = bits[i]; mask; mask &= mask - 1)
        out.push_back(i * 64 + __builtin_ctzll(mask));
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
               const Stage1Snapshot* snap)
    : state(new State) {
  auto& s = *state;
  s.graph = graph;
  s.bi = bi;
  s.stage = stage;
  GetRemapScoreOptions(
      graph ? "remap-prior-s1s2-1cand-wide" : "remap-local-exact", &s.opts);
  s.pred = CreateDefaultPredictor(s.opts);
  s.pred->ResetForBlock(bi, stage, snap);
}
Tables::~Tables() = default;
Stage1SnapshotPtr Tables::Snapshot() {
  return state->pred->ExportStage1Snapshot();
}
void Tables::Encode(RangeEncoder& rc, const Trace& t, uint32_t mi) {
  state->Encode(rc, t, mi);
}
bool Tables::Decode(RangeDecoder& rc, const rctx::MemberView& v, int32_t bound,
                    std::vector<Words>& maps) {
  auto& s = *state;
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
