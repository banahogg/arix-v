// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// ARXP v2 bulk encoder (docs/format-arxp.md §6): layout policy, copy
// planner and command-stream writer. The decoder is src/pack_bulk.cpp.
//
// Pipeline:
//  1. Scan every module (ScanIds): frames, ID positions, strict per-
//     instruction tokens (IDs masked).
//  2. Similarity order: a maximum spanning forest over shared
//     3-instruction n-grams, exact duplicates after their first occurrence.
//  3. Layout: compare independent hubs with three chained alternatives.
//     Stage 2 cuts similarity order by raw bytes or trial decode work.
//     Each coded stage-1 block is decoded again, and stage 2 plans
//     against the ID positions the decoder publishes (PublishStage1).
//  4. Per member, in coding order: duplicate, delta (copy spans against up
//     to kMaxBases earlier members, ID remap tables, sparse patches, literal
//     spans into the block's shared ARX2 residual), or a standalone ARX2
//     stream, whichever the estimates favour.
//  5. Blocks that do not compress are stored.
// All planner arithmetic is integer (milli-bytes), so output is identical on
// every host.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <numeric>
#include <queue>
#include <utility>
#include <vector>

#include "arixv/arixv.h"
#include "pack.h"
#include "pack_bulk.h"
#include "platform.h"
#include "range_coder.h"

#if !defined(ARIXV_ENCODER) || (ARIXV_ENCODER == 0)
#error "src/pack_bulk_encode.cpp requires -DARIXV_ENCODER=1"
#endif

