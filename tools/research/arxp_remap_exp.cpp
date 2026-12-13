// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: see arxp_remap_exp.h.

#include "arxp_remap_exp.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <queue>
#include <set>
#include <unordered_map>
#include <utility>

#include "pack_bulk.h"
#include "range_coder.h"

namespace arixv_trace {
namespace remap_exp {

namespace bulk = ::arixv::pack::bulk;
using ::arixv::Prob;
using ::arixv::RangeDecoder;
using ::arixv::RangeEncoder;

namespace {

inline double BitCost(uint32_t v0, int bit) {
  const double scale = static_cast<double>(::arixv::kProbScale);
  double p0 = static_cast<double>(v0) / scale;
  if (p0 <= 0) p0 = 0.5 / scale;
  if (p0 >= 1) p0 = 1 - 0.5 / scale;
  return -std::log2(bit ? 1 - p0 : p0);
}

size_t VarSize(uint64_t v) {
  size_t n = 1;
  while (v >= 0x80) {
    v >>= 7;
    ++n;
  }
  return n;
}

// ---- Three-mode bit coders (Cost / Encode / Decode) -------------------------
struct CostCoder {
  static constexpr bool kEncoding = true;
  double bits = 0;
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
  double bits = 0;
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
  RangeDecoder& rc;
  double bits = 0;
  explicit DecCoder(RangeDecoder& r) : rc(r) {}
  int Bit(Prob& p, int) {
    const uint32_t v = p.value();
    const int b = rc.DecodeBit(p);
#ifndef ARIXV_JOINT_BENCH
    bits += BitCost(v, b);
#else
    (void)v;
#endif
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
uint32_t CodeU32(C& c, bulk::GammaModel& g, uint32_t v) {
  return CodeGamma(c, g, v + 1u) - 1u;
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

}  // namespace

struct SignedGammaModel {
  Prob is_zero;
  Prob is_neg[3];  // 0=neutral, 1=expect_pos, 2=expect_neg
  Prob is_min;     // rare escape for INT32_MIN (0x80000000)
  bulk::GammaModel mag;
};

namespace {

template <class C>
int32_t CodeSigned(C& c, SignedGammaModel& m, int32_t v, int sctx) {
  if (c.Bit(m.is_zero, v == 0 ? 1 : 0)) return 0;
  const int neg = c.Bit(m.is_neg[sctx], v < 0 ? 1 : 0);
  const uint32_t u = static_cast<uint32_t>(v);
  if (neg) {
    const bool is_int_min = u == 0x80000000u;
    if (c.Bit(m.is_min, is_int_min ? 1 : 0)) return static_cast<int32_t>(0x80000000u);
    const uint32_t mag = CodeGamma(c, m.mag, 0u - u);
    return static_cast<int32_t>(0u - mag);
  }
  const uint32_t mag = CodeGamma(c, m.mag, u);
  return static_cast<int32_t>(mag);
}

// Optional symbol histogram recorder for static order-0 oracle diagnostics.
enum SymStream : uint8_t {
  kSymUsesRemap,
  kSymUsePrior,
  kSymCandIdx,
  kSymNumRuns,
  kSymRunSkip,
  kSymRunCount,
  kSymRunContig,
  kSymRunDdelta,
  kSymNumOvs,
  kSymOvSkip,
  kSymOvDelta,
  kNumSymStreams
};

struct SymHist {
  std::unordered_map<uint32_t, uint64_t> counts[kNumSymStreams];
  void Add(SymStream s, uint32_t v) { ++counts[s][v]; }
  double EntropyBits() const {
    double total = 0;
    for (int s = 0; s < kNumSymStreams; ++s) {
      uint64_t n = 0;
      for (const auto& kv : counts[s]) n += kv.second;
      if (n == 0) continue;
      for (const auto& kv : counts[s]) {
        const double p = static_cast<double>(kv.second) / static_cast<double>(n);
        total += static_cast<double>(kv.second) * -std::log2(p);
      }
    }
    return total;
  }
};

// ---- Sparse / Partial Map Representation ------------------------------------
// Compact edge storage for causal graph history. Stores either:
//   - kRemapOnly: sorted non-overlapping runs + sorted overrides (plus identity flag)
//   - kRemapAndSpans: additionally sorted unique (x, y) pairs observed in spans
struct CompactEdge {
  uint32_t dom_size = 0;
  bool all_identity = false;
  std::vector<Run> runs;                      // sorted by start
  std::vector<Override> ovs;                  // sorted by id
  std::vector<std::pair<uint32_t, uint32_t>> span_pairs;  // sorted unique by first

  size_t ByteFootprint() const {
    return sizeof(CompactEdge) + runs.size() * sizeof(Run) +
           ovs.size() * sizeof(Override) +
           span_pairs.size() * sizeof(std::pair<uint32_t, uint32_t>);
  }

  uint32_t Lookup(uint32_t x) const {
    if (x >= dom_size) return kNone;
    if (!span_pairs.empty()) {
      auto it = std::lower_bound(
          span_pairs.begin(), span_pairs.end(), x,
          [](const std::pair<uint32_t, uint32_t>& pr, uint32_t key) {
            return pr.first < key;
          });
      if (it != span_pairs.end() && it->first == x) return it->second;
    }
    if (all_identity) return x;
    if (!ovs.empty()) {
      auto it = std::lower_bound(
          ovs.begin(), ovs.end(), x,
          [](const Override& o, uint32_t key) { return o.id < key; });
      if (it != ovs.end() && it->id == x) return it->target;
    }
    if (!runs.empty()) {
      auto it = std::upper_bound(
          runs.begin(), runs.end(), x,
          [](uint32_t key, const Run& r) { return key < r.start; });
      if (it != runs.begin()) {
        --it;
        if (x >= it->start && x < it->start + it->count) {
          return x + static_cast<uint32_t>(it->delta);
        }
      }
    }
    return kNone;
  }

  void ExpandToPartial(std::vector<uint32_t>* out) const {
    out->assign(dom_size, all_identity ? 0u : kNone);
    if (all_identity) {
      for (uint32_t x = 0; x < dom_size; ++x) (*out)[x] = x;
    } else {
      for (const Run& r : runs) {
        for (uint32_t x = r.start; x < r.start + r.count && x < dom_size; ++x) {
          (*out)[x] = x + static_cast<uint32_t>(r.delta);
        }
      }
      for (const Override& o : ovs) {
        if (o.id < dom_size) (*out)[o.id] = o.target;
      }
    }
    for (const auto& pr : span_pairs) {
      if (pr.first < dom_size) (*out)[pr.first] = pr.second;
    }
  }
};

// Compresses a dense partial vector (kNone = unknown) into a CompactEdge using
// runs + overrides (only covering known non-kNone entries!). Used to store
// inverted edges and reconstructed decoded maps compactly.
CompactEdge CompressPartialToEdge(const std::vector<uint32_t>& vals) {
  CompactEdge e;
  e.dom_size = static_cast<uint32_t>(vals.size());
  uint32_t x = 0;
  const uint32_t n = e.dom_size;
  while (x < n) {
    if (vals[x] == kNone) {
      ++x;
      continue;
    }
    const int32_t d = static_cast<int32_t>(vals[x] - x);
    uint32_t y = x + 1;
    while (y < n && vals[y] != kNone &&
           static_cast<int32_t>(vals[y] - y) == d) {
      ++y;
    }
    if (y - x >= 2) {
      e.runs.push_back({x, y - x, d});
    } else {
      e.ovs.push_back({x, vals[x]});
    }
    x = y;
  }
  return e;
}

CompactEdge InvertCompactEdge(const CompactEdge& fwd, uint32_t target_dom) {
  if (fwd.all_identity && fwd.span_pairs.empty()) {
    CompactEdge inv;
    inv.dom_size = target_dom;
    const uint32_t lim = std::min(fwd.dom_size, target_dom);
    if (lim == target_dom) {
      inv.all_identity = true;
    } else if (lim > 0) {
      inv.runs.push_back({0, lim, 0});
    }
    return inv;
  }
  std::vector<uint32_t> fvals;
  fwd.ExpandToPartial(&fvals);
  std::vector<uint32_t> ivals(target_dom, kNone);
  std::vector<uint8_t> cnt(target_dom, 0);
  for (uint32_t x = 0; x < fvals.size(); ++x) {
    const uint32_t y = fvals[x];
    if (y != kNone && y < target_dom) {
      if (cnt[y] == 0) {
        ivals[y] = x;
        cnt[y] = 1;
      } else {
        ivals[y] = kNone;
        cnt[y] = 2;
      }
    }
  }
  return CompressPartialToEdge(ivals);
}

// Nearest-known-delta piecewise interpolation of a partial map (kNone = unknown).
std::vector<uint32_t> InterpolatePartial(const std::vector<uint32_t>& vals) {
  const uint32_t n = static_cast<uint32_t>(vals.size());
  std::vector<uint32_t> out(n);
  std::vector<int32_t> ld(n, 0);
  std::vector<uint32_t> ldist(n, 0xffffffffu);
  int32_t last_d = 0;
  uint32_t last_x = 0;
  bool have_l = false;
  for (uint32_t x = 0; x < n; ++x) {
    if (vals[x] != kNone) {
      last_d = static_cast<int32_t>(vals[x] - x);
      last_x = x;
      have_l = true;
      ld[x] = last_d;
      ldist[x] = 0;
    } else if (have_l) {
      ld[x] = last_d;
      ldist[x] = x - last_x;
    }
  }
  int32_t next_d = 0;
  uint32_t next_x = 0;
  bool have_r = false;
  for (uint32_t x = n; x-- > 0;) {
    if (vals[x] != kNone) {
      next_d = static_cast<int32_t>(vals[x] - x);
      next_x = x;
      have_r = true;
      out[x] = vals[x];
    } else {
      const uint32_t rd = have_r ? (next_x - x) : 0xffffffffu;
      int32_t d = 0;
      if (ldist[x] <= rd && ldist[x] != 0xffffffffu) d = ld[x];
      else if (have_r) d = next_d;
      out[x] = x + static_cast<uint32_t>(d);
    }
  }
  return out;
}

struct GraphEdge {
  uint32_t to = 0;
  CompactEdge edge;
};

}  // namespace

// ---- Stage1Snapshot definition ----------------------------------------------
struct Stage1Snapshot {
  std::unordered_map<uint32_t, std::vector<CompactEdge>> by_base;
  std::unordered_map<uint32_t, std::vector<GraphEdge>> adj;
  uint64_t bytes = 0;
};

void Stage1SnapshotDeleter::operator()(Stage1Snapshot* p) const { delete p; }

Stage1SnapshotPtr MergeStage1Snapshots(
    const std::vector<Stage1SnapshotPtr>& parts) {
  Stage1SnapshotPtr merged(new Stage1Snapshot());
  for (const auto& p : parts) {
    if (!p) continue;
    for (const auto& kv : p->by_base) {
      auto& dst = merged->by_base[kv.first];
      dst.insert(dst.end(), kv.second.begin(), kv.second.end());
    }
    for (const auto& kv : p->adj) {
      auto& dst = merged->adj[kv.first];
      dst.insert(dst.end(), kv.second.begin(), kv.second.end());
    }
    merged->bytes += p->bytes;
  }
  return merged;
}

namespace {

// ---- Null Remap Predictor ---------------------------------------------------
class NullRemapPredictor : public RemapPredictor {
 public:
  const char* Name() const override { return "null"; }
  void PredictRemap(const RemapSlotContext&,
                    std::vector<PriorCandidate>* out) override {
    out->clear();
  }
  void ObserveRemapSlot(const RemapSlotObservation&) override {}
  void ObserveFinishedMember(const FinishedMemberObservation&) override {}
};

// ---- Causal Graph Remap Predictor -------------------------------------------
class GraphRemapPredictor : public RemapPredictor {
 public:
  explicit GraphRemapPredictor(const GraphPredictorOptions& opts)
      : opts_(opts) {}

  const char* Name() const override { return "graph-merged"; }

  void ResetForBlock(uint32_t /*block*/, uint8_t stage,
                     const Stage1Snapshot* stage1_readonly) override {
    stage_ = stage;
    stage1_ = stage1_readonly;
    by_base_.clear();
    adj_.clear();
    cur_member_slots_.clear();
    cur_block_bytes_ = 0;
    if (stage1_) {
      stats_.stage1_published_bytes =
          std::max(stats_.stage1_published_bytes, stage1_->bytes);
    }
  }

  void BeginMember(uint32_t member, uint32_t /*num_bases*/) override {
    cur_member_ = member;
    cur_member_slots_.clear();
  }

  void PredictRemap(const RemapSlotContext& ctx,
                    std::vector<PriorCandidate>* out) override {
    out->clear();
    const uint32_t ms = ctx.map_size;
    if (ms == 0) return;

    // 1. Merged exact partial-map composition across earlier slots of THIS
    // member, searching causal graph edges (current block + read-only stage1).
    if (ctx.slot > 0 && !cur_member_slots_.empty()) {
      std::vector<uint32_t> merged(ms, kNone);
      bool any_comp = false;

      std::set<uint32_t> slot_targets;
      for (const auto& cs : cur_member_slots_) slot_targets.insert(cs.first);

      std::unordered_map<uint32_t, std::vector<uint32_t>> visited;
      std::queue<std::pair<uint32_t, uint32_t>> q;
      std::vector<uint32_t> self_id(ms);
      for (uint32_t x = 0; x < ms; ++x) self_id[x] = x;
      visited[ctx.base_member] = std::move(self_id);
      q.push({ctx.base_member, 0});

      auto visit_edges = [&](uint32_t u, uint32_t dist,
                             const std::vector<GraphEdge>& edges) {
        const size_t st = edges.size() > opts_.max_edges_per_node
                              ? edges.size() - opts_.max_edges_per_node
                              : 0;
        for (size_t k = edges.size(); k-- > st;) {
          const GraphEdge& ge = edges[k];
          ++stats_.bfs_nodes_visited;
          if (slot_targets.count(ge.to)) {
            const auto& vu = visited[u];
            std::vector<uint32_t> path(ms, kNone);
            for (uint32_t x = 0; x < ms; ++x) {
              if (vu[x] != kNone) path[x] = ge.edge.Lookup(vu[x]);
            }
            ++stats_.compositions;
            for (const auto& cs : cur_member_slots_) {
              if (cs.first != ge.to) continue;
              ++stats_.compositions;
              for (uint32_t x = 0; x < ms; ++x) {
                if (merged[x] == kNone && path[x] != kNone) {
                  const uint32_t y = cs.second.Lookup(path[x]);
                  if (y != kNone) {
                    merged[x] = y;
                    any_comp = true;
                  }
                }
              }
            }
          }
          if (dist + 1 < opts_.max_bfs_depth &&
              visited.size() < opts_.max_bfs_visited && !visited.count(ge.to)) {
            const auto& vu = visited[u];
            std::vector<uint32_t> nxt(ms, kNone);
            for (uint32_t x = 0; x < ms; ++x) {
              if (vu[x] != kNone) nxt[x] = ge.edge.Lookup(vu[x]);
            }
            ++stats_.compositions;
            visited[ge.to] = std::move(nxt);
            q.push({ge.to, dist + 1});
          }
        }
      };

      while (!q.empty()) {
        const auto [u, dist] = q.front();
        q.pop();
        if (dist >= opts_.max_bfs_depth) continue;
        // Prefer in-block edges (more recent), then read-only stage-1 edges.
        auto it_b = adj_.find(u);
        if (it_b != adj_.end()) visit_edges(u, dist, it_b->second);
        if (stage1_) {
          auto it_s = stage1_->adj.find(u);
          if (it_s != stage1_->adj.end()) visit_edges(u, dist, it_s->second);
        }
      }

      if (any_comp) {
        std::vector<uint32_t> interp = InterpolatePartial(merged);
        out->push_back({std::move(interp), std::move(merged)});
      }
    }

    // 2. Most recent same-base siblings (in-block first, then stage-1).
    if (!opts_.one_candidate_only || out->empty()) {
      const uint32_t want = opts_.one_candidate_only ? 1u : opts_.max_siblings;
      uint32_t added = 0;
      auto pull_sibs = [&](const std::unordered_map<uint32_t, std::vector<CompactEdge>>& tbl) {
        auto it = tbl.find(ctx.base_member);
        if (it == tbl.end()) return;
        const auto& vec = it->second;
        for (size_t k = vec.size(); k-- > 0 && added < want;) {
          std::vector<uint32_t> vals;
          vec[k].ExpandToPartial(&vals);
          if (vals.size() < ms) vals.resize(ms, kNone);
          if (vals.size() > ms) vals.resize(ms);
          std::vector<uint32_t> interp = InterpolatePartial(vals);
          out->push_back({std::move(interp), std::move(vals)});
          ++added;
        }
      };
      pull_sibs(by_base_);
      if (stage1_ && added < want) pull_sibs(stage1_->by_base);
    }
  }

  void ObserveRemapSlot(const RemapSlotObservation& obs) override {
    CompactEdge ce;
    ce.dom_size = obs.map_size;
    if (!obs.remap) {
      ce.all_identity = true;
    } else if (obs.runs != nullptr || obs.ovs != nullptr) {
      ce.runs.assign(obs.runs, obs.runs + obs.num_runs);
      ce.ovs.assign(obs.ovs, obs.ovs + obs.num_ovs);
    } else if (obs.partial_map != nullptr) {
      // Compress ONLY the exact non-interpolated entries of the decoder's map.
      std::vector<uint32_t> pm(obs.partial_map, obs.partial_map + obs.map_size);
      ce = CompressPartialToEdge(pm);
    }
    cur_member_slots_.push_back({obs.base_member, std::move(ce)});
  }

  void ObserveFinishedMember(const FinishedMemberObservation& obs) override {
    const uint32_t target_dom = obs.max_id + 1;
    for (size_t sl = 0; sl < cur_member_slots_.size(); ++sl) {
      const uint32_t base_m = cur_member_slots_[sl].first;
      CompactEdge fwd = cur_member_slots_[sl].second;
      if (opts_.edge_source == EdgeSource::kRemapAndSpans &&
          sl < obs.num_slots && obs.slots[sl].num_pairs > 0) {
        std::vector<uint32_t> merged_vals;
        if (!fwd.all_identity) {
          fwd.ExpandToPartial(&merged_vals);
        }
        if (merged_vals.size() < fwd.dom_size) {
          merged_vals.resize(fwd.dom_size, kNone);
        }
        for (size_t i = 0; i < obs.slots[sl].num_pairs; ++i) {
          const IdPair& pr = obs.slots[sl].pairs[i];
          if (pr.base_value < fwd.dom_size) {
            merged_vals[pr.base_value] = pr.final_value;
          }
        }
        fwd = CompressPartialToEdge(merged_vals);
      }
      CompactEdge inv = InvertCompactEdge(fwd, target_dom);

      // Bound per-node history to what PredictRemap can actually read
      // (evicting older unread entries keeps decoder memory tightly bounded).
      auto push_bounded_sib = [&](uint32_t key, const CompactEdge& e) {
        const size_t cap = opts_.one_candidate_only ? 1u : std::max<uint32_t>(1u, opts_.max_siblings);
        auto& vec = by_base_[key];
        if (vec.size() >= cap) {
          cur_block_bytes_ -= vec.front().ByteFootprint();
          vec.erase(vec.begin());
        }
        cur_block_bytes_ += e.ByteFootprint();
        vec.push_back(e);
      };
      auto push_bounded_adj = [&](uint32_t key, GraphEdge ge) {
        const size_t cap = std::max<uint32_t>(1u, opts_.max_edges_per_node);
        auto& vec = adj_[key];
        if (vec.size() >= cap) {
          cur_block_bytes_ -= vec.front().edge.ByteFootprint();
          vec.erase(vec.begin());
        }
        cur_block_bytes_ += ge.edge.ByteFootprint();
        vec.push_back(std::move(ge));
      };

      push_bounded_sib(base_m, fwd);
      push_bounded_adj(base_m, {obs.member, std::move(fwd)});
      push_bounded_adj(obs.member, {base_m, std::move(inv)});
    }
    stats_.peak_block_history_bytes =
        std::max(stats_.peak_block_history_bytes, cur_block_bytes_);
  }

  Stage1SnapshotPtr ExportStage1Snapshot() const override {
    Stage1SnapshotPtr snap(new Stage1Snapshot());
    snap->by_base = by_base_;
    snap->adj = adj_;
    snap->bytes = cur_block_bytes_;
    return snap;
  }

  PredictorStats Stats() const override { return stats_; }

 private:
  GraphPredictorOptions opts_;
  uint8_t stage_ = 2;
  const Stage1Snapshot* stage1_ = nullptr;
  uint32_t cur_member_ = kNone;
  std::vector<std::pair<uint32_t, CompactEdge>> cur_member_slots_;
  std::unordered_map<uint32_t, std::vector<CompactEdge>> by_base_;
  std::unordered_map<uint32_t, std::vector<GraphEdge>> adj_;
  uint64_t cur_block_bytes_ = 0;
  PredictorStats stats_{};
};

// ---- Residual Segmentation & Verification -----------------------------------
struct SegmentedRemap {
  std::vector<Run> runs;
  std::vector<std::pair<uint32_t, int32_t>> ovs;  // (id, residual delta from pred[id])
};

// Segments residual e[x] = target[x] - pred[x] on `ids` into runs + overrides.
// Guarantees ApplyResidual(pred, out)[x] == target[x] for EVERY x in `ids`.
SegmentedRemap SegmentResidualExact(const std::vector<uint32_t>& ids,
                                    const std::vector<uint32_t>& target,
                                    const std::vector<uint32_t>& pred,
                                    uint32_t max_gap) {
  struct Act {
    uint32_t b;
    int32_t d;
  };
  std::vector<Act> act;
  act.reserve(ids.size());
  for (uint32_t x : ids) {
    if (x >= target.size()) continue;
    const uint32_t p = x < pred.size() ? pred[x] : x;
    act.push_back({x, static_cast<int32_t>(target[x] - p)});
  }
  std::vector<uint8_t> ov(act.size(), 0);
  for (size_t i = 1; i + 1 < act.size(); ++i) {
    if (act[i - 1].d == act[i + 1].d && act[i].d != act[i - 1].d &&
        act[i + 1].b - act[i - 1].b <= max_gap && !ov[i - 1]) {
      ov[i] = 1;
    }
  }
  SegmentedRemap out;
  std::vector<int32_t> covered_d(act.size(), 0);
  for (size_t i = 0; i < act.size();) {
    if (ov[i]) {
      ++i;
      continue;
    }
    const int32_t d = act[i].d;
    const uint32_t start = act[i].b;
    uint32_t end = start;
    size_t in_run = 1, j = i + 1, last_in_run = i;
    while (j < act.size()) {
      if (ov[j]) {
        size_t next = j + 1;
        while (next < act.size() && ov[next]) ++next;
        if (next < act.size() && act[next].d == d &&
            act[next].b - end <= max_gap) {
          j = next;
          end = act[j].b;
          last_in_run = j;
          ++in_run;
          ++j;
          continue;
        }
        break;
      }
      if (act[j].d != d || act[j].b - end > max_gap) break;
      end = act[j].b;
      last_in_run = j;
      ++in_run;
      ++j;
    }
    if (d != 0) {
      if (in_run == 1) {
        out.ovs.push_back({start, d});
      } else {
        out.runs.push_back({start, end - start + 1, d});
        for (size_t k = i; k <= last_in_run; ++k) covered_d[k] = d;
      }
    }
    i = j;
  }
  for (size_t k = 0; k < act.size(); ++k) {
    if (ov[k] && act[k].d != covered_d[k]) {
      out.ovs.push_back({act[k].b, act[k].d});
    }
  }
  std::sort(out.ovs.begin(), out.ovs.end());
  return out;
}

uint64_t QuickBitScore(const SegmentedRemap& sr,
                       const std::vector<uint32_t>* bdist, bool use_rank) {
  auto vb = [](uint32_t v) -> uint64_t {
    return 2u * bulk::BitWidth(v + 1u) - 1u;
  };
  auto rk = [&](uint32_t id) -> uint32_t {
    if (!use_rank || !bdist || bdist->empty()) return id;
    return static_cast<uint32_t>(
        std::lower_bound(bdist->begin(), bdist->end(), id) - bdist->begin());
  };
  uint64_t b = vb(static_cast<uint32_t>(sr.runs.size())) +
               vb(static_cast<uint32_t>(sr.ovs.size()));
  uint32_t pe = 0;
  int32_t pd = 0;
  for (size_t i = 0; i < sr.runs.size(); ++i) {
    const Run& r = sr.runs[i];
    const uint32_t s = rk(r.start);
    const uint32_t e = rk(r.start + r.count - 1);
    const uint32_t skip = (i == 0) ? s : (s - pe);
    const uint32_t cnt = (use_rank && bdist) ? (e - s) : (r.count - 1);
    b += vb(skip) + vb(cnt) +
         vb(bulk::ZigZag(static_cast<int32_t>(
             static_cast<uint32_t>(r.delta) - static_cast<uint32_t>(pd))));
    pe = (use_rank && bdist) ? (e + 1) : (r.start + r.count);
    pd = r.delta;
  }
  uint32_t po = 0;
  int32_t pod = 0;
  for (size_t i = 0; i < sr.ovs.size(); ++i) {
    const uint32_t id = rk(sr.ovs[i].first);
    b += vb(i == 0 ? id : id - po - 1) +
         vb(bulk::ZigZag(static_cast<int32_t>(
             static_cast<uint32_t>(sr.ovs[i].second) -
             static_cast<uint32_t>(pod))));
    po = id;
    pod = sr.ovs[i].second;
  }
  return b;
}

// Reconstructs decoder's map[0..map_size-1] and non-interpolated partial map
// from prior + residual runs/ovs.
void ApplyResidual(uint32_t map_size, const PriorCandidate* prior,
                   const SegmentedRemap& sr, bool exact_delta_mode,
                   std::vector<uint32_t>* out_map,
                   std::vector<uint32_t>* out_partial,
                   std::vector<Run>* out_runs,
                   std::vector<Override>* out_ovs) {
  out_map->resize(map_size);
  out_partial->assign(map_size, kNone);
  out_runs->clear();
  out_ovs->clear();
  const std::vector<uint32_t>* pmap = prior ? &prior->map : nullptr;
  const std::vector<uint32_t>* ppart =
      (prior && prior->partial.size() == map_size) ? &prior->partial : nullptr;

  if (exact_delta_mode) {
    for (uint32_t x = 0; x < map_size; ++x) (*out_map)[x] = x;
    for (const Run& r : sr.runs) {
      const int32_t pd =
          (pmap && r.start < pmap->size())
              ? static_cast<int32_t>((*pmap)[r.start] - r.start)
              : 0;
      const int32_t d = static_cast<int32_t>(
          static_cast<uint32_t>(r.delta) + static_cast<uint32_t>(pd));
      out_runs->push_back({r.start, r.count, d});
      for (uint32_t x = r.start; x < r.start + r.count && x < map_size; ++x) {
        const uint32_t v = x + static_cast<uint32_t>(d);
        (*out_map)[x] = v;
        (*out_partial)[x] = v;
      }
    }
    for (const auto& o : sr.ovs) {
      const int32_t pd =
          (pmap && o.first < pmap->size())
              ? static_cast<int32_t>((*pmap)[o.first] - o.first)
              : 0;
      const int32_t d = static_cast<int32_t>(
          static_cast<uint32_t>(o.second) + static_cast<uint32_t>(pd));
      const uint32_t tgt = o.first + static_cast<uint32_t>(d);
      out_ovs->push_back({o.first, tgt});
      if (o.first < map_size) {
        (*out_map)[o.first] = tgt;
        (*out_partial)[o.first] = tgt;
      }
    }
    return;
  }

  // Residual-on-prior mode: map starts at prior (or identity), then adds
  // residual runs and residual overrides. `out_partial` keeps ONLY entries
  // known from `prior->partial` or explicitly covered by residual runs/ovs.
  if (pmap) {
    for (uint32_t x = 0; x < map_size; ++x) {
      (*out_map)[x] = x < pmap->size() ? (*pmap)[x] : x;
      if (ppart && (*ppart)[x] != kNone) (*out_partial)[x] = (*ppart)[x];
    }
  } else {
    for (uint32_t x = 0; x < map_size; ++x) (*out_map)[x] = x;
  }
  for (const Run& r : sr.runs) {
    for (uint32_t x = r.start; x < r.start + r.count && x < map_size; ++x) {
      const uint32_t base_v = (pmap && x < pmap->size()) ? (*pmap)[x] : x;
      const uint32_t v = base_v + static_cast<uint32_t>(r.delta);
      (*out_map)[x] = v;
      (*out_partial)[x] = v;
    }
  }
  for (const auto& o : sr.ovs) {
    if (o.first < map_size) {
      const uint32_t base_v =
          (pmap && o.first < pmap->size()) ? (*pmap)[o.first] : o.first;
      const uint32_t v = base_v + static_cast<uint32_t>(o.second);
      (*out_map)[o.first] = v;
      (*out_partial)[o.first] = v;
    }
  }
  if (!pmap) {
    *out_runs = sr.runs;
    for (const auto& o : sr.ovs) {
      out_ovs->push_back({o.first, o.first + static_cast<uint32_t>(o.second)});
    }
  }
}

// ---- Unified Adaptive Models & Templated Slot Codec -------------------------
}  // namespace

struct RemapModels {
  // Baseline models (used when !use_local_coder)
  bulk::Models base{};
  // Prior selection models
  Prob use_prior[2]{};  // slot==0 vs slot>0
  bulk::GammaModel cand_idx{};
  // Local coder models
  Prob uses_remap{};
  bulk::GammaModel num_runs{}, num_ovs{};
  bulk::GammaModel run_skip[2]{};  // r==0 vs r>0
  bulk::GammaModel run_cnt{};
  Prob run_tgt_contig{};
  SignedGammaModel run_dd{};
  bulk::GammaModel ov_skip[2]{};  // o==0 vs o>0
  SignedGammaModel ov_dd{};
};

namespace {

// Encodes or decodes one SegmentedRemap using baseline or local models.
template <class C>
bool CodeSegmentedBody(C& c, RemapModels& md, const RemapScoreOptions& opts,
                       const std::vector<uint32_t>& bdist, uint32_t map_size,
                       int bsign, bool using_prior,
                       SegmentedRemap* sr, SymHist* hist) {
  auto note = [&](SymStream s, uint32_t v) {
    if (hist) hist->Add(s, v);
  };

  if (!opts.use_local_coder) {
    // Exact ARXP v2 baseline remap coding (§6.3).
    const uint32_t nruns = CodeU32(c, md.base.num_runs,
                                   C::kEncoding ? static_cast<uint32_t>(sr->runs.size()) : 0u);
    note(kSymNumRuns, nruns);
    if (!C::kEncoding) sr->runs.resize(nruns);
    uint64_t pe = 0;
    int32_t pd = 0;
    for (uint32_t i = 0; i < nruns; ++i) {
      const uint32_t want_skip = C::kEncoding ? static_cast<uint32_t>(sr->runs[i].start - pe) : 0u;
      const uint32_t skip = CodeU32(c, md.base.run_skip, want_skip);
      note(kSymRunSkip, skip);
      const uint32_t cnt = CodeGamma(c, md.base.run_count, C::kEncoding ? sr->runs[i].count : 1u);
      note(kSymRunCount, cnt);
      const uint32_t want_zz = C::kEncoding
                                   ? bulk::ZigZag(static_cast<int32_t>(
                                         static_cast<uint32_t>(sr->runs[i].delta) -
                                         static_cast<uint32_t>(pd)))
                                   : 0u;
      const uint32_t zz = CodeFull(c, md.base.run_ddelta, want_zz);
      note(kSymRunDdelta, zz);
      const uint64_t start = pe + skip;
      const int32_t d = static_cast<int32_t>(
          static_cast<uint32_t>(pd) + static_cast<uint32_t>(bulk::UnZigZag(zz)));
      if (start + cnt > map_size) return false;
      if (!C::kEncoding) sr->runs[i] = {static_cast<uint32_t>(start), cnt, d};
      pe = start + cnt;
      pd = d;
    }
    const uint32_t novs = CodeU32(c, md.base.num_overrides,
                                  C::kEncoding ? static_cast<uint32_t>(sr->ovs.size()) : 0u);
    note(kSymNumOvs, novs);
    if (!C::kEncoding) sr->ovs.resize(novs);
    uint64_t po = 0;
    int32_t pod = 0;
    for (uint32_t i = 0; i < novs; ++i) {
      const uint32_t want_skip =
          C::kEncoding
              ? (i == 0 ? sr->ovs[i].first : static_cast<uint32_t>(sr->ovs[i].first - po - 1))
              : 0u;
      const uint32_t skip = CodeU32(c, md.base.ov_skip, want_skip);
      note(kSymOvSkip, skip);
      const uint32_t want_zz = C::kEncoding
                                   ? bulk::ZigZag(static_cast<int32_t>(
                                         static_cast<uint32_t>(sr->ovs[i].second) -
                                         static_cast<uint32_t>(pod)))
                                   : 0u;
      const uint32_t zz = CodeFull(c, md.base.ov_delta, want_zz);
      note(kSymOvDelta, zz);
      const uint64_t id = (i == 0) ? skip : (po + skip + 1);
      const int32_t d = static_cast<int32_t>(
          static_cast<uint32_t>(pod) + static_cast<uint32_t>(bulk::UnZigZag(zz)));
      if (id >= map_size) return false;
      if (!C::kEncoding) sr->ovs[i] = {static_cast<uint32_t>(id), d};
      po = id;
      pod = d;
    }
    return true;
  }

  // Local structural coder (rank positions + first/rest split + target-contig + signed).
  const bool use_rank = opts.use_base_rank && !bdist.empty();
  auto find_rk = [&](uint32_t id) -> uint32_t {
    if (!use_rank) return id;
    return static_cast<uint32_t>(
        std::lower_bound(bdist.begin(), bdist.end(), id) - bdist.begin());
  };

  const uint32_t nruns = CodeU32(c, md.num_runs,
                                 C::kEncoding ? static_cast<uint32_t>(sr->runs.size()) : 0u);
  note(kSymNumRuns, nruns);
  if (!C::kEncoding) sr->runs.resize(nruns);

  uint32_t pe_raw = 0, pe_rk = 0;
  int32_t pd = 0;
  int prev_rsign = bsign;
  for (uint32_t i = 0; i < nruns; ++i) {
    uint32_t want_rskip = 0, want_rcnt = 0;
    if (C::kEncoding) {
      const Run& r = sr->runs[i];
      const uint32_t rs = find_rk(r.start);
      const uint32_t re = find_rk(r.start + r.count - 1);
      want_rskip = (i == 0) ? rs : (rs - pe_rk);
      want_rcnt = use_rank ? (re - rs) : r.count;
    }
    const uint32_t rskip =
        CodeU32(c, md.run_skip[(opts.use_split_first && i > 0) ? 1 : 0], want_rskip);
    note(kSymRunSkip, rskip);
    const uint32_t rcnt = use_rank ? CodeU32(c, md.run_cnt, want_rcnt)
                                   : CodeGamma(c, md.run_cnt, want_rcnt);
    note(kSymRunCount, rcnt);

    uint32_t rs = (i == 0) ? rskip : (pe_rk + rskip);
    uint32_t start = 0, count = 0, re = 0;
    if (use_rank) {
      re = rs + rcnt;
      if (re >= bdist.size()) return false;
      start = bdist[rs];
      const uint32_t end_id = bdist[re];
      if (end_id < start || end_id >= map_size) return false;
      count = end_id - start + 1;
    } else {
      start = rs;
      count = rcnt;
      if (uint64_t{start} + count > map_size) return false;
    }

    const uint32_t raw_skip = start - pe_raw;
    const int32_t want_dd =
        C::kEncoding ? static_cast<int32_t>(
                           static_cast<uint32_t>(sr->runs[i].delta) -
                           static_cast<uint32_t>(pd))
                     : 0;
    int32_t dd = 0;
    bool coded_dd = false;
    if (opts.use_target_contig && !using_prior && i > 0 && raw_skip > 0 &&
        raw_skip <= 16) {
      const int hit = c.Bit(
          md.run_tgt_contig,
          want_dd == -static_cast<int32_t>(raw_skip) ? 1 : 0);
      note(kSymRunContig, static_cast<uint32_t>(hit));
      if (hit) {
        dd = -static_cast<int32_t>(raw_skip);
        coded_dd = true;
      }
    }
    if (!coded_dd) {
      if (opts.use_signed_delta) {
        dd = CodeSigned(c, md.run_dd, want_dd, i == 0 ? bsign : prev_rsign);
        note(kSymRunDdelta, bulk::ZigZag(dd));
      } else {
        const uint32_t want_zz = bulk::ZigZag(want_dd);
        const uint32_t zz =
            c.Bit(md.run_dd.is_zero, want_zz == 0 ? 1 : 0)
                ? 0u
                : CodeGamma(c, md.run_dd.mag, want_zz);
        dd = bulk::UnZigZag(zz);
        note(kSymRunDdelta, zz);
      }
    }
    const int32_t d = static_cast<int32_t>(static_cast<uint32_t>(pd) +
                                           static_cast<uint32_t>(dd));
    if (!C::kEncoding) sr->runs[i] = {start, count, d};
    if (dd > 0) prev_rsign = 1;
    else if (dd < 0) prev_rsign = 2;
    pe_raw = start + count;
    pe_rk = use_rank ? (re + 1) : pe_raw;
    pd = d;
  }

  const uint32_t novs = CodeU32(c, md.num_ovs,
                                C::kEncoding ? static_cast<uint32_t>(sr->ovs.size()) : 0u);
  note(kSymNumOvs, novs);
  if (!C::kEncoding) sr->ovs.resize(novs);

  uint32_t po_rk = 0;
  int32_t pod = 0;
  int prev_osign = bsign;
  for (uint32_t i = 0; i < novs; ++i) {
    uint32_t want_rskip = 0;
    if (C::kEncoding) {
      const uint32_t rk_id = find_rk(sr->ovs[i].first);
      want_rskip = (i == 0) ? rk_id : (rk_id - po_rk - 1);
    }
    const uint32_t rskip =
        CodeU32(c, md.ov_skip[(opts.use_split_first && i > 0) ? 1 : 0], want_rskip);
    note(kSymOvSkip, rskip);

    const uint32_t rk_id = (i == 0) ? rskip : (po_rk + rskip + 1);
    uint32_t id = 0;
    if (use_rank) {
      if (rk_id >= bdist.size()) return false;
      id = bdist[rk_id];
    } else {
      id = rk_id;
    }
    if (id >= map_size) return false;

    const int32_t want_dd =
        C::kEncoding ? static_cast<int32_t>(
                           static_cast<uint32_t>(sr->ovs[i].second) -
                           static_cast<uint32_t>(pod))
                     : 0;
    int32_t dd = 0;
    if (opts.use_signed_delta) {
      dd = CodeSigned(c, md.ov_dd, want_dd, i == 0 ? bsign : prev_osign);
      note(kSymOvDelta, bulk::ZigZag(dd));
    } else {
      const uint32_t want_zz = bulk::ZigZag(want_dd);
      const uint32_t zz =
          c.Bit(md.ov_dd.is_zero, want_zz == 0 ? 1 : 0)
              ? 0u
              : CodeGamma(c, md.ov_dd.mag, want_zz);
      dd = bulk::UnZigZag(zz);
      note(kSymOvDelta, zz);
    }
    const int32_t d = static_cast<int32_t>(static_cast<uint32_t>(pod) +
                                           static_cast<uint32_t>(dd));
    if (!C::kEncoding) sr->ovs[i] = {id, d};
    if (dd > 0) prev_osign = 1;
    else if (dd < 0) prev_osign = 2;
    po_rk = rk_id;
    pod = d;
  }
  return true;
}

// Computes sorted distinct IDs occurring in a base member using a bitset scan.
void ComputeBaseDistinct(const Trace& t, uint32_t mi, bool wide,
                         std::vector<uint32_t>* out,
                         uint64_t* scans, uint64_t* words) {
  const Member& m = t.members[mi];
  out->clear();
  if (!m.indexed) return;
  ++(*scans);
  const size_t count = wide ? m.size / 4 - 5 : m.ids.size();
  *words += count;
  const uint32_t ms = m.max_id + 1;
  std::vector<uint64_t> bits((ms + 63u) / 64u, 0);
  const uint32_t* body =
      reinterpret_cast<const uint32_t*>(t.modules[m.module].data()) + 5;
  for (size_t i = 0; i < count; ++i) {
    const uint32_t v = body[wide ? i : m.ids[i]];
    if (v < ms) bits[v >> 6] |= uint64_t{1} << (v & 63u);
  }
  for (size_t w = 0; w < bits.size(); ++w) {
    uint64_t mask = bits[w];
    while (mask) {
      const unsigned bit = static_cast<unsigned>(__builtin_ctzll(mask));
      out->push_back(static_cast<uint32_t>(w * 64u + bit));
      mask &= mask - 1u;
    }
  }
}

// Collects unique sorted active base IDs actually looked up by copy spans of
// member `mi` per slot, AND the exact observed (base_id, final_id) pairs per
// slot (revealed only AFTER member `mi` is finished!).
void CollectMemberSpans(const Trace& t, uint32_t mi, bool wide,
                        std::vector<std::vector<uint32_t>>* active_per_slot,
                        std::vector<std::vector<IdPair>>* span_pairs_per_slot) {
  const Member& m = t.members[mi];
  active_per_slot->assign(m.num_bases, {});
  span_pairs_per_slot->assign(m.num_bases, {});
  const uint32_t* mbody =
      reinterpret_cast<const uint32_t*>(t.modules[m.module].data()) + 5;
  for (uint32_t s = m.first_span; s < m.first_span + m.num_spans; ++s) {
    const Span& sp = t.spans[s];
    if (!sp.copy) continue;
    const Base& base = t.bases[m.first_base + sp.slot];
    const Member& bm = t.members[base.member];
    const uint32_t* bbody =
        reinterpret_cast<const uint32_t*>(t.modules[bm.module].data()) + 5;
    auto& act = (*active_per_slot)[sp.slot];
    // Tier 1 probes mapped non-ID base words at patch sites.
    // Encoder constraint and post-decode check only. Never a prior input.
    for (uint32_t j = 0; wide && j < sp.num_patches; ++j) {
      const auto& patch = t.patches[sp.first_patch + j];
      if (!patch.at_id && patch.base_word < base.map_size)
        act.push_back(patch.base_word);
    }
    auto& prs = (*span_pairs_per_slot)[sp.slot];
    const uint32_t ms = bm.max_id + 1;
    for (uint32_t i = sp.ib; i < sp.ie; ++i) {
      const uint32_t sp_pos = bm.ids[i];
      const uint32_t bv = bbody[sp_pos];
      const uint32_t mv = mbody[sp.at + (sp_pos - sp.src)];
      if (bv < ms) {
        act.push_back(bv);
        prs.push_back({bv, mv});
      }
    }
  }
  for (auto& v : *active_per_slot) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
  }
}

// Picks the best causal candidate and builds its SegmentedRemap for encoding.
void SelectAndSegmentSlot(const Trace& t, uint32_t bidx,
                          const RemapScoreOptions& opts,
                          const std::vector<uint32_t>& active_ids,
                          const std::vector<uint32_t>& target_map,
                          const std::vector<uint32_t>& bdist,
                          const std::vector<PriorCandidate>& cands,
                          int* out_cand_idx, SegmentedRemap* out_sr) {
  const Base& base = t.bases[bidx];
  const uint32_t ms = base.map_size;
  const bool use_rank = opts.use_local_coder && opts.use_base_rank && !bdist.empty();

  SegmentedRemap sr_base;
  if (opts.fidelity == Fidelity::kExactRunsOvs) {
    for (uint32_t r = base.first_run; r < base.first_run + base.num_runs; ++r) {
      sr_base.runs.push_back(t.runs[r]);
    }
    for (uint32_t o = base.first_ov; o < base.first_ov + base.num_ovs; ++o) {
      sr_base.ovs.push_back(
          {t.ovs[o].id,
           static_cast<int32_t>(t.ovs[o].target - t.ovs[o].id)});
    }
  } else {
    std::vector<uint32_t> ident(ms);
    for (uint32_t x = 0; x < ms; ++x) ident[x] = x;
    sr_base = SegmentResidualExact(active_ids, target_map, ident, opts.max_run_gap);
  }

  *out_cand_idx = -1;
  *out_sr = sr_base;
  if (cands.empty()) return;

  uint64_t best_sc = QuickBitScore(sr_base, &bdist, use_rank);
  for (size_t k = 0; k < cands.size(); ++k) {
    SegmentedRemap sr;
    if (opts.fidelity == Fidelity::kExactRunsOvs) {
      for (const Run& r : sr_base.runs) {
        const int32_t pd =
            r.start < cands[k].map.size()
                ? static_cast<int32_t>(cands[k].map[r.start] - r.start)
                : 0;
        sr.runs.push_back({r.start, r.count,
                           static_cast<int32_t>(static_cast<uint32_t>(r.delta) -
                                                static_cast<uint32_t>(pd))});
      }
      for (const auto& o : sr_base.ovs) {
        const int32_t pd =
            o.first < cands[k].map.size()
                ? static_cast<int32_t>(cands[k].map[o.first] - o.first)
                : 0;
        sr.ovs.push_back({o.first,
                          static_cast<int32_t>(static_cast<uint32_t>(o.second) -
                                               static_cast<uint32_t>(pd))});
      }
    } else {
      sr = SegmentResidualExact(active_ids, target_map, cands[k].map,
                                opts.max_run_gap);
    }
    const uint64_t sig_pen =
        opts.oracle_zero_signal
            ? 0u
            : (2u + (cands.size() > 1
                         ? 2u * bulk::BitWidth(static_cast<uint32_t>(k + 1))
                         : 0u));
    const uint64_t s = QuickBitScore(sr, &bdist, use_rank) + sig_pen;
    if (s < best_sc) {
      best_sc = s;
      *out_cand_idx = static_cast<int>(k);
      *out_sr = std::move(sr);
    }
  }
}

bool VerifyActiveMap(const std::vector<uint32_t>& active_ids,
                     const std::vector<uint32_t>& expected_map,
                     const std::vector<uint32_t>& got_map) {
  for (uint32_t x : active_ids) {
    if (x >= got_map.size() || x >= expected_map.size() ||
        got_map[x] != expected_map[x]) {
      return false;
    }
  }
  return true;
}

bool VerifyFullMap(const std::vector<uint32_t>& expected_map,
                   const std::vector<uint32_t>& got_map) {
  return expected_map == got_map;
}

std::unique_ptr<RemapPredictor> CreateDefaultPredictor(
    const RemapScoreOptions& opts) {
  if (opts.scope == Scope::kLocalOnly) return MakeNullRemapPredictor();
  GraphPredictorOptions g = opts.graph_opts;
  g.edge_source = opts.edge_source;
  return MakeGraphRemapPredictor(g);
}

}  // namespace

std::unique_ptr<RemapPredictor> MakeGraphRemapPredictor(
    const GraphPredictorOptions& opts) {
  return std::make_unique<GraphRemapPredictor>(opts);
}

std::unique_ptr<RemapPredictor> MakeNullRemapPredictor() {
  return std::make_unique<NullRemapPredictor>();
}

// ---- ScoreRemap -------------------------------------------------------------
RemapScore ScoreRemap(const Trace& t, const RemapScoreOptions& opts,
                      RemapPredictor* custom_predictor) {
  std::unique_ptr<RemapPredictor> owned;
  RemapPredictor* pred = custom_predictor;
  if (!pred) {
    owned = CreateDefaultPredictor(opts);
    pred = owned.get();
  }

  RemapScore sc;
  sc.name = opts.name.empty() ? pred->Name() : opts.name;
  sc.pack_bytes = t.pack.size();
  sc.cost_kind = (opts.scope == Scope::kCrossBlockOracle || opts.oracle_zero_signal)
                     ? CostKind::kOracle
                     : CostKind::kEstimate;
  sc.fixed_mappings_verified = true;
  sc.exact_table_verified = true;

  bool offered_any_prior = false;
  bool per_slot_baseline_equal = true;

  // Lazily cached base_distinct per base member (per-block for in-block bases,
  // shared read-only for stage-1 bases, strictly tracking scan counts).
  std::vector<std::vector<uint32_t>> distinct_cache(t.members.size());
  std::vector<uint8_t> distinct_ready(t.members.size(), 0);
  uint64_t distinct_scans = 0, distinct_words = 0;

  auto get_distinct = [&](uint32_t base_mi, bool need_distinct) -> const std::vector<uint32_t>& {
    static const std::vector<uint32_t> kEmpty;
    if (!need_distinct) return kEmpty;
    if (!distinct_ready[base_mi]) {
      ComputeBaseDistinct(t, base_mi, opts.tier1_lookups, &distinct_cache[base_mi], &distinct_scans,
                          &distinct_words);
      distinct_ready[base_mi] = 1;
    }
    return distinct_cache[base_mi];
  };

  std::vector<Stage1SnapshotPtr> s1_parts;
  Stage1SnapshotPtr s1_merged;
  bool cross_block_initialized = false;

  SymHist hist;
  const bool exact_delta_mode = (opts.fidelity == Fidelity::kExactRunsOvs);

  for (uint32_t bi = 0; bi < t.blocks.size(); ++bi) {
    const Block& blk = t.blocks[bi];
    if (blk.stored) continue;

    if (blk.stage == 2 && !s1_merged && opts.scope == Scope::kStage1PlusBlock) {
      s1_merged = MergeStage1Snapshots(s1_parts);
    }

    if (opts.scope == Scope::kCrossBlockOracle) {
      if (!cross_block_initialized) {
        pred->ResetForBlock(bi, blk.stage, nullptr);
        cross_block_initialized = true;
      }
    } else if (opts.scope == Scope::kStage1PlusBlock && blk.stage == 2) {
      pred->ResetForBlock(bi, blk.stage, s1_merged.get());
    } else {
      pred->ResetForBlock(bi, blk.stage, nullptr);
    }

    // Fresh adaptive command models per block (ARXP v2 §6.4).
    RemapModels md{};
    double blk_base_bits = 0;
    double blk_replay_bits = 0;
    uint64_t blk_bases = 0;

    // Cursor over this block's remap symbols in `t.symbols` so each slot's
    // baseline bits are summed from zero (avoiding floating-point cancellation
    // from `base.remap_bits = c_->bits - before` on large blocks).
    uint32_t sym_cur = blk.first_symbol;
    const uint32_t sym_end = blk.first_symbol + blk.num_symbols;
    auto next_slot_baseline_bits = [&](const Base& base) -> double {
      while (sym_cur < sym_end && t.symbols[sym_cur].field != kUsesRemap) {
        ++sym_cur;
      }
      double sum = 0;
      if (sym_cur < sym_end) sum += t.symbols[sym_cur++].bits;
      if (!base.remap) return sum;
      const uint32_t expect = 2u + 3u * base.num_runs + 2u * base.num_ovs;
      for (uint32_t k = 0; k < expect && sym_cur < sym_end; ++k) {
        sum += t.symbols[sym_cur++].bits;
      }
      return sum;
    };

    std::vector<PriorCandidate> cands;

    for (uint32_t mi = blk.first_member;
         mi < blk.first_member + blk.num_members; ++mi) {
      const Member& m = t.members[mi];
      if (m.kind != Kind::kDelta) continue;
      const int bsign = m.bound_delta > 0 ? 1 : (m.bound_delta < 0 ? 2 : 0);

      pred->BeginMember(mi, m.num_bases);

      std::vector<std::vector<uint32_t>> active_per_slot;
      std::vector<std::vector<IdPair>> span_pairs_per_slot;
      CollectMemberSpans(t, mi, opts.tier1_lookups, &active_per_slot, &span_pairs_per_slot);

      for (uint32_t sl = 0; sl < m.num_bases; ++sl) {
        const uint32_t bidx = m.first_base + sl;
        const Base& base = t.bases[bidx];
        const Member& bm = t.members[base.member];
        const uint32_t ms = bm.max_id + 1;
        const int sc_ctx = sl == 0 ? 0 : 1;

        ++sc.total_slots;
        ++blk_bases;
        const double slot_base_bits = next_slot_baseline_bits(base);
        blk_base_bits += slot_base_bits;

        const bool need_dist = opts.use_local_coder && opts.use_base_rank;
        const std::vector<uint32_t>& bdist = get_distinct(base.member, need_dist);

        // Build causal context BEFORE seeing slot sl's remap table!
        RemapSlotContext rctx;
        rctx.block = bi;
        rctx.stage = blk.stage;
        rctx.member = mi;
        rctx.slot = sl;
        rctx.num_bases = m.num_bases;
        rctx.base_member = base.member;
        rctx.map_size = ms;
        rctx.bound_delta = m.bound_delta;
        rctx.base_distinct = bdist.empty() ? nullptr : bdist.data();
        rctx.num_base_distinct = bdist.size();

        cands.clear();
        pred->PredictRemap(rctx, &cands);

        CostCoder cc;  // per-slot bits summed from zero for exact baseline check
        Prob& use_rm_prob = opts.use_local_coder ? md.uses_remap : md.base.uses_remap;
        cc.Bit(use_rm_prob, base.remap ? 1 : 0);
        hist.Add(kSymUsesRemap, base.remap ? 1u : 0u);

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
          ++sc.remapped_slots;
          if (!cands.empty()) {
            offered_any_prior = true;
            ++sc.prior_offered_slots;
          }

          std::vector<uint32_t> target_map;
          detail::BuildRemapTable(t, bidx, &target_map);

          int cand_idx = -1;
          SegmentedRemap sr;
          SelectAndSegmentSlot(t, bidx, opts, active_per_slot[sl], target_map,
                               bdist, cands, &cand_idx, &sr);

          if (!cands.empty() && !opts.oracle_zero_signal) {
            const int use_p = cand_idx >= 0 ? 1 : 0;
            cc.Bit(md.use_prior[sc_ctx], use_p);
            hist.Add(kSymUsePrior, static_cast<uint32_t>(use_p));
            if (use_p && cands.size() > 1) {
              CodeU32(cc, md.cand_idx, static_cast<uint32_t>(cand_idx));
              hist.Add(kSymCandIdx, static_cast<uint32_t>(cand_idx));
            }
          }
          if (cand_idx >= 0) ++sc.prior_used_slots;

          const bool ok = CodeSegmentedBody(
              cc, md, opts, bdist, ms, bsign, cand_idx >= 0, &sr, &hist);
          if (!ok) {
            sc.fixed_mappings_verified = false;
            sc.exact_table_verified = false;
          }

          const PriorCandidate* chosen_prior =
              cand_idx >= 0 ? &cands[static_cast<size_t>(cand_idx)] : nullptr;
          ApplyResidual(ms, chosen_prior, sr, exact_delta_mode, &recon_map,
                        &recon_partial, &recon_runs, &recon_ovs);

          if (!VerifyActiveMap(active_per_slot[sl], target_map, recon_map)) {
            sc.fixed_mappings_verified = false;
          }
          if (!VerifyFullMap(target_map, recon_map)) {
            sc.exact_table_verified = false;
          }
        }

        if (std::fabs(cc.bits - slot_base_bits) > 1e-9) {
          per_slot_baseline_equal = false;
        }
        blk_replay_bits += cc.bits;

        // Reveal ONLY what the decoder reconstructed for slot sl!
        RemapSlotObservation robs;
        robs.member = mi;
        robs.slot = sl;
        robs.base_member = base.member;
        robs.map_size = ms;
        robs.remap = base.remap;
        if (!recon_runs.empty() || !recon_ovs.empty()) {
          robs.runs = recon_runs.data();
          robs.num_runs = recon_runs.size();
          robs.ovs = recon_ovs.data();
          robs.num_ovs = recon_ovs.size();
        }
        robs.partial_map = recon_partial.data();
        pred->ObserveRemapSlot(robs);
      }

      // Reveal finished member's spans ONLY after all its slots were decoded.
      std::vector<SlotSpanPairs> ssp(m.num_bases);
      for (uint32_t sl = 0; sl < m.num_bases; ++sl) {
        const Base& base = t.bases[m.first_base + sl];
        ssp[sl].base_member = base.member;
        ssp[sl].base_map_size = t.members[base.member].max_id + 1;
        ssp[sl].pairs = span_pairs_per_slot[sl].data();
        ssp[sl].num_pairs = span_pairs_per_slot[sl].size();
      }
      FinishedMemberObservation mobs;
      mobs.member = mi;
      mobs.max_id = m.max_id;
      mobs.slots = ssp.data();
      mobs.num_slots = ssp.size();
      pred->ObserveFinishedMember(mobs);
    }

    if (blk.stage == 1 && opts.scope == Scope::kStage1PlusBlock) {
      s1_parts.push_back(pred->ExportStage1Snapshot());
    }

    if (blk_bases == 0) continue;
    ++sc.blocks_with_bases;
    sc.baseline_bits += blk_base_bits;
    sc.replay_bits += blk_replay_bits;

    BlockRemapDelta bd;
    bd.block = bi;
    bd.stage = blk.stage;
    bd.baseline_bits = blk_base_bits;
    bd.replay_bits = blk_replay_bits;
    if (opts.as_format_option) {
      bd.mode_signal_bits = 1.0;
      const double est_bits =
          blk.cmd_model_bits - blk_base_bits + blk_replay_bits + 1.0;
      const double est_bytes = static_cast<double>(blk.cmd_bytes) +
                               (est_bits - blk.cmd_model_bits) / 8.0;
      bd.framing_bytes =
          static_cast<int64_t>(VarSize(static_cast<uint64_t>(
              est_bytes > 0 ? std::ceil(est_bytes) : 0.0))) -
          static_cast<int64_t>(VarSize(blk.cmd_bytes));
      sc.mode_signal_bits += bd.mode_signal_bits;
      sc.framing_bytes += bd.framing_bytes;
    }
    bd.net_bytes = (bd.baseline_bits - bd.replay_bits) / 8.0 -
                   bd.mode_signal_bits / 8.0 -
                   static_cast<double>(bd.framing_bytes);
    if (bd.net_bytes > 1e-9) ++sc.blocks_improved;
    else if (bd.net_bytes < -1e-9) {
      ++sc.blocks_regressed;
      if (bd.net_bytes < sc.worst_block_regression_bytes) {
        sc.worst_block_regression_bytes = bd.net_bytes;
      }
    }
    sc.per_block.push_back(bd);
  }

