// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// ARXP shader-pack encoder: block layout policy and header writer
// (docs/format-arxp.md; public API in include/arixv/arixv.h). The block
// coder and copy planner are in src/pack_block.inc.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <numeric>
#include <string_view>
#include <utility>
#include <vector>

#include "arixv/arixv.h"
#include "container.h"
#include "grammar_tables.h"
#include "model.h"
#include "operand_cursor.h"
#include "pack.h"
#include "platform.h"

#if !defined(ARIXV_ENCODER) || (ARIXV_ENCODER == 0)
#error "src/arixv_pack_encode.cpp requires -DARIXV_ENCODER=1"
#endif

namespace arixv {
inline namespace v1 {
namespace pack {
namespace {

static_assert(ARIXV_PACK_ENCODE_OPTIONS_V1_SIZE == 24u,
              "v1 arixv_pack_encode_options is frozen");
static_assert(sizeof(arixv_pack_encode_options) ==
              ARIXV_PACK_ENCODE_OPTIONS_V1_SIZE);
static_assert(offsetof(arixv_pack_encode_options, parallelism) == 8u);
static_assert(offsetof(arixv_pack_encode_options, latency_budget_pct) == 12u);
static_assert(offsetof(arixv_pack_encode_options, max_block_bytes) == 16u);

constexpr uint32_t kDefaultParallelism = 8;

// x * pct / 100 without overflow: x <= 2^52 (2^20 modules of at most 2^32
// bytes, aliasing allowed) and pct <= 100000 would overflow 64 bits as a
// plain product. Exact: (100q + r) * p / 100 = q * p + floor(r * p / 100).
uint64_t ScalePct(uint64_t x, uint64_t pct) {
  return (x / 100) * pct + (x % 100) * pct / 100;
}
// A coded block stages two uint32_t rANS records per input byte in the
// worst case (byte model). On ILP32 a block above PTRDIFF_MAX / 8 bytes
// (~256 MiB) would exceed std::vector's max_size(), so such blocks are
// stored directly, as single-module arixv_encode does.
constexpr uint64_t kMaxCodedBlockBytes = kMaxSpan / (2u * sizeof(uint32_t));
constexpr uint32_t kDefaultBudgetPct = 150;

void PutVar(std::vector<uint8_t>& out, uint64_t v) {
  while (v >= 0x80) {
    out.push_back(static_cast<uint8_t>(v | 0x80));
    v >>= 7;
  }
  out.push_back(static_cast<uint8_t>(v));
}
void PutLe64(std::vector<uint8_t>& out, uint64_t v) {
  for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

bool ValidOptions(const arixv_pack_encode_options* o) {
  if (!o) return true;
  if (o->struct_size < ARIXV_PACK_ENCODE_OPTIONS_V1_SIZE ||
      o->struct_size > kMaxOptionsStructSize) {
    return false;
  }
  if (o->struct_size > sizeof(arixv_pack_encode_options) &&
      !HasZeroTrailingBytes(o, sizeof(arixv_pack_encode_options),
                            o->struct_size)) {
    return false;
  }
  constexpr uint32_t kKnown =
      ARIXV_PACK_ENCODE_FAST_DECODE | ARIXV_PACK_ENCODE_V1;
  if ((o->flags & ~kKnown) != 0) return false;
  return o->latency_budget_pct == 0 ||
         (o->latency_budget_pct >= 100 && o->latency_budget_pct <= 100000);
}

// Worst-case header: fixed bytes and counts (8 + 3 * 3), checksum (8), and
// per module a size (5), block (3) and position (3) varint and a block
// length (10, every block a module).
uint64_t BoundOf(const size_t* sizes, uint32_t count) {
  if (!sizes || count == 0 || count > kMaxModules) return 0;
  uint64_t total = 8 + 3 * 3 + 8;
  for (uint32_t k = 0; k < count; ++k) {
    // Widen before adding: on ILP32 a size near UINT32_MAX would wrap.
    if (sizes[k] > UINT32_MAX || uint64_t{sizes[k]} > kMaxSpan) return 0;
    total += uint64_t{sizes[k]} + 5 + 3 + 3 + 10;
  }
  return total;
}

// ---------------------------------------------------------------------------
// Similarity forest (v2 layout): a maximum spanning forest over shared
// 3-instruction n-grams of instruction tokens with ID operands masked.
// Encoder-only; its output only steers grouping, hubs and coding order.
// ---------------------------------------------------------------------------
constexpr uint32_t kNgram = 3;
constexpr uint32_t kNone = UINT32_MAX;
// ID operand values at or above this are not treated as IDs by the scan.
constexpr uint32_t kMaxScanId = 1u << 18;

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

uint32_t LoadWord(const uint8_t* p) {
  uint32_t w;
  std::memcpy(&w, p, 4);
  return w;
}

bool IsIdCategory(OperandCategory c) {
  return c == OperandCategory::kIdResult ||
         c == OperandCategory::kIdResultType ||
         c == OperandCategory::kIdRef || c == OperandCategory::kIdScope ||
         c == OperandCategory::kIdMemorySemantics;
}

// Fixed-word-count core instructions: their ID operands are positional, so
// a mask gives the same positions as the operand walk.
struct FastOps {
  static constexpr uint32_t kMaxOp = 512;
  uint8_t wc[kMaxOp] = {};
  uint32_t mask[kMaxOp] = {};
  FastOps() {
    const uint16_t n = NumCoreInstructions();
    for (uint16_t i = 0; i < n; ++i) {
      const InstructionDesc& d = GetCoreInstruction(i);
      if (d.opcode < kMaxOp && d.fixed_word_count && d.min_word_count >= 1 &&
          d.min_word_count <= 33) {
        const OperandSlotDesc* slots = GetOperandSlots(d);
        uint32_t m = 0;
        for (uint8_t sl = 0; sl < d.num_operands; ++sl) {
          if (IsIdCategory(GetOperandKind(slots[sl].kind).category)) {
            m |= 1u << sl;
          }
        }
        wc[d.opcode] = static_cast<uint8_t>(d.min_word_count);
        mask[d.opcode] = m;
      }
    }
  }
};

const FastOps& Fast() {
  static const FastOps t;
  return t;
}

bool WordHasNul(uint32_t w) {
  return ((w - 0x01010101u) & ~w & 0x80808080u) != 0;
}

struct ScanFrame {
  uint32_t begin, nwords;
};

// Frames the module body and marks its ID operand words (values below
// kMaxScanId). False unless the module is native-order SPIR-V of at least
// 20 bytes, a multiple of 4, whose instructions all have a word count >= 1
// and end within the module.
bool ScanIds(const uint8_t* bytes, size_t size, std::vector<ScanFrame>* frames,
             std::vector<uint8_t>* is_id) {
  frames->clear();
  is_id->clear();
  if (size < 20 || size % 4 != 0 || size / 4 > UINT32_MAX ||
      LoadWord(bytes) != 0x07230203u) {
    return false;
  }
  const uint8_t* body = bytes + 20;
  const uint32_t end = static_cast<uint32_t>(size / 4 - 5);
  is_id->assign(end, 0);
  auto word = [&](uint32_t i) { return LoadWord(body + 4 * size_t{i}); };
  auto add = [&](uint32_t p, uint32_t v) {
    if (v < kMaxScanId) (*is_id)[p] = 1;
  };
  const FastOps& fast = Fast();
  std::array<std::pair<uint32_t, const ExtInstSetDesc*>, 16> sets{};
  size_t nsets = 0;
  OperandCursor cursor;
  uint32_t pos = 0;
  while (pos < end) {
    const uint32_t w0 = word(pos);
    const uint32_t op = w0 & 0xffffu;
    const uint32_t wc = w0 >> 16;
    if (wc == 0 || wc > end - pos) return false;
    frames->push_back({pos, wc});
    if (op < FastOps::kMaxOp && fast.wc[op] == wc) {
      for (uint32_t m = fast.mask[op]; m; m &= m - 1) {
        const uint32_t p = pos + 1 + static_cast<uint32_t>(Ctz32(m));
        add(p, word(p));
      }
      pos += wc;
      continue;
    }
    if (op == 11 && wc >= 3) {  // OpExtInstImport
      const uint32_t id = word(pos + 1);
      add(pos + 1, id);
      if (nsets < sets.size()) {
        const char* str =
            reinterpret_cast<const char*>(body + 4 * size_t{pos + 2});
        const size_t cap = size_t{wc - 2} * 4;
        size_t len = 0;
        while (len < cap && str[len] != '\0') ++len;
        const ExtInstSetDesc* set =
            FindExtInstSet(std::string_view(str, len));
        if (set) sets[nsets++] = {id, set};
      }
      pos += wc;
      continue;
    }
    const InstructionDesc* desc = FindInstruction(op);
    if (desc && wc >= desc->min_word_count) {
      cursor.Begin(desc, wc, false);
      const uint32_t operand_words = wc - 1;
      uint32_t consumed = 0;
      while (consumed < operand_words) {
        const OperandCursor::Field f = cursor.Next();
        if (f.type != OperandCursor::FieldType::kOperand) break;
        const uint32_t p = pos + 1 + consumed;
        const uint32_t v = word(p);
        uint32_t span = 1;
        if (IsIdCategory(f.category)) {
          add(p, v);
          if (op == 12 && f.slot == 2) {  // OpExtInst set operand
            const ExtInstSetDesc* found = nullptr;
            for (size_t k = 0; k < nsets; ++k) {
              if (sets[k].first == v) {
                found = sets[k].second;
                break;
              }
            }
            cursor.SetExtInstSet(found);
          }
        } else if (f.category == OperandCategory::kLiteralString) {
          const uint32_t rem = operand_words - consumed;
          span = 0;
          while (span < rem) {
            if (WordHasNul(word(p + span++))) break;
          }
        } else if (f.category ==
                   OperandCategory::kLiteralContextDependentNumber) {
          break;
        }
        cursor.Consume(f, span, v);
        consumed += span;
      }
    }
    pos += wc;
  }
  return true;
}

struct SimMod {
  const uint8_t* data = nullptr;
  size_t size = 0;
  uint64_t hash = 0;
  bool structural = false;
  std::vector<uint64_t> tok;  // per instruction, IDs masked
};

void Analyze(const ModuleView& v, SimMod* m) {
  m->data = v.data;
  m->size = v.size;
  m->hash = HashBytes(v.data, v.size);
  std::vector<ScanFrame> frames;
  std::vector<uint8_t> is_id;
  if (!ScanIds(v.data, v.size, &frames, &is_id)) return;
  m->structural = true;
  const uint8_t* body = v.data + 20;
  m->tok.resize(frames.size());
  for (size_t f = 0; f < frames.size(); ++f) {
    uint64_t h = Mix64(frames[f].nwords);
    for (uint32_t i = 0; i < frames[f].nwords; ++i) {
      const uint32_t at = frames[f].begin + i;
      h = Mix64(h ^ (is_id[at] ? 0x100000000ull
                               : uint64_t{LoadWord(body + 4 * size_t{at})}));
    }
    m->tok[f] = h;
  }
}

uint64_t NgramKey(const SimMod& m, size_t f) {
  uint64_t h = 0;
  for (uint32_t k = 0; k < kNgram; ++k) h = Mix64(h ^ m.tok[f + k]);
  return h;
}

bool SameBytes(const SimMod& a, const SimMod& b) {
  return a.size == b.size &&
         (a.size == 0 || std::memcmp(a.data, b.data, a.size) == 0);
}

struct SimForest {
  std::vector<uint32_t> order;   // every module once, each after its parent
  std::vector<int64_t> parent;   // most similar earlier module, or -1
  std::vector<uint64_t> weight;  // parent edge weight
};

// Exact duplicates hang off their lowest-index copy (weight size / 4). The
// other structural modules (>= kNgram instructions) grow Prim-style: always
// the unvisited module with the heaviest edge (shared n-grams, counted
// through keys held by 2..95 modules, top 16 neighbours) to a visited one,
// lowest index on ties; with none, the unvisited module of highest degree.
// Edges below 4 make no parent. The rest follow in index order.
SimForest SimilarityForest(const ModuleView* modules, size_t count) {
  std::vector<SimMod> mods(count);
  for (size_t k = 0; k < count; ++k) Analyze(modules[k], &mods[k]);
  const uint32_t n = static_cast<uint32_t>(count);
  SimForest res;
  res.parent.assign(n, -1);
  res.weight.assign(n, 0);
  std::vector<uint32_t> dup_of(n, kNone);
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
            dup_of[i] = j;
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
    if (dup_of[i] != kNone) continue;
    if (mods[i].structural && mods[i].tok.size() >= kNgram) {
      ustruct.push_back(i);
    } else {
      unonstruct.push_back(i);
    }
  }
  const uint32_t u_count = static_cast<uint32_t>(ustruct.size());
  std::vector<std::pair<uint64_t, uint32_t>> inv;
  {
    std::vector<uint64_t> keys;
    for (uint32_t ui = 0; ui < u_count; ++ui) {
      const SimMod& m = mods[ustruct[ui]];
      keys.clear();
      for (size_t f = 0; f + kNgram <= m.tok.size(); ++f) {
        keys.push_back(NgramKey(m, f));
      }
      std::sort(keys.begin(), keys.end());
      keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
      for (uint64_t k : keys) inv.push_back({k, ui});
    }
    std::sort(inv.begin(), inv.end());
  }
  // These offsets count n-grams across the whole pack, not module IDs.
  std::vector<std::vector<std::pair<size_t, size_t>>> buckets(u_count);
  for (size_t r = 0; r < inv.size();) {
    size_t e = r + 1;
    while (e < inv.size() && inv[e].first == inv[r].first) ++e;
    if (e - r >= 2 && e - r < 96) {
      for (size_t a = r; a < e; ++a) {
        buckets[inv[a].second].push_back({r, e});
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
        for (size_t a = b.first; a < b.second; ++a) {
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
    if (dup_of[i] != kNone) dups[dup_of[i]].push_back(i);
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

// Layout policy switches: all off is the frozen v1 encoder.
struct LayoutMode {
  bool sim_order = false;    // stage-2 grouping by the similarity forest
  bool tree_coding = false;  // forest DFS coding order (explicit positions)
  bool sim_hubs = false;     // stage-1 hubs by similarity-forest weight
};

struct Layout {
  std::vector<std::vector<uint32_t>> s1, s2;  // members in coding order
  bool operator==(const Layout& o) const { return s1 == o.s1 && s2 == o.s2; }
};

// Block layout (docs/development/multi-module-pack-api.md §5). P is the
// effective parallelism and B the latency budget (percent / 100); decode
// time is modelled as proportional to decoded bytes, so no schedule beats
// the floor F = max(largest module, total / P).
//  - Stage 1: up to P/2 hub modules, capped at a quarter of the modules,
//    one per block. v1 hubs are the modules the whole-set plan copies most
//    from (exact duplicates count toward their first occurrence); with
//    sim_hubs, the modules with the largest summed similarity-forest edge
//    weight to their children. Stage 1 runs before stage 2, so only
//    modules of at most (B - 1) * F may join it: B = 1 means no stage 1.
//  - Stage 2: the rest, ordered so each module follows its parent (DFS of
//    the parent forest: the whole-set plan's most-copied base, or with
//    sim_order the similarity forest), cut nearest to a byte target of at
//    least max(rest / 2P, largest stage-2 module). List scheduling bounds
//    stage 2 by rest / P + largest block, so the target may grow to
//    B * F - largest stage-1 module - rest / P: spare budget buys larger
//    blocks.
//  - A block closes before it would exceed max_block_bytes.
//  - Blocks are numbered largest first. Members are coded in ascending
//    module order, or with tree_coding in DFS order (also at P = 1).
// All arithmetic is integer, so layout is identical on every host.
void BuildLayout(const ModuleView* modules, size_t count,
                 const EncodeParams& params, const LayoutMode& mode,
                 const SimForest* sim, Layout* layout) {
  const uint64_t par = std::min<uint64_t>(
      params.parallelism ? params.parallelism : kDefaultParallelism, count);
  const uint64_t budget_pct =
      params.latency_budget_pct ? params.latency_budget_pct : kDefaultBudgetPct;
  uint64_t total_bytes = 0, largest_bytes = 0;
  for (size_t k = 0; k < count; ++k) {
    total_bytes += modules[k].size;
    largest_bytes = std::max<uint64_t>(largest_bytes, modules[k].size);
  }
  const uint64_t floor_bytes =
      std::max<uint64_t>(largest_bytes, total_bytes / par);

  std::vector<std::vector<uint32_t>>& s1_blocks = layout->s1;
  std::vector<std::vector<uint32_t>>& s2_blocks = layout->s2;
  s1_blocks.clear();
  s2_blocks.clear();
  std::vector<char> in_stage1(count, 0);
  std::vector<uint32_t> seq;  // stage-2 members in assignment order
  std::vector<int64_t> parent(count, -1);
  if (par > 1 || mode.sim_order || mode.tree_coding) {  // par > 1: count > 1
    uint64_t want = std::max<uint64_t>(par / 2, 1);
    want = std::min<uint64_t>(want, count / 4);
    want = std::min<uint64_t>(want, count - 1);
    if (par == 1) want = 0;  // a forest at P = 1: one block, no stage 1
    const uint64_t limit = ScalePct(floor_bytes, budget_pct - 100);
    // No allowance (100%, or all-empty sets) means no stage 1 at all: even
    // empty modules would otherwise fit a zero limit.
    if (limit == 0) want = 0;
    // The whole-set plan gives the v1 parents and hub credits.
    const bool need_plan = !mode.sim_order || (want > 0 && !mode.sim_hubs);
    std::vector<uint64_t> copied(count, 0);
    if (need_plan) {
      Plan whole;
      PlanBlock(modules, count, nullptr, 0, &whole);
      std::vector<uint32_t> from_stamp(count, 0);
      std::vector<uint64_t> from_val(count, 0);
      std::vector<uint32_t> touched;
      for (size_t t = 0; t < whole.size(); ++t) {
        touched.clear();
        const uint32_t stamp = static_cast<uint32_t>(t + 1);
        for (const Copy& c : whole[t]) {
          copied[c.base] += c.len;
          if (from_stamp[c.base] != stamp) {
            from_stamp[c.base] = stamp;
            from_val[c.base] = 0;
            touched.push_back(c.base);
          }
          from_val[c.base] += c.len;
        }
        // Most-copied base, ties to the lowest index (order-independent).
        uint64_t best = 0;
        for (uint32_t base : touched) {
          const uint64_t v = from_val[base];
          if (v > best || (v == best && best && base < parent[t])) {
            best = v;
            parent[t] = base;
          }
        }
      }
      // Exact duplicates: parent = first occurrence, credited with an
      // instruction-count estimate (about 16 bytes per instruction).
      std::vector<std::pair<uint64_t, uint32_t>> hashed(count);
      for (uint32_t k = 0; k < count; ++k) {
        const uint64_t hsh = Fnv1a(modules[k].data, modules[k].size) ^
                             (uint64_t{modules[k].size} << 1);
        hashed[k] = {hsh, k};
      }
      std::sort(hashed.begin(), hashed.end());
      for (size_t run = 0; run < count;) {
        size_t end = run + 1;
        while (end < count && hashed[end].first == hashed[run].first) ++end;
        for (size_t a = run + 1; a < end; ++a) {
          const uint32_t k = hashed[a].second;
          for (size_t b = run; b < a; ++b) {
            const uint32_t j = hashed[b].second;
            if (modules[j].size == modules[k].size &&
                (modules[k].size == 0 ||
                 std::memcmp(modules[j].data, modules[k].data,
                             modules[k].size) == 0)) {
              parent[k] = j;
              copied[j] += std::max<uint64_t>(1, modules[k].size / 16);
              break;
            }
          }
        }
        run = end;
      }
    }
    if (mode.sim_hubs) {
      copied.assign(count, 0);
      for (uint32_t k = 0; k < count; ++k) {
        if (sim->parent[k] >= 0) copied[sim->parent[k]] += sim->weight[k];
      }
    }
    std::vector<uint32_t> idx(count);
    std::iota(idx.begin(), idx.end(), 0u);
    std::sort(idx.begin(), idx.end(), [&](uint32_t a, uint32_t b) {
      return copied[a] != copied[b] ? copied[a] > copied[b] : a < b;
    });
    for (size_t j = 0, taken = 0; j < count && taken < want; ++j) {
      if (copied[idx[j]] == 0) break;
      if (modules[idx[j]].size > limit) continue;
      in_stage1[idx[j]] = 1;
      ++taken;
    }
    for (uint32_t k = 0; k < count; ++k) {
      if (in_stage1[k]) s1_blocks.push_back({k});
    }
    // DFS of the parent forest; stage-1 members act as roots' parents.
    std::vector<std::vector<uint32_t>> kids(count);
    std::vector<uint32_t> roots;
    if (mode.sim_order) {
      // Children and roots in the similarity forest's own order.
      for (uint32_t k : sim->order) {
        if (in_stage1[k]) continue;
        const int64_t p = sim->parent[k];
        if (p >= 0 && !in_stage1[p]) {
          kids[p].push_back(k);
        } else {
          roots.push_back(k);
        }
      }
    } else {
      for (uint32_t k = 0; k < count; ++k) {
        if (in_stage1[k]) continue;
        if (parent[k] >= 0 && !in_stage1[parent[k]]) {
          kids[parent[k]].push_back(k);
        } else {
          roots.push_back(k);
        }
      }
    }
    std::vector<uint32_t> stack;
    for (uint32_t r : roots) {
      stack.push_back(r);
      while (!stack.empty()) {
        const uint32_t k = stack.back();
        stack.pop_back();
        seq.push_back(k);
        for (size_t c = kids[k].size(); c-- > 0;) stack.push_back(kids[k][c]);
      }
    }
  } else {
    for (uint32_t k = 0; k < count; ++k) seq.push_back(k);
  }
  {
    const uint64_t target = par > 1 ? 2 * par : 1;  // ~two blocks per worker
    uint64_t rest_bytes = 0, largest_rest = 0;
    for (uint32_t k : seq) {
      rest_bytes += modules[k].size;
      largest_rest = std::max<uint64_t>(largest_rest, modules[k].size);
    }
    const uint64_t per =
        std::max<uint64_t>(1, (seq.size() + target - 1) / target);
    uint64_t per_bytes = rest_bytes / target + (rest_bytes % target != 0);
    per_bytes = std::max(per_bytes, largest_rest);
    uint64_t s1_largest = 0;
    for (uint32_t k = 0; k < count; ++k) {
      if (in_stage1[k]) {
        s1_largest = std::max<uint64_t>(s1_largest, modules[k].size);
      }
    }
    const int64_t grow = static_cast<int64_t>(ScalePct(floor_bytes, budget_pct)) -
                         static_cast<int64_t>(s1_largest) -
                         static_cast<int64_t>(rest_bytes / par);
    if (par > 1 && grow > static_cast<int64_t>(per_bytes)) {
      per_bytes = std::min<uint64_t>(static_cast<uint64_t>(grow), total_bytes);
    }
    const bool by_bytes = rest_bytes > 0;
    const uint64_t cap = params.max_block_bytes;
    std::vector<uint32_t> cur;
    uint64_t cur_bytes = 0;
    for (uint32_t k : seq) {
      // Close the block when adding k would end farther from the target
      // than stopping (nearest rounding).
      const bool by_policy =
          par > 1 && (by_bytes ? cur_bytes + modules[k].size / 2 > per_bytes
                               : cur.size() >= per);
      const bool full =
          !cur.empty() &&
          (by_policy ||
           (cap && modules[k].size > cap - std::min(cur_bytes, cap)));
      if (full) {
        s2_blocks.push_back(std::move(cur));
        cur.clear();
        cur_bytes = 0;
      }
      cur.push_back(k);
      cur_bytes += modules[k].size;
    }
    if (!cur.empty()) s2_blocks.push_back(std::move(cur));
    // v1: ascending coding order inside each block, so copy sources come
    // first (plan parents precede their children) and the header can use
    // the implicit order. tree_coding keeps the DFS order (explicit
    // positions). The test hook reverses it.
    for (auto& blk : s2_blocks) {
      if (!mode.tree_coding) std::sort(blk.begin(), blk.end());
      if (params.reverse_coding_order) std::reverse(blk.begin(), blk.end());
    }
  }
  auto bytes_of = [&](const std::vector<uint32_t>& b) {
    uint64_t s = 0;
    for (uint32_t k : b) s += modules[k].size;
    return s;
  };
  auto sort_blocks = [&](std::vector<std::vector<uint32_t>>& blks) {
    const size_t n = blks.size();
    std::vector<uint64_t> sz(n);
    std::vector<uint32_t> order(n);
    for (size_t i = 0; i < n; ++i) {
      sz[i] = bytes_of(blks[i]);
      order[i] = static_cast<uint32_t>(i);
    }
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
      return sz[a] != sz[b] ? sz[a] > sz[b] : a < b;
    });
    std::vector<std::vector<uint32_t>> sorted;
    sorted.reserve(n);
    for (uint32_t i : order) sorted.push_back(std::move(blks[i]));
    blks = std::move(sorted);
  };
  sort_blocks(s1_blocks);
  sort_blocks(s2_blocks);
}

// Codes every block of `layout` and writes the pack. Stage-1 blocks are
// decoded back so stage-2 blocks see the shared members exactly as the
// decoder will (stored blocks share bytes only). Blocks that do not
// compress are stored.
arixv_status CodeLayout(const ModuleView* modules, size_t count,
                        const Layout& layout, uint8_t version, uint8_t codec,
                        std::vector<uint8_t>* out_ptr, EncodeStats* stats) {
  std::vector<uint8_t>& out = *out_ptr;
  EncodeStats& st = *stats;
  st = EncodeStats{};
  out.clear();
  const std::vector<std::vector<uint32_t>>& s1_blocks = layout.s1;
  const std::vector<std::vector<uint32_t>>& s2_blocks = layout.s2;
  auto bytes_of = [&](const std::vector<uint32_t>& b) {
    uint64_t s = 0;
    for (uint32_t k : b) s += modules[k].size;
    return s;
  };
  std::vector<std::vector<uint8_t>> payloads;
  std::vector<uint8_t> stored;
  std::vector<std::vector<DecodedMember>> s1_decoded;
  std::vector<SharedMember> shared;
  auto views_of = [&](const std::vector<uint32_t>& b) {
    std::vector<ModuleView> v;
    for (uint32_t k : b) v.push_back(modules[k]);
    return v;
  };
  auto raw_of = [&](const std::vector<uint32_t>& b) {
    std::vector<uint8_t> raw;
    for (uint32_t k : b) {
      if (modules[k].size) {
        raw.insert(raw.end(), modules[k].data,
                   modules[k].data + modules[k].size);
      }
    }
    return raw;
  };
  for (int stage = 1; stage <= 2; ++stage) {
    if (stage == 2) {
      for (const auto& dec : s1_decoded) {
        for (const DecodedMember& d : dec) {
          SharedMember m;
          m.bytes = d.data();
          m.size = d.size();
          if (d.valid) {
            m.valid = true;
            m.words = d.words.data();
            m.nwords = d.words.size();
            m.starts = d.starts.data();
            m.nframes = d.starts.size() - 1;
            m.mask = d.mask.data();
          }
          shared.push_back(m);
        }
      }
    }
    for (const auto& b : stage == 1 ? s1_blocks : s2_blocks) {
      const auto v = views_of(b);
      const SharedMember* sh = stage == 2 ? shared.data() : nullptr;
      const size_t ns = stage == 2 ? shared.size() : 0;
      const uint64_t raw_bytes = bytes_of(b);
      std::vector<uint8_t> payload;
      bool use_stored = raw_bytes > kMaxCodedBlockBytes;
      if (!use_stored) {
        Plan plan;
        PlanBlock(v.data(), v.size(), sh, ns, &plan, version);
        if (!EncodeBlock(v.data(), v.size(), plan, version, codec, sh, ns,
                         &payload)) {
          return ARIXV_STATUS_INVALID_ARGUMENT;  // internal inconsistency
        }
        use_stored = payload.size() >= raw_bytes;
      }
      if (stage == 1) {
        s1_decoded.emplace_back();
        std::vector<DecodedMember>& dec = s1_decoded.back();
        if (use_stored) {
          dec.resize(b.size());
          for (size_t j = 0; j < b.size(); ++j) {
            const ModuleView& m = modules[b[j]];
            dec[j].bytes.assign(m.data, m.data + m.size);
          }
        } else {
          std::vector<uint64_t> sizes;
          for (uint32_t k : b) sizes.push_back(modules[k].size);
          const arixv_status ds = DecodeBlock(
              payload.data(), payload.size(), version, codec, sizes.data(),
              static_cast<uint32_t>(b.size()), nullptr, 0, &dec);
          if (ds != ARIXV_STATUS_OK) return ARIXV_STATUS_INVALID_ARGUMENT;
        }
        st.stage1_bytes += raw_bytes;
      }
      st.largest_block_bytes = std::max(st.largest_block_bytes, raw_bytes);
      payloads.push_back(use_stored ? raw_of(b) : std::move(payload));
      stored.push_back(use_stored ? 1 : 0);
    }
  }

  // Header.
  const uint32_t s1 = static_cast<uint32_t>(s1_blocks.size());
  const uint32_t s2 = static_cast<uint32_t>(s2_blocks.size());
  std::vector<uint32_t> block_of(count), order_of(count);
  bool implicit = true;
  uint32_t gb = 0;
  for (const auto* list : {&s1_blocks, &s2_blocks}) {
    for (const auto& b : *list) {
      for (uint32_t j = 0; j < b.size(); ++j) {
        block_of[b[j]] = gb;
        order_of[b[j]] = j;
        if (j && b[j] < b[j - 1]) implicit = false;
      }
      ++gb;
    }
  }
  out.insert(out.end(), kMagic, kMagic + 4);
  out.push_back(version);
  out.push_back(implicit ? kPackImplicitOrder : 0);
  out.push_back(codec);
  out.push_back(0);
  PutVar(out, count);
  PutVar(out, s1);
  PutVar(out, s2);
  for (size_t k = 0; k < count; ++k) {
    PutVar(out, modules[k].size);
    PutVar(out, block_of[k]);
  }
  if (!implicit) {
    for (size_t k = 0; k < count; ++k) PutVar(out, order_of[k]);
  }
  for (size_t b = 0; b < payloads.size(); ++b) {
    PutVar(out, (uint64_t{payloads[b].size()} << 1) | stored[b]);
  }
  PutLe64(out, Fnv1a(out.data(), out.size()));
  st.header_bytes = out.size();
  for (const auto& p : payloads) out.insert(out.end(), p.begin(), p.end());
  for (uint8_t s : stored) st.stored_blocks += s;
  st.stage1_blocks = s1;
  st.stage2_blocks = s2;
  st.version = version;
  st.candidates = 1;
  return ARIXV_STATUS_OK;
}

}  // namespace

// v1: the frozen v1 layout and coder. v2: the similarity-forest layout in
// DFS coding order, under two hub policies (similarity weight, then the
// whole-set plan's copy counts); a layout identical to the first is not
// coded again, and the smaller complete pack wins (the first on ties).
arixv_status Encode(const ModuleView* modules, size_t count,
                    const EncodeParams& params, std::vector<uint8_t>* out,
                    EncodeStats* stats) {
  EncodeStats local;
  EncodeStats& st = stats ? *stats : local;
  if (params.version == kVersion) {
    Layout layout;
    BuildLayout(modules, count, params, LayoutMode{}, nullptr, &layout);
    return CodeLayout(modules, count, layout, kVersion, params.codec_flags,
                      out, &st);
  }
  if (params.version != kVersion2 || params.codec_flags != kCodecWarm) {
    return ARIXV_STATUS_INVALID_ARGUMENT;
  }
  const SimForest sim = SimilarityForest(modules, count);
  Layout first, second;
  BuildLayout(modules, count, params, LayoutMode{true, true, true}, &sim,
              &first);
  BuildLayout(modules, count, params, LayoutMode{true, true, false}, &sim,
              &second);
  arixv_status rc =
      CodeLayout(modules, count, first, kVersion2, kCodecWarm, out, &st);
  if (rc != ARIXV_STATUS_OK || second == first) return rc;
  std::vector<uint8_t> alt;
  EncodeStats alt_st;
  rc = CodeLayout(modules, count, second, kVersion2, kCodecWarm, &alt,
                  &alt_st);
  if (rc != ARIXV_STATUS_OK) return rc;
  if (alt.size() < out->size()) {
    out->swap(alt);
    st = alt_st;
  }
  st.candidates = 2;
  return ARIXV_STATUS_OK;
}

namespace {

arixv_status EncodeImpl(const void* const* modules, const size_t* sizes,
                        uint32_t count, void* out, size_t* out_size,
                        const arixv_pack_encode_options* opts) {
  if (!modules || !sizes || !out || !out_size || !ValidOptions(opts) ||
      count == 0 || count > kMaxModules) {
    return ARIXV_STATUS_INVALID_ARGUMENT;
  }
  std::vector<ModuleView> views(count);
  for (uint32_t k = 0; k < count; ++k) {
    if (sizes[k] > UINT32_MAX || uint64_t{sizes[k]} > kMaxSpan ||
        (!modules[k] && sizes[k])) {
      return ARIXV_STATUS_INVALID_ARGUMENT;
    }
    views[k] = {static_cast<const uint8_t*>(modules[k]), sizes[k]};
  }
  EncodeParams p;
  p.version = kVersion2;  // the default; FAST_DECODE and V1 select v1
  if (opts) {
    p.parallelism = opts->parallelism;
    p.latency_budget_pct = opts->latency_budget_pct;
    p.max_block_bytes = opts->max_block_bytes;
    if (opts->flags & (ARIXV_PACK_ENCODE_V1 | ARIXV_PACK_ENCODE_FAST_DECODE)) {
      p.version = kVersion;
    }
    if (opts->flags & ARIXV_PACK_ENCODE_FAST_DECODE) {
      p.codec_flags |= kCodecFastDecode;
    }
  }
  std::vector<uint8_t> encoded;
  const arixv_status st = Encode(views.data(), count, p, &encoded, nullptr);
  if (st != ARIXV_STATUS_OK) return st;
  if (*out_size < encoded.size()) {
    *out_size = encoded.size();
    return ARIXV_STATUS_BUFFER_TOO_SMALL;
  }
  std::memcpy(out, encoded.data(), encoded.size());
  *out_size = encoded.size();
  return ARIXV_STATUS_OK;
}

}  // namespace
}  // namespace pack
}  // namespace v1
}  // namespace arixv

extern "C" {

size_t ARIXV_CALL arixv_pack_encode_bound(
    const size_t* sizes, uint32_t count,
    const arixv_pack_encode_options* opts) ARIXV_NOEXCEPT {
  if (!arixv::v1::pack::ValidOptions(opts)) return 0;
  const uint64_t b = arixv::v1::pack::BoundOf(sizes, count);
  if (b > arixv::v1::pack::kMaxSpan || b > SIZE_MAX) return 0;
  return static_cast<size_t>(b);
}

arixv_status ARIXV_CALL arixv_pack_encode(
    const void* const* modules, const size_t* sizes, uint32_t count,
    void* out, size_t* out_size,
    const arixv_pack_encode_options* opts) ARIXV_NOEXCEPT {
#if ARIXV_HAS_EXCEPTIONS
  try {
    return arixv::v1::pack::EncodeImpl(modules, sizes, count, out, out_size,
                                       opts);
  } catch (...) {
    return ARIXV_STATUS_OUT_OF_MEMORY;
  }
#else
  return arixv::v1::pack::EncodeImpl(modules, sizes, count, out, out_size,
                                     opts);
#endif
}

}  // extern "C"