namespace arixv {
inline namespace v1 {
namespace pack {
namespace bulk {
namespace {

constexpr uint32_t kNgram = 3;
constexpr size_t kMaxBucketCheck = 16;
constexpr uint32_t kMaxRunGap = 64;  // never fill more dead IDs in one run
constexpr uint32_t kDefaultParallelism = 8;
constexpr uint32_t kDefaultBudgetPct = 150;
constexpr uint32_t kNone = UINT32_MAX;

uint64_t Mix64(uint64_t h) {
  h ^= h >> 33;
  h *= 0xff51afd7ed558ccdull;
  h ^= h >> 33;
  h *= 0xc4ceb9fe1a85ec53ull;
  h ^= h >> 33;
  return h;
}

uint64_t HashBytes(const uint8_t* p, size_t n) {
  uint64_t h = Mix64(n);
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    uint64_t w;
    std::memcpy(&w, p + i, 8);
    h = Mix64(h ^ w);
  }
  for (; i < n; ++i) h = Mix64(h ^ p[i]);
  return h;
}

size_t VarSize(uint64_t v) {
  size_t n = 1;
  while (v >= 0x80) {
    v >>= 7;
    ++n;
  }
  return n;
}

void PutVar(std::vector<uint8_t>& out, uint64_t v) {
  while (v >= 0x80) {
    out.push_back(static_cast<uint8_t>(v | 0x80));
    v >>= 7;
  }
  out.push_back(static_cast<uint8_t>(v));
}

uint64_t ScalePct(uint64_t x, uint64_t pct) {
  return (x / 100) * pct + (x % 100) * pct / 100;
}

// ---- Module analysis --------------------------------------------------------
struct Mod {
  const uint8_t* data = nullptr;
  size_t size = 0;
  uint64_t hash = 0;
  bool structural = false;  // ScanIds succeeded: a copy base / delta target
  std::vector<uint32_t> words;  // whole module, native order
  std::vector<Frame> frames;
  std::vector<uint8_t> is_id;   // per body word
  std::vector<uint32_t> ids;    // ID positions (the normative scan)
  uint32_t max_id = 0;
  std::vector<uint64_t> tok;    // per frame, IDs masked

  const uint32_t* Body() const { return words.data() + 5; }
  uint32_t BodyWords() const {
    return words.size() > 5 ? static_cast<uint32_t>(words.size() - 5) : 0;
  }
  const uint32_t* Inst(uint32_t f) const { return Body() + frames[f].begin; }
  const uint8_t* Mask(uint32_t f) const {
    return is_id.data() + frames[f].begin;
  }
};

void Analyze(const ModuleView& v, Mod* m) {
  m->data = v.data;
  m->size = v.size;
  m->hash = HashBytes(v.data, v.size);
  if (!ScanIds(v.data, v.size, &m->ids, &m->max_id, &m->frames)) {
    m->ids.clear();
    m->frames.clear();
    return;
  }
  m->structural = true;
  m->words.resize(v.size / 4);
  std::memcpy(m->words.data(), v.data, v.size);
  m->is_id.assign(m->BodyWords(), 0);
  for (uint32_t p : m->ids) m->is_id[p] = 1;
  m->tok.resize(m->frames.size());
  for (uint32_t f = 0; f < m->frames.size(); ++f) {
    uint64_t h = Mix64(m->frames[f].nwords);
    const uint32_t* w = m->Inst(f);
    const uint8_t* mk = m->Mask(f);
    for (uint32_t i = 0; i < m->frames[f].nwords; ++i) {
      h = Mix64(h ^ (mk[i] ? 0x100000000ull : uint64_t{w[i]}));
    }
    m->tok[f] = h;
  }
}

uint64_t NgramKey(const Mod& m, uint32_t f) {
  uint64_t h = 0;
  for (uint32_t k = 0; k < kNgram; ++k) h = Mix64(h ^ m.tok[f + k]);
  return h;
}

bool SameBytes(const Mod& a, const Mod& b) {
  return a.size == b.size &&
         (a.size == 0 || std::memcmp(a.data, b.data, a.size) == 0);
}

// ---- Similarity order -------------------------------------------------------
struct Order {
  std::vector<uint32_t> order;   // every module once
  std::vector<int64_t> parent;   // most similar earlier module, or -1
  std::vector<uint64_t> weight;  // parent edge weight
  std::vector<uint32_t> dup_of;  // first identical module, or kNone
};

Order SimilarityOrder(const std::vector<Mod>& mods) {
  const uint32_t n = static_cast<uint32_t>(mods.size());
  Order res;
  res.parent.assign(n, -1);
  res.weight.assign(n, 0);
  res.dup_of.assign(n, kNone);
  // Exact duplicates: the lowest-index identical module.
  {
    std::vector<uint32_t> idx(n);
    std::iota(idx.begin(), idx.end(), 0u);
    std::sort(idx.begin(), idx.end(), [&](uint32_t a, uint32_t b) {
      if (mods[a].hash != mods[b].hash) return mods[a].hash < mods[b].hash;
      if (mods[a].size != mods[b].size) return mods[a].size < mods[b].size;
      return a < b;
    });
    std::vector<uint32_t> reps;
    for (size_t r = 0; r < n;) {
      size_t e = r + 1;
      while (e < n && mods[idx[e]].hash == mods[idx[r]].hash &&
             mods[idx[e]].size == mods[idx[r]].size) {
        ++e;
      }
      reps.clear();
      for (size_t a = r; a < e; ++a) {
        const uint32_t i = idx[a];
        bool dup = false;
        for (uint32_t j : reps) {
          if (SameBytes(mods[j], mods[i])) {
            res.dup_of[i] = j;
            res.parent[i] = j;
            res.weight[i] = std::max<uint64_t>(1, mods[i].size / 4);
            dup = true;
            break;
          }
        }
        if (!dup) reps.push_back(i);
      }
      r = e;
    }
  }
  std::vector<uint32_t> ustruct, unonstruct;
  for (uint32_t i = 0; i < n; ++i) {
    if (res.dup_of[i] != kNone) continue;
    if (mods[i].structural && mods[i].frames.size() >= kNgram) {
      ustruct.push_back(i);
    } else {
      unonstruct.push_back(i);
    }
  }
  const uint32_t u_count = static_cast<uint32_t>(ustruct.size());
  // Inverted n-gram index: groups of 2..95 modules sharing a key.
  std::vector<std::pair<uint64_t, uint32_t>> inv;
  {
    std::vector<uint64_t> keys;
    for (uint32_t ui = 0; ui < u_count; ++ui) {
      const Mod& m = mods[ustruct[ui]];
      const uint32_t nf = static_cast<uint32_t>(m.frames.size());
      keys.clear();
      for (uint32_t f = 0; f + kNgram <= nf; ++f) keys.push_back(NgramKey(m, f));
      std::sort(keys.begin(), keys.end());
      keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
      for (uint64_t k : keys) inv.push_back({k, ui});
    }
    std::sort(inv.begin(), inv.end());
  }
  std::vector<std::vector<std::pair<uint32_t, uint32_t>>> buckets(u_count);
  for (size_t r = 0; r < inv.size();) {
    size_t e = r + 1;
    while (e < inv.size() && inv[e].first == inv[r].first) ++e;
    if (e - r >= 2 && e - r < 96) {
      for (size_t a = r; a < e; ++a) {
        buckets[inv[a].second].push_back(
            {static_cast<uint32_t>(r), static_cast<uint32_t>(e)});
      }
    }
    r = e;
  }
  std::vector<std::vector<std::pair<uint32_t, uint32_t>>> adj(u_count);
  std::vector<uint64_t> degree(u_count, 0);
  {
    std::vector<uint32_t> counts(u_count, 0), touched;
    for (uint32_t ui = 0; ui < u_count; ++ui) {
      touched.clear();
      for (const auto& b : buckets[ui]) {
        for (uint32_t a = b.first; a < b.second; ++a) {
          const uint32_t vj = inv[a].second;
          if (vj == ui) continue;
          if (counts[vj]++ == 0) touched.push_back(vj);
        }
      }
      auto& nb = adj[ui];
      for (uint32_t vj : touched) {
        nb.push_back({counts[vj], vj});
        counts[vj] = 0;
      }
      std::sort(nb.begin(), nb.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first > b.first : a.second < b.second;
      });
      if (nb.size() > 16) nb.resize(16);
      for (size_t k = 0; k < std::min<size_t>(nb.size(), 8); ++k) {
        degree[ui] += nb[k].first;
      }
    }
  }
  // Prim-style growth: always take the unvisited module with the heaviest
  // edge to a visited one (lowest index on ties); with none, the unvisited
  // module of highest degree.
  std::vector<uint8_t> visited(u_count, 0);
  std::vector<uint32_t> best_w(u_count, 0);
  std::vector<int64_t> best_p(u_count, -1);
  std::vector<uint32_t> by_degree(u_count);
  std::iota(by_degree.begin(), by_degree.end(), 0u);
  std::sort(by_degree.begin(), by_degree.end(), [&](uint32_t a, uint32_t b) {
    return degree[a] != degree[b] ? degree[a] > degree[b] : a < b;
  });
  size_t deg_at = 0;
  // Max-heap of (weight, -index) entries; stale entries are skipped.
  std::vector<std::pair<uint32_t, int64_t>> heap;
  std::vector<uint32_t> struct_order;
  struct_order.reserve(u_count);
  for (uint32_t step = 0; step < u_count; ++step) {
    uint32_t pick = kNone;
    while (!heap.empty()) {
      std::pop_heap(heap.begin(), heap.end());
      const auto top = heap.back();
      heap.pop_back();
      const uint32_t u = static_cast<uint32_t>(-top.second);
      if (!visited[u] && best_w[u] == top.first) {
        pick = u;
        break;
      }
    }
    if (pick == kNone) {
      while (visited[by_degree[deg_at]]) ++deg_at;
      pick = by_degree[deg_at];
    }
    visited[pick] = 1;
    const uint32_t orig = ustruct[pick];
    struct_order.push_back(orig);
    if (best_p[pick] >= 0 && best_w[pick] >= 4) {
      res.parent[orig] = ustruct[static_cast<size_t>(best_p[pick])];
      res.weight[orig] = best_w[pick];
    }
    for (const auto& e : adj[pick]) {
      if (!visited[e.second] && e.first > best_w[e.second]) {
        best_w[e.second] = e.first;
        best_p[e.second] = pick;
        heap.push_back({e.first, -static_cast<int64_t>(e.second)});
        std::push_heap(heap.begin(), heap.end());
      }
    }
  }
  std::vector<std::vector<uint32_t>> dups(n);
  for (uint32_t i = 0; i < n; ++i) {
    if (res.dup_of[i] != kNone) dups[res.dup_of[i]].push_back(i);
  }
  res.order.reserve(n);
  for (const auto* list : {&struct_order, &unonstruct}) {
    for (uint32_t u : *list) {
      res.order.push_back(u);
      for (uint32_t d : dups[u]) res.order.push_back(d);
    }
  }
  return res;
}

// ---- Delta plans ------------------------------------------------------------
struct Run {
  uint32_t start, count;
  int32_t delta;
};
struct Override {
  uint32_t id, target;
};
struct BasePlan {
  uint32_t local = 0;  // global member index within the block's view
  bool remap = false;
  std::vector<Run> runs;
  std::vector<Override> ovs;
};
struct Patch {
  uint32_t off, new_word, cur_word;
};
struct Span {
  bool copy = false;
  uint32_t slot = 0, src = 0, len = 0;
  std::vector<Patch> patches;
};
struct DeltaPlan {
  bool use = false;
  std::vector<BasePlan> bases;
  bool same_hdr = true;
  uint32_t w1 = 0, w2 = 0, w4 = 0;
  int32_t bound_delta = 0;
  std::vector<Span> spans;
  std::vector<uint32_t> residual;
  uint64_t copied = 0;
};

// Byte size of the plan's commands as plain varints: the planner's cost
// model (the range-coded stream is about 0.72 of it).
size_t EstimateBytes(const DeltaPlan& dp, uint32_t g) {
  size_t sz = VarSize(dp.bases.size());
  for (const BasePlan& b : dp.bases) sz += VarSize(g - b.local);
  sz += 1 + (dp.same_hdr ? 0
                         : VarSize(dp.w1) + VarSize(dp.w2) + VarSize(dp.w4));
  sz += VarSize(ZigZag(dp.bound_delta));
  for (const BasePlan& b : dp.bases) {
    sz += 1;
    if (!b.remap) continue;
    sz += VarSize(b.runs.size());
    uint32_t prev_end = 0;
    int32_t prev_d = 0;
    for (const Run& r : b.runs) {
      sz += VarSize(r.start - prev_end) + VarSize(r.count - 1) +
            VarSize(ZigZag(static_cast<int32_t>(static_cast<uint32_t>(r.delta) -
                                                static_cast<uint32_t>(prev_d))));
      prev_end = r.start + r.count;
      prev_d = r.delta;
    }
    sz += VarSize(b.ovs.size());
    uint32_t prev = 0;
    int32_t prev_od = 0;
    for (size_t i = 0; i < b.ovs.size(); ++i) {
      const Override& o = b.ovs[i];
      sz += VarSize(i == 0 ? o.id : o.id - prev - 1);
      const int32_t d = static_cast<int32_t>(o.target - o.id);
      sz += VarSize(ZigZag(static_cast<int32_t>(static_cast<uint32_t>(d) -
                                                static_cast<uint32_t>(prev_od))));
      prev = o.id;
      prev_od = d;
    }
  }
  uint32_t cur = 0;
  std::vector<uint32_t> expected(dp.bases.size(), 0), pdelta(dp.bases.size(), 0);
  for (const Span& sp : dp.spans) {
    if (!sp.copy) {
      sz += VarSize(uint64_t{sp.len} << 2);
      continue;
    }
    if (sp.slot != cur) {
      sz += VarSize((uint64_t{sp.slot} << 2) | 3);
      cur = sp.slot;
    }
    sz += VarSize((uint64_t{sp.len} << 2) | 1);
    sz += VarSize(ZigZag(static_cast<int32_t>(sp.src - expected[cur])));
    expected[cur] = sp.src + sp.len;
    if (sp.patches.empty()) continue;
    sz += VarSize(sp.patches.size());
    uint32_t prev = 0;
    for (size_t i = 0; i < sp.patches.size(); ++i) {
      const Patch& p = sp.patches[i];
      const uint32_t skip = i == 0 ? p.off : p.off - prev - 1;
      prev = p.off;
      const uint32_t delta = p.new_word - p.cur_word;
      if (delta == pdelta[cur]) {
        sz += VarSize(uint64_t{skip} << 1);
      } else {
        sz += VarSize(uint64_t{skip} << 1) +
              VarSize(ZigZag(static_cast<int32_t>(delta)));
        pdelta[cur] = delta;
      }
    }
  }
  return sz;
}

size_t RemapBytes(const std::vector<Run>& runs,
                  const std::vector<Override>& ovs) {
  size_t sz = 1 + VarSize(runs.size()) + VarSize(ovs.size());
  uint32_t prev_end = 0;
  int32_t prev_d = 0;
  for (const Run& r : runs) {
    sz += VarSize(r.start - prev_end) + VarSize(r.count - 1) +
          VarSize(ZigZag(static_cast<int32_t>(static_cast<uint32_t>(r.delta) -
                                              static_cast<uint32_t>(prev_d))));
    prev_end = r.start + r.count;
    prev_d = r.delta;
  }
  uint32_t prev = 0;
  int32_t prev_od = 0;
  for (size_t i = 0; i < ovs.size(); ++i) {
    sz += VarSize(i == 0 ? ovs[i].id : ovs[i].id - prev - 1);
    const int32_t d = static_cast<int32_t>(ovs[i].target - ovs[i].id);
    sz += VarSize(ZigZag(static_cast<int32_t>(static_cast<uint32_t>(d) -
                                              static_cast<uint32_t>(prev_od))));
    prev = ovs[i].id;
    prev_od = d;
  }
  return sz;
}

// Piecewise-constant ID map (delta runs plus point overrides) from the
// observed (base ID, target ID) pairs of the copied spans. Leaves `remap`
// false when sparse patches alone are estimated to be cheaper.
void BuildRemap(std::vector<std::pair<uint32_t, uint32_t>>& pairs,
                BasePlan* bp, std::vector<uint32_t>* map, uint32_t map_size,
                int32_t remap_pm = 1000, int32_t patch_pm = 1000) {
  bp->runs.clear();
  bp->ovs.clear();
  bp->remap = false;
  size_t raw_diffs = 0;
  for (const auto& pr : pairs) raw_diffs += pr.first != pr.second;
  if (raw_diffs == 0) return;
  std::sort(pairs.begin(), pairs.end());
  struct Active {
    uint32_t b, t;
    int32_t d;
  };
  std::vector<Active> act;
  size_t errs = 0;
  for (size_t i = 0; i < pairs.size();) {
    size_t j = i;
    while (j < pairs.size() && pairs[j].first == pairs[i].first) ++j;
    uint32_t best_t = pairs[i].second;
    size_t best = 0;
    for (size_t k = i; k < j;) {
      size_t m = k;
      while (m < j && pairs[m].second == pairs[k].second) ++m;
      if (m - k > best) {
        best = m - k;
        best_t = pairs[k].second;
      }
      k = m;
    }
    act.push_back({pairs[i].first, best_t,
                   static_cast<int32_t>(best_t - pairs[i].first)});
    errs += (j - i) - best;
    i = j;
  }
  // Isolated glitches inside a run become overrides.
  std::vector<uint8_t> ov(act.size(), 0);
  for (size_t i = 1; i + 1 < act.size(); ++i) {
    if (act[i - 1].d == act[i + 1].d && act[i].d != act[i - 1].d &&
        act[i + 1].b - act[i - 1].b <= kMaxRunGap && !ov[i - 1]) {
      ov[i] = 1;
    }
  }
  // Equal-delta neighbours (gaps up to kMaxRunGap) collapse into runs.
  for (size_t i = 0; i < act.size();) {
    if (ov[i]) {
      ++i;
      continue;
    }
    const int32_t d = act[i].d;
    const uint32_t start = act[i].b;
    uint32_t end = start;
    size_t in_run = 1;
    size_t j = i + 1;
    while (j < act.size()) {
      if (ov[j]) {
        size_t next = j + 1;
        while (next < act.size() && ov[next]) ++next;
        if (next < act.size() && act[next].d == d &&
            act[next].b - end <= kMaxRunGap) {
          j = next;
          end = act[j].b;
          ++in_run;
          ++j;
          continue;
        }
        break;
      }
      if (act[j].d != d || act[j].b - end > kMaxRunGap) break;
      end = act[j].b;
      ++in_run;
      ++j;
    }
    if (d != 0) {
      if (in_run == 1) {
        bp->ovs.push_back({start, act[i].t});
      } else {
        bp->runs.push_back({start, end - start + 1, d});
      }
    }
    i = j;
  }
  for (size_t k = 0; k < act.size(); ++k) {
    if (ov[k] && act[k].d != 0) bp->ovs.push_back({act[k].b, act[k].t});
  }
  std::sort(bp->ovs.begin(), bp->ovs.end(),
            [](const Override& a, const Override& b) { return a.id < b.id; });
  if (remap_pm == 1000 && patch_pm == 1000
          ? RemapBytes(bp->runs, bp->ovs) + errs * 3 >= raw_diffs * 2
          : static_cast<int64_t>(RemapBytes(bp->runs, bp->ovs)) * remap_pm +
                    static_cast<int64_t>(errs) * 3 * patch_pm >=
                static_cast<int64_t>(raw_diffs) * 2 * patch_pm) {
    bp->runs.clear();
    bp->ovs.clear();
    return;
  }
  bp->remap = true;
  map->resize(map_size);
  for (uint32_t i = 0; i < map_size; ++i) (*map)[i] = i;
  for (const Run& r : bp->runs) {
    for (uint32_t b = r.start; b < r.start + r.count; ++b) {
      (*map)[b] = b + static_cast<uint32_t>(r.delta);
    }
  }
  for (const Override& o : bp->ovs) (*map)[o.id] = o.target;
}

// ---- Matcher ----------------------------------------------------------------
bool SameStrict(const Mod& a, uint32_t fa, const Mod& b, uint32_t fb) {
  if (a.tok[fa] != b.tok[fb]) return false;
  const uint32_t nw = a.frames[fa].nwords;
  if (nw != b.frames[fb].nwords) return false;
  const uint32_t* wa = a.Inst(fa);
  const uint32_t* wb = b.Inst(fb);
  const uint8_t* ma = a.Mask(fa);
  const uint8_t* mb = b.Mask(fb);
  for (uint32_t i = 0; i < nw; ++i) {
    if (ma[i] != mb[i] || (!ma[i] && wa[i] != wb[i])) return false;
  }
  return true;
}

// Literal (non-ID) words that differ, or -1 if the opcodes differ.
int LiteralDiffs(const Mod& a, uint32_t fa, const Mod& b, uint32_t fb) {
  const uint32_t* wa = a.Inst(fa);
  const uint32_t* wb = b.Inst(fb);
  if (wa[0] != wb[0]) return -1;
  const uint8_t* ma = a.Mask(fa);
  const uint8_t* mb = b.Mask(fb);
  int diffs = 0;
  for (uint32_t i = 1; i < a.frames[fa].nwords; ++i) {
    diffs += ma[i] != mb[i] || (!ma[i] && wa[i] != wb[i]);
  }
  return diffs;
}

// Open-addressing map from n-gram key to a list of (base, frame) sites.
class Index {
 public:
  struct Site {
    uint32_t base, frame;
  };
  void Add(uint64_t key, Site s) {
    if ((used_ + 1) * 2 > keys_.size()) Grow();
    size_t i = Slot(key);
    if (lists_idx_[i] == kNone) {
      keys_[i] = key;
      lists_idx_[i] = static_cast<uint32_t>(lists_.size());
      lists_.emplace_back();
      ++used_;
    }
    auto& l = lists_[lists_idx_[i]];
    if (l.size() < 256) l.push_back(s);
  }
  const std::vector<Site>* Find(uint64_t key) const {
    if (keys_.empty()) return nullptr;
    const size_t i = Slot(key);
    return lists_idx_[i] == kNone ? nullptr : &lists_[lists_idx_[i]];
  }

 private:
  size_t Slot(uint64_t key) const {
    const size_t mask = keys_.size() - 1;
    size_t i = static_cast<size_t>(Mix64(key)) & mask;
    while (lists_idx_[i] != kNone && keys_[i] != key) i = (i + 1) & mask;
    return i;
  }
  void Grow() {
    const size_t cap = keys_.empty() ? 1024 : keys_.size() * 2;
    std::vector<uint64_t> old_keys = std::move(keys_);
    std::vector<uint32_t> old_idx = std::move(lists_idx_);
    keys_.assign(cap, 0);
    lists_idx_.assign(cap, kNone);
    for (size_t i = 0; i < old_keys.size(); ++i) {
      if (old_idx[i] == kNone) continue;
      const size_t s = Slot(old_keys[i]);
      keys_[s] = old_keys[i];
      lists_idx_[s] = old_idx[i];
    }
  }
  std::vector<uint64_t> keys_;
  std::vector<uint32_t> lists_idx_;
  std::vector<std::vector<Site>> lists_;
  size_t used_ = 0;
};

// Integer cost model for post-remap span planning (extending copy spans with
// patches vs cutting them into the ARX2 residual). Costs are in milli-bytes;
// work units match the block scheduler (60 = 15 * 4 extra units per residual
// word relative to a copied word). Byte slopes are calibrated against traced
// command-stream model bits (scripts/bench/arxp_span_calibration.py).
struct SpanCost {
  bool refine = false;
  int64_t time_w = 0;        // milli-bytes per work unit (0 = pure size)
  bool delta_time = false;   // apply time_w to the delta-vs-ARX2 decision
  // Research price scales (PlanTuning, permille); 1000 is production.
  int32_t lit_pm = 1000, match_pm = 1000, kind_pm = 1000, ppos_pm = 1000,
          pval_pm = 1000, remap_pm = 1000, cmd_pm = 1000, frame_pm = 1000;
};

// Scales a production estimate; the identity at 1000 keeps production exact.
int64_t Pm(int64_t x, int32_t pm) { return pm == 1000 ? x : x * pm / 1000; }

constexpr int64_t kResWordWork = 60;  // 15 * 4 bytes (block work model)

SpanCost MakeSpanCost(uint8_t mode, uint64_t budget) {
  switch (mode) {
    case kSpanPlanLegacy:
      return {false, 0, false};
    case kSpanPlanSize:
      return {true, 0, false};
    case kSpanPlanFast:
      return {true, 8, false};
    case kSpanPlanFastAccept:
      return {true, 4, true};
    case kSpanPlanTw4:
      return {true, 4, false};
    case kSpanPlanAuto:
    default: {
      // At default latency_budget_pct (150%) and above, prioritize maximum
      // compression (time_w = 0). When the caller tightens latency_budget_pct
      // below 150%, scale time weight linearly from 0 at 150% up to 8 at 100%.
      const int64_t tw =
          budget >= 150
              ? 0
              : static_cast<int64_t>(
                    (150 - std::max<uint64_t>(100, budget)) * 8 / 50);
      return {true, tw, false};
    }
  }
}

// Estimated range-coded bytes (milli-bytes) of a patch skip position
// (patch_skip: gamma(skip + 1), calibrated to traced model bits).
int64_t PatchPosBytesMb(uint32_t skip) {
  if (skip == 0) return 180;
  const uint32_t sbw = BitWidth(skip + 1u);
  if (sbw == 2) return 275;
  return 200 * static_cast<int64_t>(sbw);
}

// Estimated range-coded bytes (milli-bytes) of a patch value
// (patch_same_delta + patch_delta, calibrated to traced model bits).
int64_t PatchValBytesMb(uint32_t delta, bool same_delta) {
  if (same_delta) return 65;
  const uint32_t z = ZigZag(static_cast<int32_t>(delta));
  const uint32_t bw = BitWidth(z);
  if (bw >= 32) return 4700;
  if (bw <= 16) return 280 + 130 * static_cast<int64_t>(bw);
  return 2360 + 230 * static_cast<int64_t>(bw - 16);
}

int64_t PatchBytesMb(uint32_t skip, uint32_t delta, bool same_delta,
                     const SpanCost& sc) {
  return Pm(PatchPosBytesMb(skip), sc.ppos_pm) +
         Pm(PatchValBytesMb(delta, same_delta), sc.pval_pm);
}

// Estimated decode work units of one patch record (relative to kResWordWork).
int64_t PatchWork(uint32_t delta, bool same_delta) {
  if (same_delta) return 25;
  const uint32_t z = ZigZag(static_cast<int32_t>(delta));
  const uint32_t bw = BitWidth(z);
  return 60 + (bw > 8 ? 4 * static_cast<int64_t>(bw - 8) : 0);
}

int64_t PatchCost(uint32_t skip, uint32_t delta, bool same_delta,
                  const SpanCost& sc) {
  return PatchBytesMb(skip, delta, same_delta, sc) +
         sc.time_w * PatchWork(delta, same_delta);
}

// Bundle of deterministic integer costs for post-remap span refinement.
struct SpanPricing {
  SpanCost sc;
  int64_t res_word_cost = 0;     // per residual word (bytes + time)
  int64_t lit_frame_cost = 0;    // literal span command framing (~900 mB)
  int64_t copy_off_cost = 0;     // copy span framing with src_delta (~3050 mB)
  int64_t prefix_shift_cost = 0; // shifting a copy span's src (~1170 mB)
  int64_t split_cost = 0;        // interior split = lit + copy_off (~3950 mB)
  int64_t edge_draw = 0;         // max drawdown during edge extension
};

SpanPricing MakeSpanPricing(int64_t bpw, const SpanCost& sc) {
  SpanPricing p;
  p.sc = sc;
  const int64_t res_word_bytes =
      Pm(std::max<int64_t>(600, bpw * 125 / 100), sc.lit_pm);
  p.res_word_cost = res_word_bytes + sc.time_w * kResWordWork;
  p.lit_frame_cost = Pm(900, sc.frame_pm) + sc.time_w * 40;
  p.copy_off_cost = Pm(3050, sc.frame_pm) + sc.time_w * 80;
  p.prefix_shift_cost = Pm(1170, sc.frame_pm) + sc.time_w * 30;
  p.split_cost = p.lit_frame_cost + p.copy_off_cost;
  p.edge_draw = 8000 + sc.time_w * 480;
  return p;
}

// Lightweight non-owning context shared by all post-remap span refinement
// helpers (both Matcher::Plan and the unit-test hooks).
struct SpanContext {
  const uint32_t* target_body = nullptr;
  uint32_t target_words = 0;
  const Frame* frames = nullptr;
  size_t nframes = 0;
  const SpanBaseInput* bases = nullptr;
  size_t nbases = 0;
  SpanPricing pricing;

  void SimRange(uint32_t slot, uint32_t bw, uint32_t len,
                std::vector<uint32_t>* sim) const {
    const SpanBaseInput& b = bases[slot];
    sim->assign(b.body + bw, b.body + bw + len);
    if (b.map && b.nids) {
      const uint32_t* it = std::lower_bound(b.ids, b.ids + b.nids, bw);
      const uint32_t* end = std::lower_bound(it, b.ids + b.nids, bw + len);
      for (; it != end; ++it) (*sim)[*it - bw] = b.map[b.body[*it]];
    }
  }

  uint32_t MappedWord(const SpanBaseInput& b, size_t& id_idx,
                      uint32_t pos) const {
    uint32_t w = b.body[pos];
    if (b.map && b.nids) {
      while (id_idx < b.nids && b.ids[id_idx] < pos) ++id_idx;
      if (id_idx < b.nids && b.ids[id_idx] == pos) w = b.map[w];
    }
    return w;
  }

  uint32_t MappedWordRev(const SpanBaseInput& b, size_t& id_idx,
                         uint32_t pos) const {
    uint32_t w = b.body[pos];
    if (b.map && b.nids) {
      while (id_idx > 0 && b.ids[id_idx - 1] > pos) --id_idx;
      if (id_idx > 0 && b.ids[id_idx - 1] == pos) w = b.map[w];
    }
    return w;
  }

  // Finds the last differing word inside copy span [bw, bw+len) vs
  // target[tw, tw+len). Returns true if any patch exists, setting *last_off
  // (in [0, len)) and *last_delta.
  bool LastPatchInSpan(uint32_t slot, uint32_t tw, uint32_t bw, uint32_t len,
                       uint32_t* last_off, uint32_t* last_delta) const {
    const SpanBaseInput& b = bases[slot];
    size_t id_idx = (b.map && b.nids)
                        ? static_cast<size_t>(
                              std::lower_bound(b.ids, b.ids + b.nids,
                                               bw + len) -
                              b.ids)
                        : 0;
    for (uint32_t i = len; i-- > 0;) {
      const uint32_t mw = MappedWordRev(b, id_idx, bw + i);
      const uint32_t tv = target_body[tw + i];
      if (mw != tv) {
        *last_off = i;
        *last_delta = tv - mw;
        return true;
      }
    }
    return false;
  }
};

// Pass 1: Extend each copy span forward and backward across adjacent literal
// instructions on target instruction boundaries.
void ExtendCopySpanEdges(const SpanContext& ctx, std::vector<SpanRef>* wspans) {
  const SpanPricing& pr = ctx.pricing;
  std::vector<uint32_t> slot_pdelta(ctx.nbases, 0);
  std::vector<uint8_t> slot_have_p(ctx.nbases, 0);

  for (size_t idx = 0; idx < wspans->size(); ++idx) {
    SpanRef& w = (*wspans)[idx];
    const SpanBaseInput& b = ctx.bases[w.slot];
    const uint32_t next_tw =
        (idx + 1 < wspans->size()) ? (*wspans)[idx + 1].tw : ctx.target_words;

    // Seed patch state from the tail of `w` (or the slot's carried pdelta).
    uint32_t tail_off = 0, tail_d = 0;
    const bool span_has_tail =
        ctx.LastPatchInSpan(w.slot, w.tw, w.bw, w.len, &tail_off, &tail_d);
    if (span_has_tail) {
      slot_pdelta[w.slot] = tail_d;
      slot_have_p[w.slot] = 1;
    }

    // Forward edge extension.
    if (w.tw + w.len < next_tw && w.bw + w.len < b.body_words) {
      const uint32_t t_end = w.t_inst + w.t_len;
      const uint32_t cur_bw = w.bw + w.len;
      size_t id_idx = (b.map && b.nids)
                          ? static_cast<size_t>(
                                std::lower_bound(b.ids, b.ids + b.nids,
                                                 cur_bw) -
                                b.ids)
                          : 0;
      int64_t acc = 0, best_acc = 0;
      uint32_t best_w = 0, best_i = 0, add_w = 0, add_i = 0;
      uint32_t last_d = slot_pdelta[w.slot];
      bool have_d = slot_have_p[w.slot] != 0;
      bool in_span_p = span_has_tail;
      uint32_t prev_off = tail_off;
      uint32_t best_d = last_d;
      bool best_have_d = have_d;
      while (t_end + add_i < ctx.nframes) {
        const Frame& fr = ctx.frames[t_end + add_i];
        if (fr.nwords > next_tw - fr.begin) break;
        if (fr.nwords > b.body_words - (cur_bw + add_w)) break;
        int64_t pcost = 0;
        for (uint32_t i = 0; i < fr.nwords; ++i) {
          const uint32_t mw = ctx.MappedWord(b, id_idx, cur_bw + add_w + i);
          const uint32_t tv = ctx.target_body[fr.begin + i];
          if (mw != tv) {
            const uint32_t off = w.len + add_w + i;
            const uint32_t d = tv - mw;
            const uint32_t skip = in_span_p ? off - prev_off - 1 : off;
            const bool same = have_d && d == last_d;
            pcost += PatchCost(skip, d, same, pr.sc);
            last_d = d;
            have_d = true;
            prev_off = off;
            in_span_p = true;
          }
        }
        acc += int64_t{fr.nwords} * pr.res_word_cost - pcost;
        add_w += fr.nwords;
        ++add_i;
        if (acc > best_acc) {
          best_acc = acc;
          best_w = add_w;
          best_i = add_i;
          best_d = last_d;
          best_have_d = have_d;
        }
        if (acc < best_acc - pr.edge_draw) break;
      }
      if (best_w > 0) {
        w.len += best_w;
        w.t_len += best_i;
        if (best_have_d) {
          slot_pdelta[w.slot] = best_d;
          slot_have_p[w.slot] = 1;
        }
      }
    }

    // Backward edge extension: track actual leftward patch distances so every
    // adjacent patch pair uses its true inter-patch skip (not a fixed 1).
    const uint32_t prev_tw =
        idx > 0 ? (*wspans)[idx - 1].tw + (*wspans)[idx - 1].len : 0;
    if (w.tw > prev_tw && w.bw > 0) {
      size_t id_idx = (b.map && b.nids)
                          ? static_cast<size_t>(
                                std::lower_bound(b.ids, b.ids + b.nids, w.bw) -
                                b.ids)
                          : 0;
      int64_t acc = 0, best_acc = 0;
      uint32_t best_w = 0, best_i = 0, add_w = 0, add_i = 0;
      uint32_t last_d = 0, prev_dist = 0;
      bool have_p = false;
      while (w.t_inst > add_i) {
        const Frame& fr = ctx.frames[w.t_inst - add_i - 1];
        if (fr.begin < prev_tw) break;
        if (fr.nwords > w.bw - add_w) break;
        int64_t pcost = 0;
        const uint32_t base_start = w.bw - add_w - fr.nwords;
        for (uint32_t i = fr.nwords; i-- > 0;) {
          const uint32_t mw = ctx.MappedWordRev(b, id_idx, base_start + i);
          const uint32_t tv = ctx.target_body[fr.begin + i];
          if (mw != tv) {
            const uint32_t dist = add_w + (fr.nwords - 1 - i);
            const uint32_t skip = have_p ? dist - prev_dist - 1 : dist;
            const uint32_t d = tv - mw;
            const bool same = have_p && d == last_d;
            pcost += PatchCost(skip, d, same, pr.sc);
            last_d = d;
            prev_dist = dist;
            have_p = true;
          }
        }
        acc += int64_t{fr.nwords} * pr.res_word_cost - pcost;
        add_w += fr.nwords;
        ++add_i;
        if (acc > best_acc) {
          best_acc = acc;
          best_w = add_w;
          best_i = add_i;
        }
        if (acc < best_acc - pr.edge_draw) break;
      }
      if (best_w > 0) {
        w.tw -= best_w;
        w.bw -= best_w;
        w.len += best_w;
        w.t_inst -= best_i;
        w.t_len += best_i;
      }
    }
  }
}

// Pass 2: Coalesce touching same-base spans and bridge equal-word literal gaps
// between same-base spans when patching the gap beats cutting and restarting.
void BridgeAndCoalesceSpans(const SpanContext& ctx,
                            std::vector<SpanRef>* wspans) {
  if (wspans->size() < 2) return;
  const SpanPricing& pr = ctx.pricing;
  std::vector<SpanRef> merged;
  merged.reserve(wspans->size());
  std::vector<uint32_t> sim;
  std::vector<uint32_t> slot_pdelta(ctx.nbases, 0);
  std::vector<uint8_t> slot_have_p(ctx.nbases, 0);

  for (const SpanRef& w : *wspans) {
    if (!merged.empty() && merged.back().slot == w.slot) {
      SpanRef& prev = merged.back();
      const uint32_t tw_end = prev.tw + prev.len;
      const uint32_t bw_end = prev.bw + prev.len;
      if (w.tw == tw_end && w.bw == bw_end) {
        prev.len += w.len;
        prev.t_len += w.t_len;
        uint32_t lo = 0, ld = 0;
        if (ctx.LastPatchInSpan(w.slot, w.tw, w.bw, w.len, &lo, &ld)) {
          slot_pdelta[w.slot] = ld;
          slot_have_p[w.slot] = 1;
        }
        continue;
      }
      if (w.tw > tw_end && w.bw > bw_end &&
          (w.tw - tw_end) == (w.bw - bw_end)) {
        const uint32_t gap = w.tw - tw_end;
        uint32_t tail_off = 0, tail_d = 0;
        const bool prev_has_p = ctx.LastPatchInSpan(
            prev.slot, prev.tw, prev.bw, prev.len, &tail_off, &tail_d);
        uint32_t last_d = prev_has_p ? tail_d : slot_pdelta[w.slot];
        bool have_d = prev_has_p || slot_have_p[w.slot] != 0;
        bool in_span_p = prev_has_p;
        uint32_t prev_off = tail_off;

        ctx.SimRange(w.slot, bw_end, gap, &sim);
        int64_t patch_cost = 0;
        for (uint32_t i = 0; i < gap; ++i) {
          if (sim[i] != ctx.target_body[tw_end + i]) {
            const uint32_t off = prev.len + i;
            const uint32_t d = ctx.target_body[tw_end + i] - sim[i];
            const uint32_t skip = in_span_p ? off - prev_off - 1 : off;
            const bool same = have_d && d == last_d;
            patch_cost += PatchCost(skip, d, same, pr.sc);
            last_d = d;
            have_d = true;
            prev_off = off;
            in_span_p = true;
          }
        }
        if (patch_cost < pr.split_cost + int64_t{gap} * pr.res_word_cost) {
          prev.len = (w.tw + w.len) - prev.tw;
          prev.t_len = (w.t_inst + w.t_len) - prev.t_inst;
          uint32_t lo = 0, ld = 0;
          if (ctx.LastPatchInSpan(w.slot, w.tw, w.bw, w.len, &lo, &ld)) {
            slot_pdelta[w.slot] = ld;
            slot_have_p[w.slot] = 1;
          } else if (have_d) {
            slot_pdelta[w.slot] = last_d;
            slot_have_p[w.slot] = 1;
          }
          continue;
        }
      }
    }
    uint32_t lo = 0, ld = 0;
    if (ctx.LastPatchInSpan(w.slot, w.tw, w.bw, w.len, &lo, &ld)) {
      slot_pdelta[w.slot] = ld;
      slot_have_p[w.slot] = 1;
    }
    merged.push_back(w);
  }
  wspans->swap(merged);
}

// Pass 3: Instruction-boundary 3-state DP (P = prefix cut, C = kept copy,
// I = interior/suffix cut) that cuts dense-patch regions into the shared ARX2
// residual. Tracks per-base-slot pdelta across spans and decouples copy-state
// vs cut-state patch history so cut instructions never contaminate kept spans.
void CutDensePatchSpans(const SpanContext& ctx,
                        const std::vector<SpanRef>& wspans,
                        std::vector<SpanRef>* final_wspans) {
  final_wspans->clear();
  final_wspans->reserve(wspans.size());
  const SpanPricing& pr = ctx.pricing;
  constexpr int64_t kInf = INT64_MAX / 4;

  // Per-slot last patch delta carried across spans of the same base slot.
  std::vector<uint32_t> slot_pdelta(ctx.nbases, 0);
  std::vector<uint8_t> slot_have_p(ctx.nbases, 0);
  std::vector<uint32_t> sim;
  std::vector<uint8_t> trC, trI, keep;

  // Evaluates the patch cost of one instruction `fr` (at offset `rel` within
  // `sim`), starting from `(in_d, in_have_d, in_span_p, in_prev_off)` where
  // `span_start` is the offset of the current copy span's start within `sim`.
  auto eval_inst = [&](const uint32_t* tgt, uint32_t rel, uint32_t nwords,
                       uint32_t span_start, uint32_t in_d, bool in_have_d,
                       bool in_span_p, uint32_t in_prev_off, uint32_t* out_d,
                       bool* out_have_d, bool* out_span_p,
                       uint32_t* out_prev_off) -> int64_t {
    int64_t cost = 0;
    uint32_t d_cur = in_d;
    bool have_d = in_have_d;
    bool span_p = in_span_p;
    uint32_t prev_off = in_prev_off;
    for (uint32_t i = 0; i < nwords; ++i) {
      const uint32_t idx = rel + i;
      if (sim[idx] != tgt[idx]) {
        const uint32_t off = idx - span_start;
        const uint32_t d = tgt[idx] - sim[idx];
        const uint32_t skip = span_p ? off - prev_off - 1 : off;
        const bool same = have_d && d == d_cur;
        cost += PatchCost(skip, d, same, pr.sc);
        d_cur = d;
        have_d = true;
        prev_off = off;
        span_p = true;
      }
    }
    *out_d = d_cur;
    *out_have_d = have_d;
    *out_span_p = span_p;
    *out_prev_off = prev_off;
    return cost;
  };

  for (size_t wi = 0; wi < wspans.size(); ++wi) {
    const SpanRef& w = wspans[wi];
    const uint32_t ninst = w.t_len;
    if (ninst == 0 || w.t_inst + ninst > ctx.nframes ||
        ctx.frames[w.t_inst].begin != w.tw ||
        ctx.frames[w.t_inst + ninst - 1].begin +
                ctx.frames[w.t_inst + ninst - 1].nwords !=
            w.tw + w.len) {
      final_wspans->push_back(w);
      continue;
    }
    ctx.SimRange(w.slot, w.bw, w.len, &sim);
    const uint32_t* tgt = ctx.target_body + w.tw;
    uint32_t total_p = 0;
    for (uint32_t i = 0; i < w.len; ++i) total_p += (sim[i] != tgt[i]);
    if (total_p == 0) {
      final_wspans->push_back(w);
      continue;
    }
    const bool lit_before =
        (wi == 0 ? w.tw > 0 : w.tw > wspans[wi - 1].tw + wspans[wi - 1].len);
    const bool lit_after =
        (wi + 1 == wspans.size() ? w.tw + w.len < ctx.target_words
                                 : wspans[wi + 1].tw > w.tw + w.len);

    trC.resize(ninst);
    trI.resize(ninst);
    const uint32_t init_d = slot_pdelta[w.slot];
    const bool init_have_d = slot_have_p[w.slot] != 0;

    // State P (prefix cut): costP; patch history stays at (init_d, init_have_d).
    int64_t costP = lit_before ? 0 : pr.lit_frame_cost;
    // State C (in copy): costC plus active copy-span patch state.
    int64_t costC = 0;
    uint32_t dC = init_d, prev_offC = 0, span_startC = 0;
    bool have_dC = init_have_d, span_pC = false;
    // State I (interior/suffix cut): costI plus last pdelta before the cut.
    int64_t costI = kInf;
    uint32_t dI = init_d;
    bool have_dI = init_have_d;

    for (uint32_t k = 0; k < ninst; ++k) {
      const Frame& fr = ctx.frames[w.t_inst + k];
      const uint32_t rel = fr.begin - w.tw;
      const int64_t c_lit = int64_t{fr.nwords} * pr.res_word_cost;

      // Transitions into C at instruction k:
      uint32_t nd0 = 0, np0 = 0;
      bool nh0 = false, ns0 = false;
      const int64_t fromC =
          costC + eval_inst(tgt, rel, fr.nwords, span_startC, dC, have_dC,
                            span_pC, prev_offC, &nd0, &nh0, &ns0, &np0);

      uint32_t ndP = 0, npP = 0;
      bool nhP = false, nsP = false;
      int64_t fromP = kInf;
      if (k > 0) {
        fromP = costP + pr.prefix_shift_cost +
                eval_inst(tgt, rel, fr.nwords, rel, init_d, init_have_d, false,
                          0, &ndP, &nhP, &nsP, &npP);
      }

      uint32_t ndI = 0, npI = 0;
      bool nhI = false, nsI = false;
      int64_t fromI = kInf;
      if (costI < kInf) {
        fromI = costI + pr.copy_off_cost +
                eval_inst(tgt, rel, fr.nwords, rel, dI, have_dI, false, 0,
                          &ndI, &nhI, &nsI, &npI);
      }

      // Transitions into I at instruction k (computed from pre-update C and I).
      // State I requires at least one preceding kept instruction (k > 0);
      // cutting instruction 0 belongs to prefix-cut state P.
      const int64_t keepI = costI < kInf ? costI + c_lit : kInf;
      const int64_t enterI = k > 0 ? costC + pr.lit_frame_cost + c_lit : kInf;
      int64_t nextI;
      uint32_t next_dI;
      bool next_have_dI;
      if (keepI <= enterI) {
        nextI = keepI;
        next_dI = dI;
        next_have_dI = have_dI;
        trI[k] = 2;  // stayed in I
      } else {
        nextI = enterI;
        next_dI = dC;
        next_have_dI = have_dC;
        trI[k] = 0;  // entered I from C
      }

      // Commit next C (state 0 = from C, 1 = from P, 2 = from I).
      if (fromC <= fromP && fromC <= fromI) {
        costC = fromC;
        dC = nd0;
        have_dC = nh0;
        span_pC = ns0;
        prev_offC = np0;
        trC[k] = 0;
      } else if (fromP <= fromI) {
        costC = fromP;
        dC = ndP;
        have_dC = nhP;
        span_pC = nsP;
        prev_offC = npP;
        span_startC = rel;
        trC[k] = 1;
      } else {
        costC = fromI;
        dC = ndI;
        have_dC = nhI;
        span_pC = nsI;
        prev_offC = npI;
        span_startC = rel;
        trC[k] = 2;
      }

      // Commit next P and I.
      costP += c_lit;
      costI = nextI;
      dI = next_dI;
      have_dI = next_have_dI;
    }

    const int64_t endC = costC;
    const int64_t endI =
        costI < kInf ? costI - (lit_after ? pr.lit_frame_cost : 0) : kInf;
    const int64_t endP =
        costP - pr.copy_off_cost - (lit_after ? pr.lit_frame_cost : 0);

    int state = 0;  // 0 = C, 1 = P, 2 = I
    int64_t best_end = endC;
    if (endI < best_end) {
      best_end = endI;
      state = 2;
    }
    if (endP < best_end) {
      state = 1;
    }

    keep.resize(ninst);
    for (uint32_t k = ninst; k-- > 0;) {
      keep[k] = (state == 0) ? 1 : 0;
      if (state == 0) {
        state = trC[k];
      } else if (state == 2) {
        state = trI[k];
      }
      // state == 1 (P) stays 1 back to k = 0.
    }

    for (uint32_t k = 0; k < ninst;) {
      if (!keep[k]) {
        ++k;
        continue;
      }
      uint32_t e = k;
      while (e < ninst && keep[e]) ++e;
      const uint32_t tw0 = ctx.frames[w.t_inst + k].begin;
      const Frame& fl = ctx.frames[w.t_inst + e - 1];
      const uint32_t sub_len = (fl.begin + fl.nwords) - tw0;
      const uint32_t sub_rel = tw0 - w.tw;
      // Update per-slot pdelta from the actual kept sub-span.
      for (uint32_t i = sub_len; i-- > 0;) {
        if (sim[sub_rel + i] != tgt[sub_rel + i]) {
          slot_pdelta[w.slot] = tgt[sub_rel + i] - sim[sub_rel + i];
          slot_have_p[w.slot] = 1;
          break;
        }
      }
      final_wspans->push_back(
          {tw0, w.bw + sub_rel, sub_len, w.slot, w.t_inst + k, e - k});
      k = e;
    }
  }
}

// Removes base slots with zero remaining copy spans and refreshes header
// deltas if slot 0 changed.
void PruneUnusedBases(const Mod& t, const std::vector<const Mod*>& bases,
                      DeltaPlan* out,
                      std::vector<std::vector<uint32_t>>* maps,
                      std::vector<SpanRef>* wspans) {
  std::vector<uint8_t> slot_used(out->bases.size(), 0);
  for (const SpanRef& w : *wspans) slot_used[w.slot] = 1;
  bool any_unused = false;
  for (uint8_t u : slot_used) {
    if (!u) any_unused = true;
  }
  if (!any_unused) return;
  std::vector<uint32_t> remap_slot(out->bases.size(), kNone);
  std::vector<BasePlan> kept_bases;
  std::vector<std::vector<uint32_t>> kept_maps;
  for (size_t s = 0; s < out->bases.size(); ++s) {
    if (!slot_used[s]) continue;
    remap_slot[s] = static_cast<uint32_t>(kept_bases.size());
    kept_bases.push_back(std::move(out->bases[s]));
    kept_maps.push_back(std::move((*maps)[s]));
  }
  out->bases.swap(kept_bases);
  maps->swap(kept_maps);
  for (SpanRef& w : *wspans) w.slot = remap_slot[w.slot];
  const Mod& nb0 = *bases[out->bases[0].local];
  out->same_hdr = t.words[1] == nb0.words[1] && t.words[2] == nb0.words[2] &&
                  t.words[4] == nb0.words[4];
  out->bound_delta = static_cast<int32_t>(t.words[3] - nb0.words[3]);
}

// Emits literal gaps into out->residual and simulated copy spans into
// out->spans.
void EmitSpans(const SpanContext& ctx, const std::vector<SpanRef>& wspans,
               DeltaPlan* out) {
  std::vector<uint32_t> sim;
  uint32_t at = 0;
  for (const SpanRef& w : wspans) {
    if (w.tw > at) {
      Span lit;
      lit.len = w.tw - at;
      out->spans.push_back(std::move(lit));
      out->residual.insert(out->residual.end(), ctx.target_body + at,
                           ctx.target_body + w.tw);
    }
    ctx.SimRange(w.slot, w.bw, w.len, &sim);
    Span sp;
    sp.copy = true;
    sp.slot = w.slot;
    sp.src = w.bw;
    sp.len = w.len;
    const uint32_t* tgt = ctx.target_body + w.tw;
    for (uint32_t i = 0; i < w.len; ++i) {
      if (sim[i] != tgt[i]) sp.patches.push_back({i, tgt[i], sim[i]});
    }
    out->copied += w.len;
    out->spans.push_back(std::move(sp));
    at = w.tw + w.len;
  }
  if (at < ctx.target_words) {
    Span lit;
    lit.len = ctx.target_words - at;
    out->spans.push_back(std::move(lit));
    out->residual.insert(out->residual.end(), ctx.target_body + at,
                         ctx.target_body + ctx.target_words);
  }
}

// A copy base as the decoder sees it: the module and its ID positions
// (ScanIds for standalone members, inherited for delta members, §6.2).
struct BaseView {
  const Mod* mod = nullptr;
  const std::vector<uint32_t>* ids = nullptr;
  uint32_t max_id = 0;
};

class Matcher {
 public:
  void AddBase(uint32_t local, const BaseView& v) {
    const Mod* m = v.mod;
    if (bases_.size() <= local) {
      bases_.resize(local + 1, nullptr);
      views_.resize(local + 1);
    }
    bases_[local] = m;
    views_[local] = v;
    if (!m->structural) return;
    const uint32_t nf = static_cast<uint32_t>(m->frames.size());
    for (uint32_t f = 0; f + kNgram <= nf; ++f) {
      index_.Add(NgramKey(*m, f), {local, f});
    }
  }
  // `bpw` is the target's standalone ARX2 cost in milli-bytes per body word.
  void Plan(const Mod& t, uint32_t hint, int64_t bpw, const SpanCost& sc,
            DeltaPlan* out) const;

 private:
  std::vector<const Mod*> bases_;
  std::vector<BaseView> views_;
  Index index_;
};

struct Cand {
  uint32_t t_inst, t_len, base, b_inst;
};

void Matcher::Plan(const Mod& t, uint32_t hint, int64_t bpw_in,
                   const SpanCost& sc, DeltaPlan* out) const {
  *out = DeltaPlan{};
  if (!t.structural || t.frames.empty() || bases_.empty()) return;
  const uint32_t nf = static_cast<uint32_t>(t.frames.size());
  const int64_t bpw = std::min<int64_t>(1100, std::max<int64_t>(300, bpw_in));
  const int64_t gain_bpw = Pm(bpw, sc.match_pm);
  const int32_t patch_pm = (sc.ppos_pm + sc.pval_pm) / 2;
  std::vector<Cand> copies;
  std::vector<uint8_t> used(bases_.size(), 0);
  // Milli-byte gain of copying from (base, bpos) at tpos; *len gets the
  // best length (0 if none pays).
  auto eval = [&](uint32_t tpos, uint32_t bl, uint32_t bpos, bool rep,
                  uint32_t* len) -> int64_t {
    *len = 0;
    const Mod* b = bases_[bl];
    if (!b || !b->structural) return 0;
    const uint32_t limit = std::min<uint32_t>(
        nf - tpos, static_cast<uint32_t>(b->frames.size()) - bpos);
    int64_t score = rep ? -2500 : -4500;
    if (!used[bl]) score -= copies.empty() && bl == hint ? 1000 : 10000;
    int64_t best = 0;
    int consec = 0;
    int32_t run_delta = 0;
    bool have_delta = false;
    for (uint32_t j = 0; j < limit; ++j) {
      const uint32_t tf = tpos + j, bf = bpos + j;
      const uint32_t nw = t.frames[tf].nwords;
      if (nw != b->frames[bf].nwords) break;
      int lit = 0;
      if (SameStrict(t, tf, *b, bf)) {
        consec = 0;
      } else {
        lit = LiteralDiffs(t, tf, *b, bf);
        if (lit < 0 || lit > 1 || ++consec > 1) break;
      }
      int64_t cost = int64_t{lit} * 3000;
      int64_t pcost = 0;
      const uint32_t* tw = t.Inst(tf);
      const uint32_t* bw = b->Inst(bf);
      const uint8_t* tm = t.Mask(tf);
      for (uint32_t w = 1; w < nw; ++w) {
        if (!tm[w]) continue;
        const int32_t d = static_cast<int32_t>(tw[w] - bw[w]);
        if (d == 0) continue;
        if (!have_delta || d != run_delta) {
          const int64_t ad = d < 0 ? -int64_t{d} : int64_t{d};
          pcost += ad > 256 ? 1100 : 350;
          run_delta = d;
          have_delta = true;
        } else {
          pcost += 40;
        }
      }
      cost += Pm(pcost, patch_pm);
      score += 250 + gain_bpw * nw - cost;
      const uint32_t cur = j + 1;
      if (cur >= (rep ? 2u : kNgram) && score > best) {
        best = score;
        *len = cur;
      }
    }
    return best;
  };
  bool have_rep = false;
  uint32_t rep_base = 0, rep_inst = 0;
  for (uint32_t pos = 0; pos < nf;) {
    int64_t best = 0;
    uint32_t best_len = 0, best_base = 0, best_bpos = 0;
    auto consider = [&](uint32_t bl, uint32_t bpos, bool rep) {
      uint32_t len = 0;
      const int64_t sc = eval(pos, bl, bpos, rep, &len);
      if (len > 0 && sc > best) {
        best = sc;
        best_len = len;
        best_base = bl;
        best_bpos = bpos;
      }
    };
    if (have_rep) {
      const uint32_t rnf = static_cast<uint32_t>(bases_[rep_base]->frames.size());
      for (uint32_t skip = 0; skip <= 4 && rep_inst + skip < rnf; ++skip) {
        consider(rep_base, rep_inst + skip, true);
      }
    }
    if (pos + kNgram <= nf) {
      if (const auto* sites = index_.Find(NgramKey(t, pos))) {
        if (hint != kNone) {
          size_t checked = 0;
          for (size_t i = sites->size(); i-- > 0 && checked < 6;) {
            if ((*sites)[i].base != hint) continue;
            ++checked;
            consider((*sites)[i].base, (*sites)[i].frame, false);
          }
        }
        size_t checked = 0;
        for (size_t i = sites->size(); i-- > 0 && checked < kMaxBucketCheck;
             ++checked) {
          consider((*sites)[i].base, (*sites)[i].frame, false);
        }
      }
    }
    if (best_len > 0 && best > 0) {
      copies.push_back({pos, best_len, best_base, best_bpos});
      used[best_base] = 1;
      pos += best_len;
      have_rep = true;
      rep_base = best_base;
      rep_inst = best_bpos + best_len;
    } else {
      ++pos;
    }
  }
  if (copies.empty()) return;
  auto words_of = [&](const Cand& c) {
    const Frame& last = t.frames[c.t_inst + c.t_len - 1];
    return uint64_t{last.begin + last.nwords - t.frames[c.t_inst].begin};
  };
  // Bases by copied words (most first, lowest index on ties); at most
  // kMaxBases, copies from the others become literal spans.
  std::vector<std::pair<uint64_t, uint32_t>> by_base;
  {
    std::vector<uint64_t> per(bases_.size(), 0);
    for (const Cand& c : copies) per[c.base] += words_of(c);
    for (uint32_t b = 0; b < per.size(); ++b) {
      if (per[b]) by_base.push_back({per[b], b});
    }
    std::sort(by_base.begin(), by_base.end(), [](const auto& a, const auto& b) {
      return a.first != b.first ? a.first > b.first : a.second < b.second;
    });
    if (by_base.size() > kMaxBases) {
      by_base.resize(kMaxBases);
      std::vector<uint8_t> keep(bases_.size(), 0);
      for (const auto& b : by_base) keep[b.second] = 1;
      copies.erase(std::remove_if(copies.begin(), copies.end(),
                                  [&](const Cand& c) { return !keep[c.base]; }),
                   copies.end());
    }
  }
  uint64_t total = 0;
  for (const Cand& c : copies) total += words_of(c);
  if (total * 6 < t.BodyWords()) return;
  std::vector<uint32_t> slot_of(bases_.size(), kNone);
  out->bases.resize(by_base.size());
  for (uint32_t s = 0; s < by_base.size(); ++s) {
    out->bases[s].local = by_base[s].second;
    slot_of[by_base[s].second] = s;
  }
  const Mod& b0 = *bases_[out->bases[0].local];
  out->same_hdr = t.words[1] == b0.words[1] && t.words[2] == b0.words[2] &&
                  t.words[4] == b0.words[4];
  out->w1 = t.words[1];
  out->w2 = t.words[2];
  out->w4 = t.words[4];
  out->bound_delta = static_cast<int32_t>(t.words[3] - b0.words[3]);
  // ID remap per base from the pairs its copies observe.
  std::vector<std::vector<uint32_t>> maps(out->bases.size());
  {
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> pairs(
        out->bases.size());
    for (const Cand& c : copies) {
      const Mod& b = *bases_[c.base];
      const std::vector<uint32_t>& ids = *views_[c.base].ids;
      const uint32_t bw = b.frames[c.b_inst].begin;
      const uint32_t tw = t.frames[c.t_inst].begin;
      const uint32_t len = static_cast<uint32_t>(words_of(c));
      auto it = std::lower_bound(ids.begin(), ids.end(), bw);
      auto end = std::lower_bound(it, ids.end(), bw + len);
      auto& pr = pairs[slot_of[c.base]];
      for (; it != end; ++it) {
        pr.push_back({b.Body()[*it], t.Body()[tw + (*it - bw)]});
      }
    }
    for (size_t s = 0; s < out->bases.size(); ++s) {
      BuildRemap(pairs[s], &out->bases[s], &maps[s],
                 views_[out->bases[s].local].max_id + 1, sc.remap_pm,
                 patch_pm);
    }
  }
  // Build SpanContext over the chosen base slots and their remap tables.
  std::vector<SpanBaseInput> base_inputs(out->bases.size());
  for (size_t s = 0; s < out->bases.size(); ++s) {
    const uint32_t local = out->bases[s].local;
    const Mod& b = *bases_[local];
    const std::vector<uint32_t>& ids = *views_[local].ids;
    base_inputs[s] = {b.Body(),
                      b.BodyWords(),
                      ids.data(),
                      static_cast<uint32_t>(ids.size()),
                      out->bases[s].remap ? maps[s].data() : nullptr,
                      out->bases[s].remap ? static_cast<uint32_t>(maps[s].size())
                                          : 0u};
  }
  SpanContext ctx{t.Body(),
                  t.BodyWords(),
                  t.frames.data(),
                  t.frames.size(),
                  base_inputs.data(),
                  base_inputs.size(),
                  MakeSpanPricing(bpw, sc)};

  std::vector<SpanRef> wspans;
  wspans.reserve(copies.size());
  for (const Cand& c : copies) {
    const uint32_t s = slot_of[c.base];
    const Mod& b = *bases_[c.base];
    wspans.push_back({t.frames[c.t_inst].begin, b.frames[c.b_inst].begin,
                      static_cast<uint32_t>(words_of(c)), s, c.t_inst,
                      c.t_len});
  }

  if (sc.refine) {
    ExtendCopySpanEdges(ctx, &wspans);
    BridgeAndCoalesceSpans(ctx, &wspans);
    std::vector<SpanRef> cut_wspans;
    CutDensePatchSpans(ctx, wspans, &cut_wspans);
    if (cut_wspans.empty()) return;
    PruneUnusedBases(t, bases_, out, &maps, &cut_wspans);
    // Refresh base_inputs after optional base-slot pruning.
    base_inputs.resize(out->bases.size());
    for (size_t s = 0; s < out->bases.size(); ++s) {
      const uint32_t local = out->bases[s].local;
      const Mod& b = *bases_[local];
      const std::vector<uint32_t>& ids = *views_[local].ids;
      base_inputs[s] = {
          b.Body(),
          b.BodyWords(),
          ids.data(),
          static_cast<uint32_t>(ids.size()),
          out->bases[s].remap ? maps[s].data() : nullptr,
          out->bases[s].remap ? static_cast<uint32_t>(maps[s].size()) : 0u};
    }
    ctx.bases = base_inputs.data();
    ctx.nbases = base_inputs.size();
    wspans.swap(cut_wspans);
  }

  EmitSpans(ctx, wspans, out);
  out->use = true;
}

// ---- Command stream ---------------------------------------------------------
void EncodeDelta(const DeltaPlan& dp, uint32_t g, RangeEncoder& rc,
                 Models& md) {
  EncGamma(rc, md.num_bases, static_cast<uint32_t>(dp.bases.size()));
  for (const BasePlan& b : dp.bases) EncGamma(rc, md.base_dist, g - b.local);
  rc.EncodeBit(md.same_hdr, dp.same_hdr ? 1 : 0);
  if (!dp.same_hdr) {
    EncFull(rc, md.hdr_word, dp.w1);
    EncFull(rc, md.hdr_word, dp.w2);
    EncFull(rc, md.hdr_word, dp.w4);
  }
  EncFull(rc, md.bound_delta, ZigZag(dp.bound_delta));
  for (const BasePlan& b : dp.bases) {
    rc.EncodeBit(md.uses_remap, b.remap ? 1 : 0);
    if (!b.remap) continue;
    EncU32(rc, md.num_runs, static_cast<uint32_t>(b.runs.size()));
    uint32_t prev_end = 0, prev_d = 0;
    for (const Run& r : b.runs) {
      EncU32(rc, md.run_skip, r.start - prev_end);
      EncGamma(rc, md.run_count, r.count);
      EncFull(rc, md.run_ddelta,
              ZigZag(static_cast<int32_t>(static_cast<uint32_t>(r.delta) -
                                          prev_d)));
      prev_end = r.start + r.count;
      prev_d = static_cast<uint32_t>(r.delta);
    }
    EncU32(rc, md.num_overrides, static_cast<uint32_t>(b.ovs.size()));
    uint32_t prev = 0, prev_od = 0;
    for (size_t i = 0; i < b.ovs.size(); ++i) {
      const Override& o = b.ovs[i];
      EncU32(rc, md.ov_skip, i == 0 ? o.id : o.id - prev - 1);
      const uint32_t d = o.target - o.id;
      EncFull(rc, md.ov_delta, ZigZag(static_cast<int32_t>(d - prev_od)));
      prev = o.id;
      prev_od = d;
    }
  }
  const size_t nb = dp.bases.size();
  std::vector<uint32_t> expected(nb, 0), pdelta(nb, 0);
  uint32_t cur = 0;
  int prev_copy = 0;
  for (const Span& sp : dp.spans) {
    rc.EncodeBit(md.span_is_copy[prev_copy], sp.copy ? 1 : 0);
    prev_copy = sp.copy ? 1 : 0;
    if (!sp.copy) {
      EncGamma(rc, md.span_len[0], sp.len);
      continue;
    }
    if (nb > 1) {
      rc.EncodeBit(md.switch_base, sp.slot != cur ? 1 : 0);
      if (sp.slot != cur) {
        EncU32(rc, md.base_slot, sp.slot);
        cur = sp.slot;
      }
    }
    EncGamma(rc, md.span_len[1], sp.len);
    const uint32_t sdiff = sp.src - expected[cur];
    rc.EncodeBit(md.src_is_expected, sdiff == 0 ? 1 : 0);
    if (sdiff) EncFull(rc, md.src_delta, ZigZag(static_cast<int32_t>(sdiff)));
    expected[cur] = sp.src + sp.len;
    rc.EncodeBit(md.has_patches, sp.patches.empty() ? 0 : 1);
    if (sp.patches.empty()) continue;
    EncGamma(rc, md.num_patches, static_cast<uint32_t>(sp.patches.size()));
    uint32_t prev = 0;
    for (size_t i = 0; i < sp.patches.size(); ++i) {
      const Patch& p = sp.patches[i];
      EncU32(rc, md.patch_skip, i == 0 ? p.off : p.off - prev - 1);
      prev = p.off;
      const uint32_t delta = p.new_word - p.cur_word;
      if (delta == pdelta[cur]) {
        rc.EncodeBit(md.patch_same_delta, 1);
      } else {
        rc.EncodeBit(md.patch_same_delta, 0);
        EncFull(rc, md.patch_delta, ZigZag(static_cast<int32_t>(delta)));
        pdelta[cur] = delta;
      }
    }
  }
}

bool Arx2Encode(const uint8_t* data, size_t size, std::vector<uint8_t>* out) {
  size_t cap = arixv_encode_bound(size, nullptr);
  if (cap == 0) return false;
  out->resize(cap);
  if (arixv_encode(data, size, out->data(), &cap, nullptr) != ARIXV_STATUS_OK) {
    return false;
  }
  out->resize(cap);
  return true;
}

enum Kind : uint8_t { kEmpty, kDup, kDelta, kArx2 };

// A stage-1 member's ID positions as the decoder publishes them.
struct Published {
  std::vector<uint32_t> ids;
  uint32_t max_id = 0;
};

// Codes one block. `shared` are the stage-1 modules (global indices
// [0, ns)) and `published` their published positions; `members` the
// block's modules in coding order. Returns false only on an internal error.
bool EncodeBlock(const std::vector<Mod>& mods, const Order& ord,
                 const std::vector<uint32_t>& shared,
                 const std::vector<Published>& published,
                 const std::vector<uint32_t>& members,
                 std::vector<std::vector<uint8_t>>& arx2, const SpanCost& sc,
                 std::vector<uint8_t>* payload, EncodeStats* st,
                 BlockProfile* profile, std::vector<uint64_t>* work = nullptr) {
  const uint32_t ns = static_cast<uint32_t>(shared.size());
  const uint32_t m = static_cast<uint32_t>(members.size());
  if (published.size() != ns) return false;
  Matcher matcher;
  std::vector<uint32_t> local_of(mods.size(), kNone);
  std::vector<uint32_t> visible;  // global index -> module
  std::vector<BaseView> views(ns + m);
  std::vector<std::vector<uint32_t>> inherited(m);  // delta members' IDs
  for (uint32_t s = 0; s < ns; ++s) {
    const Mod& sm = mods[shared[s]];
    local_of[shared[s]] = s;
    visible.push_back(shared[s]);
    views[s] = {&sm, &published[s].ids, published[s].max_id};
    matcher.AddBase(s, views[s]);
  }
  // Visible members by content hash, for duplicates.
  Index seen;
  for (uint32_t s = 0; s < ns; ++s) seen.Add(mods[shared[s]].hash, {s, 0});
  std::vector<Kind> kind(m, kArx2);
  std::vector<uint32_t> dup_src(m, 0);
  std::vector<DeltaPlan> plans(m);
  for (uint32_t k = 0; k < m; ++k) {
    const uint32_t u = members[k];
    const uint32_t g = ns + k;
    const Mod& t = mods[u];
    visible.push_back(u);
    local_of[u] = g;
    if (t.size == 0) {
      kind[k] = kEmpty;
      continue;
    }
    bool dup = false;
    if (const auto* same = seen.Find(t.hash)) {
      for (const Index::Site& sv : *same) {
        if (SameBytes(mods[visible[sv.base]], t)) {
          kind[k] = kDup;
          dup_src[k] = sv.base;
          dup = true;
          break;
        }
      }
    }
    if (dup) continue;
    seen.Add(t.hash, {g, 0});
    if (arx2[u].empty() && !Arx2Encode(t.data, t.size, &arx2[u])) return false;
    const size_t sa = arx2[u].size();
    const int64_t bpw = t.BodyWords() ? static_cast<int64_t>(sa) * 1000 /
                                            t.BodyWords()
                                      : 550;
    uint32_t hint = kNone;
    if (ord.parent[u] >= 0) hint = local_of[static_cast<size_t>(ord.parent[u])];
    if (hint != kNone && hint >= g) hint = kNone;
    matcher.Plan(t, hint, bpw, sc, &plans[k]);
    DeltaPlan& dp = plans[k];
    if (dp.use) {
      const int64_t cmd =
          Pm(static_cast<int64_t>(EstimateBytes(dp, g)) * 720, sc.cmd_pm);
      const int64_t res =
          Pm(static_cast<int64_t>(dp.residual.size()) * bpw * 115 / 100,
             sc.kind_pm);
      int64_t delta_score = cmd + res;
      int64_t arx2_score = static_cast<int64_t>(sa) * 1000 + 4000;
      if (sc.delta_time && sc.time_w > 0) {
        int64_t pwork = 0;
        for (const Span& sp : dp.spans) {
          if (!sp.copy) continue;
          uint32_t last_d = 0;
          bool have_p = false;
          for (const Patch& pt : sp.patches) {
            const uint32_t d = pt.new_word - pt.cur_word;
            const bool same = have_p && d == last_d;
            pwork += PatchWork(d, same);
            last_d = d;
            have_p = true;
          }
        }
        delta_score +=
            sc.time_w *
            (static_cast<int64_t>(dp.residual.size()) * kResWordWork + pwork);
        arx2_score +=
            sc.time_w * (static_cast<int64_t>(t.BodyWords()) * kResWordWork);
      }
      if (delta_score >= arx2_score) dp.use = false;
    }
    views[g] = {&t, &t.ids, t.max_id};
    if (dp.use) {
      kind[k] = kDelta;
      // ID positions exactly as the decoder derives them (§6.2).
      std::vector<uint32_t>& pos = inherited[k];
      uint32_t max_id = 0, at = 0;
      const uint8_t* body = reinterpret_cast<const uint8_t*>(t.Body());
      for (const Span& sp : dp.spans) {
        if (!sp.copy) {
          ScanRange(body, at, sp.len, &pos, &max_id);
        } else {
          // The base's positions in [src, src + len): CopySpan's [ib, ie).
          const std::vector<uint32_t>& ids = *views[dp.bases[sp.slot].local].ids;
          const auto b = std::lower_bound(ids.begin(), ids.end(), sp.src);
          auto e = b;
          while (e != ids.end() && *e - sp.src < sp.len) ++e;
          InheritIds(ids.data(), static_cast<uint32_t>(b - ids.begin()),
                     static_cast<uint32_t>(e - ids.begin()), sp.src, at,
                     body + 4 * size_t{at}, &pos, &max_id);
        }
        at += sp.len;
      }
#if ARIXV_PACK_CHECKS_ON
      {
        // The planner's copy of the rule against the reference (§6.2).
        std::vector<check::Span> hist;
        for (const Span& sp : dp.spans) {
          hist.push_back({sp.len, sp.copy ? sp.slot : check::kLiteral,
                          sp.src});
        }
        std::vector<check::Base> bs;
        for (const BasePlan& bp : dp.bases) {
          const BaseView& bv = views[bp.local];
          bs.push_back({bv.ids->data(), static_cast<uint32_t>(bv.ids->size()),
                        bv.mod->BodyWords()});
        }
        ARIXV_PACK_REQUIRE(
            check::VerifyDerived(body, t.BodyWords(), hist.data(),
                                 hist.size(), bs.data(),
                                 static_cast<uint32_t>(bs.size()), pos.data(),
                                 static_cast<uint32_t>(pos.size()),
                                 max_id) == check::Result::kOk,
            "encoder: a delta member's ID positions or max_id differ from "
            "its coding history (format-arxp.md 6.2)");
      }
#endif
      views[g] = {&t, &pos, max_id};
    }
    matcher.AddBase(g, views[g]);
  }
  // Shared residual: a synthetic SPIR-V module of every literal span.
  std::vector<uint32_t> res;
  uint32_t bound = 1;
  for (uint32_t k = 0; k < m; ++k) {
    if (work) {
      const uint32_t member = members[k];
      // Raw bytes already carry unit cost. Entropy-coded bytes cost 16.
      const uint64_t entropy_bytes =
          kind[k] == kArx2 ? mods[member].size : 4ull * plans[k].residual.size();
      (*work)[member] += 15 * entropy_bytes;
    }
    if (kind[k] != kDelta || plans[k].residual.empty()) continue;
    const Mod& t = mods[members[k]];
    if (res.empty()) res = {kSpirvMagic, t.words[1], t.words[2], 0, 0};
    bound = std::max(bound, t.words[3]);
    res.insert(res.end(), plans[k].residual.begin(), plans[k].residual.end());
  }
  std::vector<uint8_t> res_blob;
  if (!res.empty()) {
    res[3] = bound;
    if (!Arx2Encode(reinterpret_cast<const uint8_t*>(res.data()),
                    res.size() * 4, &res_blob)) {
      return false;
    }
  }
  std::vector<uint8_t> cmd;
  {
    RangeEncoder rc(cmd);
    std::vector<Models> storage(1);
    Models& md = storage[0];
    rc.EncodeBit(md.has_residual, res.empty() ? 0 : 1);
    if (!res.empty()) {
      EncGamma(rc, md.residual_words, static_cast<uint32_t>(res.size() - 5));
      EncGamma(rc, md.residual_len, static_cast<uint32_t>(res_blob.size()));
    }
    for (uint32_t k = 0; k < m; ++k) {
      const uint32_t g = ns + k;
      const Mod& t = mods[members[k]];
      if (kind[k] == kEmpty) continue;
      if (g > 0) rc.EncodeBit(md.dup, kind[k] == kDup ? 1 : 0);
      if (kind[k] == kDup) {
        EncGamma(rc, md.dup_dist, g - dup_src[k]);
        continue;
      }
      if (t.size >= 20 && t.size % 4 == 0) {
        rc.EncodeBit(md.delta, kind[k] == kDelta ? 1 : 0);
      }
      if (kind[k] == kDelta) {
        EncodeDelta(plans[k], g, rc, md);
      } else {
        EncGamma(rc, md.arx2_len,
                 static_cast<uint32_t>(arx2[members[k]].size()));
      }
    }
    rc.Flush();
  }
  payload->clear();
  PutVar(*payload, cmd.size());
  payload->insert(payload->end(), cmd.begin(), cmd.end());
  payload->insert(payload->end(), res_blob.begin(), res_blob.end());
  for (uint32_t k = 0; k < m; ++k) {
    if (kind[k] != kArx2) continue;
    const auto& b = arx2[members[k]];
    payload->insert(payload->end(), b.begin(), b.end());
  }
  if (st) {
    st->bulk_cmd_bytes += cmd.size();
    st->bulk_residual_bytes += res_blob.size();
    if (!res.empty()) st->bulk_residual_words += res.size() - 5;
    for (uint32_t k = 0; k < m; ++k) {
      switch (kind[k]) {
        case kDup: ++st->bulk_dup; break;
        case kDelta:
          ++st->bulk_delta;
          st->bulk_copied_words += plans[k].copied;
          st->bulk_multi_base += plans[k].bases.size() > 1;
          for (const BasePlan& b : plans[k].bases) {
            st->bulk_remap_bases += b.remap;
          }
          for (const Span& sp : plans[k].spans) {
            st->bulk_patches += sp.patches.size();
          }
          break;
        case kArx2:
          ++st->bulk_arx2;
          st->bulk_arx2_bytes += arx2[members[k]].size();
          if (profile) profile->root_raw_bytes += mods[members[k]].size;
          break;
        default: break;
      }
    }
  }
  return true;
}

// Decodes a coded stage-1 block with the decoder, checks that it
// reproduces its modules, and appends each member's published ID positions
// (PublishStage1) to `out`. Stage 2 then plans against exactly what the
// decoder will give it. False on any mismatch (an encoder bug).
bool PublishBlock(const std::vector<uint8_t>& payload, bool stored,
                  const std::vector<uint32_t>& members,
                  const ModuleView* modules, std::vector<Published>* out) {
  const uint32_t n = static_cast<uint32_t>(members.size());
  std::vector<std::vector<uint8_t>> bufs(n);
  std::vector<uint8_t*> outs(n);
  std::vector<uint64_t> sizes(n);
  for (uint32_t j = 0; j < n; ++j) {
    sizes[j] = modules[members[j]].size;
    bufs[j].resize(static_cast<size_t>(sizes[j]) + 1);
    outs[j] = bufs[j].data();
  }
  std::vector<Member> own;
  std::vector<OwnScan> scans;
  if (stored) {
    own.assign(n, Member{});
    scans.assign(n, OwnScan{});
    for (uint32_t j = 0; j < n; ++j) {
      own[j].bytes = modules[members[j]].data;
      own[j].size = sizes[j];
    }
  } else if (DecodeBlock(payload.data(), payload.size(), sizes.data(),
                         outs.data(), n, nullptr, 0, &own,
                         &scans) != ARIXV_STATUS_OK) {
    return false;
  }
  for (uint32_t j = 0; j < n; ++j) {
    const ModuleView& v = modules[members[j]];
    if (own[j].size != v.size ||
        (v.size && std::memcmp(own[j].bytes, v.data, v.size) != 0)) {
      return false;
    }
    PublishStage1(&own[j], &scans[j]);
    if (!own[j].indexed) return false;  // stage-1 modules are structural
    Published p;
    p.ids.assign(own[j].ids, own[j].ids + own[j].nids);
    p.max_id = own[j].max_id;
    out->push_back(std::move(p));
  }
  return true;
}

// List scheduling with a barrier between stages. Jobs are in wire order.
uint64_t Schedule(const std::vector<uint64_t>& jobs, size_t workers) {
  if (jobs.empty()) return 0;
  if (workers == 1) return std::accumulate(jobs.begin(), jobs.end(), uint64_t{0});
  if (workers >= jobs.size()) return *std::max_element(jobs.begin(), jobs.end());
  std::priority_queue<uint64_t, std::vector<uint64_t>, std::greater<uint64_t>>
      loads(std::greater<uint64_t>{}, std::vector<uint64_t>(workers));
  uint64_t end = 0;
  for (uint64_t job : jobs) {
    const uint64_t finish = loads.top() + job;
    loads.pop();
    loads.push(finish);
    end = std::max(end, finish);
  }
  return end;
}

struct Search {
  std::array<size_t, 4> widths;
  std::array<uint64_t, 4> baseline{};
  uint64_t block_limit = 0;
  uint64_t cost_pct = 100;

  // Reserve the full slowdown allowance for savings of at least 5%.
  // A 1% reduction can spend a fifth of the allowance. Pack bytes
  // (at most 2^52 plus framing) fit at 1000x.
  bool Worthwhile(uint64_t initial, uint64_t candidate, uint64_t budget) const {
    const uint64_t saved = 1000 * (initial - candidate) / initial;
    return cost_pct <= 100 + (budget - 100) * std::min<uint64_t>(50, saved) / 50;
  }

  // Compare both stage-2 dispatch orders to the same baseline at each
  // width. Return true if descending work wins. Ties retain byte order.
  bool Score(const std::vector<uint64_t>& first, std::vector<uint64_t> second) {
    std::array<uint64_t, 4> stage1;
    for (size_t i = 0; i < widths.size(); ++i) {
      stage1[i] = Schedule(first, widths[i]);
      if (!block_limit) baseline[i] = stage1[i] + Schedule(second, widths[i]);
    }
    if (!block_limit) return false;
    auto worst_pct = [&] {
      uint64_t worst = 0;
      for (size_t i = 0; i < widths.size(); ++i) {
        const uint64_t cost = stage1[i] + Schedule(second, widths[i]);
        // At most 2^20 modules of <2^32 bytes at weight 16, so even
        // rounding up the percentage fits in uint64_t.
        worst = std::max(worst, (100 * cost + baseline[i] - 1) / baseline[i]);
      }
      return worst;
    };
    const uint64_t index = worst_pct();
    std::stable_sort(second.begin(), second.end(), std::greater<uint64_t>());
    const uint64_t work = worst_pct();
    cost_pct = std::min(index, work);
    return work < index;
  }
};

// Analysis and standalone ARX2 streams are independent of layout.
struct Planner {
  const ModuleView* modules;
  size_t count, par;
  uint64_t budget, total, largest;
  const std::vector<Mod>& mods;
  const Order& ord;
  std::vector<std::vector<uint8_t>> arx2;

  arixv_status Layout(const EncodeParams& params, std::vector<uint8_t>* out,
                      EncodeStats& st, std::vector<BlockProfile>* profile,
                      Search* search);
};

arixv_status Planner::Layout(const EncodeParams& params, std::vector<uint8_t>* out,
                             EncodeStats& st, std::vector<BlockProfile>* profile,
                             Search* search) {
  // Rank potential hubs by support. The initial layout takes at most P/2,
  // and all layouts reserve at least three quarters of the set for stage 2.
  std::vector<uint32_t> s1;
  std::vector<uint8_t> in_s1(count, 0);
  uint64_t s1_limit = 0;
  if (par > 1 && count >= 4) {
    std::vector<uint64_t> support(count, 0);
    for (size_t i = 0; i < count; ++i) {
      if (ord.parent[i] >= 0) {
        support[static_cast<size_t>(ord.parent[i])] += ord.weight[i];
      }
    }
    std::vector<uint32_t> idx(count);
    std::iota(idx.begin(), idx.end(), 0u);
    std::sort(idx.begin(), idx.end(), [&](uint32_t a, uint32_t b) {
      return support[a] != support[b] ? support[a] > support[b] : a < b;
    });
    uint64_t want = params.hub_target == UINT32_MAX
                        ? std::max<uint64_t>(par / 2, 1) : params.hub_target;
    want = std::min<uint64_t>(want, std::min<uint64_t>(count / 4, count - 1));
    const uint64_t floor_bytes = std::max<uint64_t>(largest, total / par);
    // Trial chains may exceed the old byte allowance. Their actual work
    // is checked after coding. Always respect the caller's block cap.
    uint64_t limit = search && search->block_limit
                         ? search->block_limit : ScalePct(floor_bytes, budget - 100);
    if (params.max_block_bytes) limit = std::min(limit, params.max_block_bytes);
    s1_limit = limit;
    if (limit == 0) want = 0;
    for (size_t j = 0; j < count && s1.size() < want; ++j) {
      const uint32_t u = idx[j];
      if (support[u] == 0) break;
      if (!mods[u].structural || modules[u].size > limit) continue;
      in_s1[u] = 1;
      s1.push_back(u);
    }
    // Largest first (block numbering), then index.
    std::sort(s1.begin(), s1.end(), [&](uint32_t a, uint32_t b) {
      return modules[a].size != modules[b].size
                 ? modules[a].size > modules[b].size
                 : a < b;
    });
  }
  // Stage-1 blocks: one module each, or (stage1_chains) the stage-1 modules
  // in similarity order cut into about that many blocks of similar size,
  // each within the stage-1 limit. `s1_modules` is what stage 2 sees (§3.1).
  std::vector<std::vector<uint32_t>> s1_blocks;
  if (params.stage1_chains && !s1.empty()) {
    std::vector<uint32_t> chain;
    uint64_t chain_bytes = 0;
    for (uint32_t u : ord.order) {
      if (!in_s1[u]) continue;
      chain.push_back(u);
      chain_bytes += modules[u].size;
    }
    const uint64_t pieces =
        std::min<uint64_t>(params.stage1_chains, chain.size());
    const uint64_t target = std::max<uint64_t>(1, chain_bytes / pieces);
    std::vector<uint32_t> cur;
    uint64_t cur_bytes = 0;
    for (uint32_t u : chain) {
      const uint64_t sz = modules[u].size;
      const bool by_policy = s1_blocks.size() + 1 < pieces &&
                             cur_bytes + sz / 2 > target;
      const bool by_limit = sz > s1_limit - std::min(cur_bytes, s1_limit);
      if (!cur.empty() && (by_policy || by_limit)) {
        s1_blocks.push_back(std::move(cur));
        cur.clear();
        cur_bytes = 0;
      }
      cur.push_back(u);
      cur_bytes += sz;
    }
    if (!cur.empty()) s1_blocks.push_back(std::move(cur));
  } else {
    for (uint32_t u : s1) s1_blocks.push_back({u});
  }
  std::vector<uint32_t> s1_modules;
  for (const std::vector<uint32_t>& b : s1_blocks) {
    s1_modules.insert(s1_modules.end(), b.begin(), b.end());
  }
  // Stage 2: the rest in similarity order, cut by bytes or trial work.
  // A single oversize module must occupy a block of its own.
  auto partition = [&](const std::vector<uint64_t>& work) {
    std::vector<std::vector<uint32_t>> result;
    std::vector<uint32_t> rest;
    uint64_t remaining = 0;
    for (uint32_t u : ord.order) {
      if (in_s1[u]) continue;
      rest.push_back(u);
      remaining += work.empty() ? modules[u].size : work[u];
    }
    const uint64_t requested = params.stage2_target ? params.stage2_target : par;
    const uint64_t target_blocks =
        std::max<uint64_t>(1, std::min<uint64_t>(requested, rest.size()));
    const uint64_t target = std::max<uint64_t>(1, remaining / target_blocks);
    const uint64_t cap = params.max_block_bytes;
    std::vector<uint32_t> cur;
    uint64_t cur_bytes = 0, cur_work = 0;
    for (uint32_t u : rest) {
      const uint64_t sz = modules[u].size;
      const uint64_t cost = work.empty() ? sz : work[u];
      const bool by_policy = result.size() + 1 < target_blocks &&
                             cur_work + cost / 2 > target;
      const bool by_cap = cap && sz > cap - std::min(cur_bytes, cap);
      if (!cur.empty() && (by_policy || by_cap)) {
        result.push_back(std::move(cur));
        cur.clear();
        cur_bytes = cur_work = 0;
      }
      cur.push_back(u);
      cur_bytes += sz;
      cur_work += cost;
    }
    if (!cur.empty()) result.push_back(std::move(cur));
    return result;
  };
  auto s2 = partition({});
  // Code every block; stage-2 blocks see every stage-1 module as shared.
  const uint64_t max_coded = std::min<uint64_t>(kMaxBulkBlockBytes, kMaxSpan / 4);

  auto bytes_of = [&](const std::vector<uint32_t>& b) {
    uint64_t s = 0;
    for (uint32_t k : b) s += modules[k].size;
    return s;
  };
  struct Coded {
    std::vector<uint32_t> members;
    std::vector<uint8_t> payload;
    bool stored = false;
    uint32_t profile_index = 0;
    uint64_t work = 0;
  };
  std::vector<BlockProfile> coded_profiles;
  // Stage-1 blocks first, then stage 2. Research block scoring reads the
  // first nb1_coded once stage 1 is coded.
  std::vector<Coded> blocks;
  size_t nb1_coded = 0;
  const SpanCost base_sc = MakeSpanCost(params.span_plan, budget);
  auto priced = [&](const PlanPrices& pp) {
    SpanCost r = base_sc;
    r.lit_pm = pp.literal_pm;
    r.match_pm = pp.match_pm;
    r.kind_pm = pp.kind_pm;
    r.ppos_pm = pp.patch_pos_pm;
    r.pval_pm = pp.patch_val_pm;
    r.remap_pm = pp.remap_pm;
    r.cmd_pm = pp.command_pm;
    r.frame_pm = pp.frame_pm;
    return r;
  };
  const PlanTuning* tuning = params.tuning;
  const SpanCost sc = tuning ? priced(tuning->prices) : base_sc;
  // Research: price sets tried per coded block (the first is `sc`).
  std::vector<SpanCost> block_sets;
  if (tuning && tuning->block_score) {
    block_sets.push_back(sc);
    for (const PlanPrices& pp : tuning->alternatives)
      block_sets.push_back(priced(pp));
  }
  auto code = [&](const std::vector<uint32_t>& shared,
                  const std::vector<Published>& published,
                  std::vector<uint32_t> members, Coded* c) {
    c->members = std::move(members);
    BlockProfile trial;
    BlockProfile* record = search ? &trial : nullptr;
    if (profile) {
      c->profile_index = static_cast<uint32_t>(coded_profiles.size());
      record = &coded_profiles.emplace_back();
    }
    const uint64_t raw = bytes_of(c->members);
    c->work = raw;
    st.largest_block_bytes = std::max(st.largest_block_bytes, raw);
    c->stored = raw > max_coded;
    if (!c->stored) {
      SpanCost chosen = sc;
      if (block_sets.size() > 1) {
        // Research: keep the price set whose payload scores lowest.
        BlockTrial trial;
        trial.modules = modules;
        if (!shared.empty()) {
          for (size_t i = 0; i < nb1_coded; ++i) {
            trial.layout.push_back(blocks[i].members);
            trial.payloads.push_back(&blocks[i].payload);
            trial.stored.push_back(blocks[i].stored ? 1 : 0);
          }
          trial.s1 = static_cast<uint32_t>(nb1_coded);
        }
        trial.layout.push_back(c->members);
        trial.stored.push_back(0);
        trial.payloads.push_back(nullptr);
        uint64_t best = UINT64_MAX;
        for (const SpanCost& cand : block_sets) {
          std::vector<uint8_t> payload;
          if (!EncodeBlock(mods, ord, shared, published, c->members, arx2,
                           cand, &payload, nullptr, nullptr)) {
            return false;
          }
          if (payload.size() >= raw) continue;
          trial.payloads.back() = &payload;
          const uint64_t s = tuning->block_score(trial);
          if (s < best) {
            best = s;
            chosen = cand;
          }
        }
      }
      EncodeStats bs;
      if (!EncodeBlock(mods, ord, shared, published, c->members, arx2, chosen,
                       &c->payload, &bs, record)) {
        return false;
      }
      c->stored = c->payload.size() >= raw;
      if (!c->stored) {
        if (record) {
          record->stats = bs;
          c->work += 15 * (record->root_raw_bytes + 4 * bs.bulk_residual_words);
        }
        st.bulk_delta += bs.bulk_delta;
        st.bulk_multi_base += bs.bulk_multi_base;
        st.bulk_remap_bases += bs.bulk_remap_bases;
        st.bulk_patches += bs.bulk_patches;
        st.bulk_dup += bs.bulk_dup;
        st.bulk_arx2 += bs.bulk_arx2;
        st.bulk_copied_words += bs.bulk_copied_words;
        st.bulk_residual_words += bs.bulk_residual_words;
        st.bulk_cmd_bytes += bs.bulk_cmd_bytes;
        st.bulk_residual_bytes += bs.bulk_residual_bytes;
        st.bulk_arx2_bytes += bs.bulk_arx2_bytes;
      }
    }
    if (c->stored) {
      c->payload.clear();
      for (uint32_t k : c->members) {
        c->payload.insert(c->payload.end(), modules[k].data,
                          modules[k].data + modules[k].size);
      }
      ++st.stored_blocks;
      if (record) {
        record->root_raw_bytes = 0;
        record->stats.stored_blocks = 1;
      }
    }
    return true;
  };
  // Stage 2 plans against the stage-1 members as the decoder publishes
  // them (closed loop): each stage-1 block is decoded once it is coded.
  const size_t nb1 = s1_blocks.size();
  blocks.resize(nb1 + s2.size());
  std::vector<Published> published;
  for (size_t i = 0; i < nb1; ++i) {
    st.stage1_bytes += bytes_of(s1_blocks[i]);
    if (!code({}, {}, std::move(s1_blocks[i]), &blocks[i]) ||
        !PublishBlock(blocks[i].payload, blocks[i].stored, blocks[i].members,
                      modules, &published)) {
      return ARIXV_STATUS_INVALID_ARGUMENT;
    }
  }
  nb1_coded = nb1;
  if (params.balance_stage2_work && s2.size() > 1) {
    // Reuse published bases and cached ARX2 blobs. Discard trial payloads
    // and count only final blocks in the reported stats and profile.
    std::vector<uint64_t> work(count);
    for (const auto& members : s2) {
      for (uint32_t member : members) work[member] = modules[member].size;
      const uint64_t raw = bytes_of(members);
      if (raw > max_coded) continue;
      std::vector<uint8_t> payload;
      if (!EncodeBlock(mods, ord, s1_modules, published, members, arx2, sc,
                       &payload, nullptr, nullptr, &work)) {
        return ARIXV_STATUS_INVALID_ARGUMENT;
      }
      if (payload.size() >= raw) {
        for (uint32_t member : members) work[member] = modules[member].size;
      }
    }
    s2 = partition(work);
    blocks.resize(nb1 + s2.size());
  }
  for (size_t i = 0; i < s2.size(); ++i) {
    if (!code(s1_modules, published, std::move(s2[i]), &blocks[nb1 + i])) {
      return ARIXV_STATUS_INVALID_ARGUMENT;
    }
  }
  // Stage-2 blocks largest first (their payloads do not depend on order);
  // blocks are disjoint, so first members break ties.
  std::sort(blocks.begin() + static_cast<std::ptrdiff_t>(nb1),
            blocks.end(), [&](const Coded& a, const Coded& b) {
              const uint64_t sa = bytes_of(a.members), sb = bytes_of(b.members);
              return sa != sb ? sa > sb : a.members[0] < b.members[0];
            });
  if (search) {
    std::vector<uint64_t> first, second;
    for (size_t i = 0; i < blocks.size(); ++i) {
      (i < nb1 ? first : second).push_back(blocks[i].work);
    }
    if (search->Score(first, std::move(second))) {
      std::stable_sort(blocks.begin() + static_cast<std::ptrdiff_t>(nb1),
                       blocks.end(), [](const Coded& a, const Coded& b) {
                         return a.work > b.work;
                       });
    }
    if (search->cost_pct > budget) return ARIXV_STATUS_OK;
  }
  std::vector<std::vector<uint32_t>> layout;
  std::vector<std::vector<uint8_t>> payloads;
  std::vector<uint8_t> stored;
  if (profile) profile->clear();
  for (Coded& c : blocks) {
    if (profile) {
      BlockProfile& record = coded_profiles[c.profile_index];
      record.members = static_cast<uint32_t>(c.members.size());
      record.payload_bytes = c.payload.size();
      profile->push_back(record);
    }
    layout.push_back(std::move(c.members));
    payloads.push_back(std::move(c.payload));
    stored.push_back(c.stored ? 1 : 0);
  }
  st.stage1_blocks = static_cast<uint32_t>(nb1);
  st.stage2_blocks = static_cast<uint32_t>(s2.size());
  st.header_bytes = WriteContainer(kVersionBulk, 0, modules, count, layout,
                                   st.stage1_blocks, payloads, stored, out);
  st.version = kVersionBulk;
  return ARIXV_STATUS_OK;
}

}  // namespace

arixv_status Encode(const ModuleView* modules, size_t count,
                    const EncodeParams& params, std::vector<uint8_t>* out,
                    EncodeStats* stats, std::vector<BlockProfile>* profile) {
  EncodeStats local;
  EncodeStats& st = stats ? *stats : local;
  st = EncodeStats{};
  out->clear();
  std::vector<Mod> mods(count);
  uint64_t total = 0, largest = 0;
  for (size_t k = 0; k < count; ++k) {
    Analyze(modules[k], &mods[k]);
    total += modules[k].size;
    largest = std::max<uint64_t>(largest, modules[k].size);
  }
  const Order ord = SimilarityOrder(mods);
  const uint64_t par = std::min<uint64_t>(
      params.parallelism ? params.parallelism : kDefaultParallelism, count);
  const uint64_t budget =
      params.latency_budget_pct ? params.latency_budget_pct : kDefaultBudgetPct;
  Planner planner{modules, count, static_cast<size_t>(par), budget, total,
                  largest, mods, ord, std::vector<std::vector<uint8_t>>(count)};
  if (par < 8 || budget == 100 || params.single_layout || params.stage1_chains ||
      params.balance_stage2_work || params.hub_target != UINT32_MAX ||
      params.stage2_target) {
    return planner.Layout(params, out, st, profile, nullptr);
  }

  const auto p = static_cast<uint32_t>(par);
  Search search{{1, 4, p / 2, p}};
  auto status = planner.Layout(params, out, st, profile, &search);
  if (status != ARIXV_STATUS_OK || !st.stage1_blocks) return status;
  search.block_limit = 2 * st.largest_block_bytes;
  // Inspect the actual container to use exactly the decoder's scratch rule.
  arixv_pack_info info{};
  info.struct_size = sizeof(info);
  status = arixv_pack_inspect(out->data(), out->size(), &info);
  if (status != ARIXV_STATUS_OK) return status;
  const uint64_t scratch_limit = 2 * info.scratch_size;
  // A research scorer ranks layouts by another codec's bytes.
  const auto* score = params.tuning && params.tuning->score
                          ? &params.tuning->score : nullptr;
  const uint64_t initial = score ? (*score)(*out) : out->size();
  uint64_t best = initial;

  for (uint32_t chains : {1u, 2u, 4u}) {
    EncodeParams trial = params;
    trial.stage1_chains = chains;
    trial.balance_stage2_work = chains != 1;
    if (chains == 4) {
      trial.hub_target = p;
      trial.stage2_target = p + p / 2;
    }
    EncodeStats candidate;
    std::vector<uint8_t> bytes;
    std::vector<BlockProfile> records;
    status = planner.Layout(trial, &bytes, candidate, profile ? &records : nullptr,
                            &search);
    if (status != ARIXV_STATUS_OK) return status;
    if (bytes.empty() || candidate.largest_block_bytes > search.block_limit)
      continue;
    const uint64_t size = score ? (*score)(bytes) : bytes.size();
    if (size >= best || !search.Worthwhile(initial, size, budget)) continue;
    status = arixv_pack_inspect(bytes.data(), bytes.size(), &info);
    if (status != ARIXV_STATUS_OK) return status;
    if (info.scratch_size > scratch_limit) continue;
    best = size;
    out->swap(bytes);
    st = candidate;
    if (profile) profile->swap(records);
  }
  return ARIXV_STATUS_OK;
}

int64_t PatchPosBytesMbForTest(uint32_t skip) { return PatchPosBytesMb(skip); }

int64_t PatchValBytesMbForTest(uint32_t delta, bool same_delta) {
  return PatchValBytesMb(delta, same_delta);
}

int64_t PatchWorkForTest(uint32_t delta, bool same_delta) {
  return PatchWork(delta, same_delta);
}

void SimilarityForest(const ModuleView* modules, size_t count,
                      std::vector<uint32_t>* order,
                      std::vector<int64_t>* parent,
                      std::vector<uint64_t>* weight) {
  std::vector<Mod> mods(count);
  for (size_t k = 0; k < count; ++k) Analyze(modules[k], &mods[k]);
  Order ord = SimilarityOrder(mods);
  *order = std::move(ord.order);
  *parent = std::move(ord.parent);
  if (weight) *weight = std::move(ord.weight);
}

std::vector<SpanRef> RefineSpansForTest(
    const uint32_t* target_body, uint32_t target_words,
    const FrameSpan* frames, size_t nframes, const SpanBaseInput* bases,
    size_t nbases, const std::vector<SpanRef>& initial,
    const SpanStageOptions& opts) {
  std::vector<Frame> fr(nframes);
  for (size_t i = 0; i < nframes; ++i) fr[i] = {frames[i].begin, frames[i].nwords};
  const SpanCost sc{true, opts.time_w, false};
  SpanContext ctx{target_body, target_words, fr.data(), fr.size(),
                  bases,       nbases,       MakeSpanPricing(opts.bpw, sc)};
  std::vector<SpanRef> cur = initial;
  if (opts.run_extend) ExtendCopySpanEdges(ctx, &cur);
  if (opts.run_bridge) BridgeAndCoalesceSpans(ctx, &cur);
  if (opts.run_cut) {
    std::vector<SpanRef> cut;
    CutDensePatchSpans(ctx, cur, &cut);
    cur.swap(cut);
  }
  return cur;
}

}  // namespace bulk
}  // namespace pack
}  // namespace v1
}  // namespace arixv