  sc.baseline_reproduced = !offered_any_prior && !opts.use_local_coder &&
                           per_slot_baseline_equal;
  sc.coding_saving_bytes = (sc.baseline_bits - sc.replay_bits) / 8.0;
  sc.net_bytes = sc.coding_saving_bytes - sc.mode_signal_bits / 8.0 -
                 static_cast<double>(sc.framing_bytes);
  sc.residual_static0_bits = hist.EntropyBits();
  sc.stats = pred->Stats();
  sc.stats.distinct_id_scans = distinct_scans;
  sc.stats.distinct_id_words = distinct_words;
  return sc;
}

// ---- Real RangeEncoder / RangeDecoder Round-Trip ----------------------------
RoundTripResult RoundTripRemapCodec(const Trace& t,
                                    const RemapScoreOptions& opts) {
  RoundTripResult res;
  if (opts.scope == Scope::kCrossBlockOracle || opts.oracle_zero_signal) {
    res.error = "round-trip requires a practical causal configuration";
    return res;
  }

  const bool exact_delta_mode = (opts.fidelity == Fidelity::kExactRunsOvs);
  const bool need_dist = opts.use_local_coder && opts.use_base_rank;

  std::vector<std::vector<uint32_t>> distinct_cache(t.members.size());
  std::vector<uint8_t> distinct_ready(t.members.size(), 0);
  uint64_t d_scans = 0, d_words = 0;
  auto get_distinct = [&](uint32_t base_mi) -> const std::vector<uint32_t>& {
    static const std::vector<uint32_t> kEmpty;
    if (!need_dist) return kEmpty;
    if (!distinct_ready[base_mi]) {
      ComputeBaseDistinct(t, base_mi, opts.tier1_lookups, &distinct_cache[base_mi], &d_scans, &d_words);
      distinct_ready[base_mi] = 1;
    }
    return distinct_cache[base_mi];
  };

  auto enc_pred = CreateDefaultPredictor(opts);
  auto dec_pred = CreateDefaultPredictor(opts);
  std::vector<Stage1SnapshotPtr> enc_s1_parts, dec_s1_parts;
  Stage1SnapshotPtr enc_s1, dec_s1;

  for (uint32_t bi = 0; bi < t.blocks.size(); ++bi) {
    const Block& blk = t.blocks[bi];
    if (blk.stored) continue;

    if (blk.stage == 2 && opts.scope == Scope::kStage1PlusBlock && !enc_s1) {
      enc_s1 = MergeStage1Snapshots(enc_s1_parts);
      dec_s1 = MergeStage1Snapshots(dec_s1_parts);
    }

    const Stage1Snapshot* es = (blk.stage == 2) ? enc_s1.get() : nullptr;
    const Stage1Snapshot* ds = (blk.stage == 2) ? dec_s1.get() : nullptr;
    enc_pred->ResetForBlock(bi, blk.stage, es);
    dec_pred->ResetForBlock(bi, blk.stage, ds);

    // 1. Encode all remaps of block `bi` into a real RangeEncoder byte stream.
    std::vector<uint8_t> stream;
    double enc_bits = 0;
    {
      RangeEncoder rc(stream);
      EncCoder ec(rc);
      RemapModels md{};
      std::vector<PriorCandidate> cands;

      for (uint32_t mi = blk.first_member;
           mi < blk.first_member + blk.num_members; ++mi) {
        const Member& m = t.members[mi];
        if (m.kind != Kind::kDelta) continue;
        const int bsign = m.bound_delta > 0 ? 1 : (m.bound_delta < 0 ? 2 : 0);

        enc_pred->BeginMember(mi, m.num_bases);
        std::vector<std::vector<uint32_t>> active_per_slot;
        std::vector<std::vector<IdPair>> span_pairs_per_slot;
        CollectMemberSpans(t, mi, opts.tier1_lookups, &active_per_slot, &span_pairs_per_slot);

        for (uint32_t sl = 0; sl < m.num_bases; ++sl) {
          const uint32_t bidx = m.first_base + sl;
          const Base& base = t.bases[bidx];
          const uint32_t ms = t.members[base.member].max_id + 1;
          const int sc_ctx = sl == 0 ? 0 : 1;
          const auto& bdist = get_distinct(base.member);

          RemapSlotContext rctx{bi, blk.stage, mi, sl, m.num_bases,
                                base.member, ms, m.bound_delta,
                                bdist.empty() ? nullptr : bdist.data(),
                                bdist.size()};
          cands.clear();
          enc_pred->PredictRemap(rctx, &cands);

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
            if (!CodeSegmentedBody(ec, md, opts, bdist, ms, bsign,
                                   cand_idx >= 0, &sr, nullptr)) {
              res.error = "encode failed";
              return res;
            }
            const PriorCandidate* chosen =
                cand_idx >= 0 ? &cands[static_cast<size_t>(cand_idx)] : nullptr;
            ApplyResidual(ms, chosen, sr, exact_delta_mode, &recon_map,
                          &recon_partial, &recon_runs, &recon_ovs);
          }

          RemapSlotObservation robs{mi, sl, base.member, ms, base.remap,
                                    recon_runs.empty() ? nullptr : recon_runs.data(),
                                    recon_runs.size(),
                                    recon_ovs.empty() ? nullptr : recon_ovs.data(),
                                    recon_ovs.size(), recon_partial.data()};
          enc_pred->ObserveRemapSlot(robs);
        }

        std::vector<SlotSpanPairs> ssp(m.num_bases);
        for (uint32_t sl = 0; sl < m.num_bases; ++sl) {
          const Base& base = t.bases[m.first_base + sl];
          ssp[sl] = {base.member, t.members[base.member].max_id + 1,
                     span_pairs_per_slot[sl].data(),
                     span_pairs_per_slot[sl].size()};
        }
        enc_pred->ObserveFinishedMember({mi, m.max_id, ssp.data(), ssp.size()});
      }
      rc.Flush();
      enc_bits = ec.bits;
    }

    // 2. Independently decode the byte stream using ONLY causal decoder state!
    {
      RangeDecoder rc(stream.data(), stream.size());
      DecCoder dc(rc);
      RemapModels md{};
      std::vector<PriorCandidate> cands;

      for (uint32_t mi = blk.first_member;
           mi < blk.first_member + blk.num_members; ++mi) {
        const Member& m = t.members[mi];
        if (m.kind != Kind::kDelta) continue;
        const int bsign = m.bound_delta > 0 ? 1 : (m.bound_delta < 0 ? 2 : 0);

        dec_pred->BeginMember(mi, m.num_bases);
        std::vector<std::vector<uint32_t>> active_per_slot;
        std::vector<std::vector<IdPair>> span_pairs_per_slot;
        CollectMemberSpans(t, mi, opts.tier1_lookups, &active_per_slot, &span_pairs_per_slot);

        for (uint32_t sl = 0; sl < m.num_bases; ++sl) {
          const uint32_t bidx = m.first_base + sl;
          const Base& base = t.bases[bidx];
          const uint32_t ms = t.members[base.member].max_id + 1;
          const int sc_ctx = sl == 0 ? 0 : 1;
          const auto& bdist = get_distinct(base.member);

          RemapSlotContext rctx{bi, blk.stage, mi, sl, m.num_bases,
                                base.member, ms, m.bound_delta,
                                bdist.empty() ? nullptr : bdist.data(),
                                bdist.size()};
          cands.clear();
          dec_pred->PredictRemap(rctx, &cands);

          Prob& use_rm = opts.use_local_coder ? md.uses_remap : md.base.uses_remap;
          const bool got_remap = dc.Bit(use_rm, 0) != 0;
          if (got_remap != base.remap) {
            res.error = "decoded uses_remap mismatch";
            return res;
          }

          std::vector<uint32_t> recon_map(ms);
          std::vector<uint32_t> recon_partial(ms, kNone);
          std::vector<Run> recon_runs;
          std::vector<Override> recon_ovs;
          if (!got_remap) {
            for (uint32_t x = 0; x < ms; ++x) {
              recon_map[x] = x;
              recon_partial[x] = x;
            }
          } else {
            int cand_idx = -1;
            if (!cands.empty()) {
              if (dc.Bit(md.use_prior[sc_ctx], 0)) {
                cand_idx = cands.size() > 1
                               ? static_cast<int>(CodeU32(dc, md.cand_idx, 0))
                               : 0;
                if (cand_idx < 0 || static_cast<size_t>(cand_idx) >= cands.size()) {
                  res.error = "decoded candidate index out of range";
                  return res;
                }
              }
            }
            SegmentedRemap sr;
            if (!CodeSegmentedBody(dc, md, opts, bdist, ms, bsign,
                                   cand_idx >= 0, &sr, nullptr)) {
              res.error = "decode failed";
              return res;
            }
            const PriorCandidate* chosen =
                cand_idx >= 0 ? &cands[static_cast<size_t>(cand_idx)] : nullptr;
            ApplyResidual(ms, chosen, sr, exact_delta_mode, &recon_map,
                          &recon_partial, &recon_runs, &recon_ovs);

            std::vector<uint32_t> target_map;
            detail::BuildRemapTable(t, bidx, &target_map);
            if (!VerifyActiveMap(active_per_slot[sl], target_map, recon_map)) {
              res.error = "decoded map disagrees on active ID";
              return res;
            }
            if (exact_delta_mode && !VerifyFullMap(target_map, recon_map)) {
              res.error = "decoded map disagrees on exact full table";
              return res;
            }
          }
          ++res.slots_verified;

          RemapSlotObservation robs{mi, sl, base.member, ms, got_remap,
                                    recon_runs.empty() ? nullptr : recon_runs.data(),
                                    recon_runs.size(),
                                    recon_ovs.empty() ? nullptr : recon_ovs.data(),
                                    recon_ovs.size(), recon_partial.data()};
          dec_pred->ObserveRemapSlot(robs);
        }

        // Feed decoded member's copy-span pairs (which are 100% identical to
        // trace because every active remapped ID matched!).
        std::vector<SlotSpanPairs> ssp(m.num_bases);
        for (uint32_t sl = 0; sl < m.num_bases; ++sl) {
          const Base& base = t.bases[m.first_base + sl];
          ssp[sl] = {base.member, t.members[base.member].max_id + 1,
                     span_pairs_per_slot[sl].data(),
                     span_pairs_per_slot[sl].size()};
        }
        dec_pred->ObserveFinishedMember({mi, m.max_id, ssp.data(), ssp.size()});
      }
      if (rc.exhausted() || rc.consumed_size() != stream.size()) {
        res.error = "range decoder did not consume stream exactly";
        return res;
      }
      if (std::fabs(dc.bits - enc_bits) > 1e-6) {
        res.error = "decoder model bits differ from encoder";
        return res;
      }
    }

    if (blk.stage == 1 && opts.scope == Scope::kStage1PlusBlock) {
      enc_s1_parts.push_back(enc_pred->ExportStage1Snapshot());
      dec_s1_parts.push_back(dec_pred->ExportStage1Snapshot());
    }
    res.total_coded_bytes += stream.size();
    res.total_model_bits += enc_bits;
  }

  res.ok = true;
  return res;
}

// ---- Registered Experiments -------------------------------------------------
bool GetRemapScoreOptions(const std::string& name, RemapScoreOptions* out) {
  RemapScoreOptions o;
  o.name = name;
  if (name == "remap-baseline") {
    o.scope = Scope::kLocalOnly;
    o.fidelity = Fidelity::kExactRunsOvs;
    o.use_local_coder = false;
    o.use_base_rank = false;
    o.use_split_first = false;
    o.use_target_contig = false;
    o.use_signed_delta = false;
    o.as_format_option = false;
  } else if (name == "remap-local-exact") {
    o.scope = Scope::kLocalOnly;
    o.fidelity = Fidelity::kExactRunsOvs;
    o.use_local_coder = true;
  } else if (name == "remap-prior-exact-block") {
    o.scope = Scope::kBlockOnly;
    o.fidelity = Fidelity::kExactRunsOvs;
    o.edge_source = EdgeSource::kRemapAndSpans;
    o.use_local_coder = true;
  } else if (name == "remap-control-id64") {
    o.scope = Scope::kLocalOnly;
    o.fidelity = Fidelity::kActiveEquiv;
    o.max_run_gap = 64;
    o.use_local_coder = true;
  } else if (name == "remap-prior-block-rmonly") {
    o.scope = Scope::kBlockOnly;
    o.fidelity = Fidelity::kActiveEquiv;
    o.edge_source = EdgeSource::kRemapOnly;
    o.max_run_gap = 64;
    o.use_local_coder = true;
  } else if (name == "remap-prior-block-full") {
    o.scope = Scope::kBlockOnly;
    o.fidelity = Fidelity::kActiveEquiv;
    o.edge_source = EdgeSource::kRemapAndSpans;
    o.max_run_gap = 64;
    o.use_local_coder = true;
  } else if (name == "remap-prior-s1s2-rmonly" || name == "remap-prior-s1s2-rmonly-wide") {
    o.tier1_lookups = name == "remap-prior-s1s2-rmonly-wide";
    o.scope = Scope::kStage1PlusBlock;
    o.fidelity = Fidelity::kActiveEquiv;
    o.edge_source = EdgeSource::kRemapOnly;
    o.max_run_gap = 64;
    o.use_local_coder = true;
  } else if (name == "remap-prior-s1s2-full") {
    o.scope = Scope::kStage1PlusBlock;
    o.fidelity = Fidelity::kActiveEquiv;
    o.edge_source = EdgeSource::kRemapAndSpans;
    o.max_run_gap = 64;
    o.use_local_coder = true;
  } else if (name == "remap-prior-s1s2-norank") {
    o.scope = Scope::kStage1PlusBlock;
    o.fidelity = Fidelity::kActiveEquiv;
    o.edge_source = EdgeSource::kRemapAndSpans;
    o.max_run_gap = 64;
    o.use_local_coder = true;
    o.use_base_rank = false;
  } else if (name == "remap-prior-s1s2-1cand" || name == "remap-prior-s1s2-1cand-wide") {
    o.tier1_lookups = name == "remap-prior-s1s2-1cand-wide";
    o.scope = Scope::kStage1PlusBlock;
    o.fidelity = Fidelity::kActiveEquiv;
    o.edge_source = EdgeSource::kRemapAndSpans;
    o.max_run_gap = 64;
    o.use_local_coder = true;
    o.graph_opts.one_candidate_only = true;
  } else if (name == "remap-control-idinf") {
    o.scope = Scope::kLocalOnly;
    o.fidelity = Fidelity::kActiveEquiv;
    o.max_run_gap = 0x3fffffffu;
    o.use_local_coder = true;
  } else if (name == "remap-prior-s1s2-gapinf") {
    o.scope = Scope::kStage1PlusBlock;
    o.fidelity = Fidelity::kActiveEquiv;
    o.edge_source = EdgeSource::kRemapAndSpans;
    o.max_run_gap = 0x3fffffffu;
    o.use_local_coder = true;
  } else if (name == "remap-oracle-crossblock") {
    o.scope = Scope::kCrossBlockOracle;
    o.fidelity = Fidelity::kActiveEquiv;
    o.edge_source = EdgeSource::kRemapAndSpans;
    o.max_run_gap = 64;
    o.use_local_coder = true;
    o.as_format_option = false;
    o.oracle_zero_signal = true;
    o.graph_opts.max_bfs_depth = 6;
    o.graph_opts.max_bfs_visited = 256;
    o.graph_opts.max_edges_per_node = 4096;
    o.graph_opts.one_candidate_only = true;
  } else {
    return false;
  }
  *out = o;
  return true;
}

std::vector<std::string> RemapExperimentNames() {
  return {
      "remap-baseline",
      "remap-oracle-bounds",
      "remap-local-exact",
      "remap-prior-exact-block",
      "remap-control-id64",
      "remap-prior-block-rmonly",
      "remap-prior-block-full",
      "remap-prior-s1s2-rmonly",
      "remap-prior-s1s2-rmonly-wide",
      "remap-prior-s1s2-full",
      "remap-prior-s1s2-norank",
      "remap-prior-s1s2-1cand",
      "remap-prior-s1s2-1cand-wide",
      "remap-control-idinf",
      "remap-prior-s1s2-gapinf",
  };
}

namespace {
void AddRow(Report* r, const std::string& name, CostKind kind, double val,
            const char* unit) {
  r->rows.push_back({name, kind, val, unit});
}

void EmitScoreReport(const RemapScore& s, const RemapScoreOptions& opts,
                     Report* out) {
  AddRow(out, "total_slots", CostKind::kCount, static_cast<double>(s.total_slots), "count");
  AddRow(out, "remapped_slots", CostKind::kCount, static_cast<double>(s.remapped_slots), "count");
  AddRow(out, "prior_offered_slots", CostKind::kCount, static_cast<double>(s.prior_offered_slots), "count");
  AddRow(out, "prior_used_slots", CostKind::kCount, static_cast<double>(s.prior_used_slots), "count");
  AddRow(out, "baseline_remap", CostKind::kModelBits, s.baseline_bits / 8.0, "bytes");
  AddRow(out, "replayed_remap", s.cost_kind, s.replay_bits / 8.0, "bytes");
  AddRow(out, "coding_saving", s.cost_kind, s.coding_saving_bytes, "bytes");
  AddRow(out, "fixed_mappings_verified", CostKind::kCount, s.fixed_mappings_verified ? 1 : 0, "count");
  AddRow(out, "exact_table_verified", CostKind::kCount, s.exact_table_verified ? 1 : 0, "count");
  if (!opts.as_format_option) {
    if (opts.name == "remap-baseline") {
      AddRow(out, "baseline_reproduced", CostKind::kCount, s.baseline_reproduced ? 1 : 0, "count");
      out->notes.push_back(
          "baseline reconciliation: replays the pack's own 8 remap fields; "
          "baseline_reproduced is 1 when every slot's replayed cost equals its "
          "coded cost exactly");
    }
    return;
  }
  AddRow(out, "hypothetical.mode_signal", CostKind::kEstimate, s.mode_signal_bits / 8.0, "bytes");
  AddRow(out, "hypothetical.framing_change", CostKind::kEstimate, static_cast<double>(s.framing_bytes), "bytes");
  AddRow(out, "net_saving_if_adopted", CostKind::kEstimate, s.net_bytes, "bytes");
  AddRow(out, "blocks.with_bases", CostKind::kCount, s.blocks_with_bases, "count");
  AddRow(out, "blocks.improved", CostKind::kCount, s.blocks_improved, "count");
  AddRow(out, "blocks.regressed", CostKind::kCount, s.blocks_regressed, "count");
  AddRow(out, "blocks.worst_regression", CostKind::kEstimate, s.worst_block_regression_bytes, "bytes");
  AddRow(out, "mem.peak_block_history", CostKind::kCount, static_cast<double>(s.stats.peak_block_history_bytes), "bytes");
  AddRow(out, "mem.stage1_published", CostKind::kCount, static_cast<double>(s.stats.stage1_published_bytes), "bytes");
  AddRow(out, "cpu.bfs_nodes_visited", CostKind::kCount, static_cast<double>(s.stats.bfs_nodes_visited), "count");
  AddRow(out, "cpu.compositions", CostKind::kCount, static_cast<double>(s.stats.compositions), "count");
  AddRow(out, "cpu.distinct_id_scans", CostKind::kCount, static_cast<double>(s.stats.distinct_id_scans), "count");
  AddRow(out, "cpu.distinct_id_words", CostKind::kCount, static_cast<double>(s.stats.distinct_id_words), "count");
  out->notes.push_back(
      "net_saving_if_adopted = coding_saving - hypothetical.mode_signal - "
      "hypothetical.framing_change; mappings at every copy-span ID site stay fixed");
}

void EmitOracleBounds(const Trace& t, Report* out) {
  RemapScoreOptions base_opts;
  GetRemapScoreOptions("remap-baseline", &base_opts);
  const RemapScore base = ScoreRemap(t, base_opts);

  RemapScoreOptions xb_opts;
  GetRemapScoreOptions("remap-oracle-crossblock", &xb_opts);
  const RemapScore xb = ScoreRemap(t, xb_opts);

  // Framing change if remap cost dropped all the way to 0 bytes.
  int64_t zero_framing = 0;
  for (const Block& blk : t.blocks) {
    if (blk.stored) continue;
    double blk_rm = 0;
    for (int f = kUsesRemap; f <= kOvDelta; ++f) blk_rm += blk.field_bits[f];
    if (blk_rm <= 0) continue;
    const double est_bytes = static_cast<double>(blk.cmd_bytes) - blk_rm / 8.0;
    zero_framing +=
        static_cast<int64_t>(VarSize(static_cast<uint64_t>(
            est_bytes > 0 ? std::ceil(est_bytes) : 0.0))) -
        static_cast<int64_t>(VarSize(blk.cmd_bytes));
  }

  AddRow(out, "baseline_remap", CostKind::kModelBits, base.baseline_bits / 8.0, "bytes");
  AddRow(out, "oracle.remap_zero_ceiling", CostKind::kOracle,
         base.baseline_bits / 8.0 - static_cast<double>(zero_framing), "bytes");
  AddRow(out, "oracle.baseline_static_order0_saving", CostKind::kOracle,
         (base.baseline_bits - base.residual_static0_bits) / 8.0, "bytes");
  AddRow(out, "oracle.crossblock_prior_adaptive_saving", CostKind::kOracle,
         xb.coding_saving_bytes, "bytes");
  AddRow(out, "oracle.crossblock_prior_static0_saving", CostKind::kOracle,
         (base.baseline_bits - xb.residual_static0_bits) / 8.0, "bytes");
  out->notes.push_back(
      "optimistic/oracle bounds only (NOT practical decoder designs): "
      "remap_zero_ceiling eliminates remap completely; static_order0 ignores "
      "distribution cost; crossblock_prior breaks parallel block independence "
      "and omits prior/mode signalling");
}

}  // namespace

bool RunRemapExperiment(const Trace& t, const std::string& name, Report* out) {
  *out = Report{};
  out->experiment = name;
  if (name == "remap-oracle-bounds") {
    EmitOracleBounds(t, out);
    return true;
  }
  RemapScoreOptions opts;
  if (!GetRemapScoreOptions(name, &opts)) return false;
  const RemapScore s = ScoreRemap(t, opts);
  EmitScoreReport(s, opts, out);
  return true;
}

}  // namespace remap_exp
}  // namespace arixv_trace

#ifdef ARIXV_JOINT_BENCH
#include "arxp_live_tables.inc"
#endif
