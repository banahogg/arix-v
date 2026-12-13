// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: see arxp_residual_ctx.h and
// docs/development/arxp-residual-context.md.

#include "arxp_residual_ctx.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "grammar_tables.h"
#include "pack_bulk.h"
#include "tracker.h"
#ifndef ARIXV_JOINT_BENCH
#include "research_pack.h"

#ifndef ARIXV_RESEARCH_INST_COST
#error "arxp_residual_ctx needs the per-instruction cost library"
#endif
#endif

namespace arixv_trace {
namespace rctx {

namespace {

constexpr uint16_t kOpFunction = 54;
constexpr uint16_t kOpVariable = 59;
#ifndef ARIXV_JOINT_BENCH
// EncodeModuleInstCosts reads a process-wide double accumulator, so a
// block's total carries rounding noise that grows with what the process
// encoded before (each symbol adds up to an ulp of the running total;
// ~1e-5 bits per block on the corpus when run alone). Costs closer than
// this are treated as equal.
double Tol(const std::vector<double>& cum) {
  return 1e-3 + 1e-14 * std::fabs(cum.back()) * static_cast<double>(cum.size());
}

const uint32_t* BodyOf(const Trace& t, uint32_t member) {
  return reinterpret_cast<const uint32_t*>(
             t.modules[t.members[member].module].data()) + 5;
}
uint32_t BodyWords(const Member& m) {
  return m.size >= 20 ? static_cast<uint32_t>(m.size / 4 - 5) : 0;
}

#endif

// Walks whole instructions of w[0, n) by word count; stops at a word count
// of 0 or one that runs past n. f(words, wc, offset). Returns headers read.
template <class F>
uint64_t Walk(const uint32_t* w, uint32_t n, F&& f) {
  uint64_t h = 0;
  uint32_t p = 0;
  while (p < n) {
    const uint32_t wc = w[p] >> 16;
    ++h;
    if (wc == 0 || wc > n - p) break;
    f(w + p, wc, p);
    p += wc;
  }
  return h;
}

// Fast lookup table for core opcodes < 512:
// bit 0: IsDecl(op, false), bit 1: IsDecl(op, true), bits 2..3: result_pos (0/1/2).
struct DeclOpcodeTable {
  static constexpr uint16_t kFastMax = 512;
  uint8_t info[kFastMax]{};
  DeclOpcodeTable() {
    const uint16_t n = arixv::NumCoreInstructions();
    for (uint16_t i = 0; i < n; ++i) {
      const arixv::InstructionDesc& d = arixv::GetCoreInstruction(i);
      if (d.opcode >= kFastMax) continue;
      uint8_t v = 0;
      const bool decl =
          d.section ==
              static_cast<uint8_t>(arixv::Section::kTypesConstantsVars) ||
          d.section == static_cast<uint8_t>(arixv::Section::kExtInstImports);
      if (decl) {
        v |= 1u;
        if (d.opcode != kOpVariable) v |= 2u;
      }
      if (d.has_result) {
        v |= static_cast<uint8_t>((d.has_result_type ? 2u : 1u) << 2);
      }
      if (d.opcode == kOpFunction) v |= 0x80u;
      info[d.opcode] = v;
    }
  }
};

const DeclOpcodeTable& GetDeclOpcodeTable() {
  static const DeclOpcodeTable tbl;
  return tbl;
}

ARIXV_NOINLINE uint8_t SlowDeclInfo(uint16_t opcode) {
  const arixv::InstructionDesc* d = arixv::FindInstruction(opcode);
  if (!d) return 0;
  uint8_t v = 0;
  const bool decl =
      d->section ==
          static_cast<uint8_t>(arixv::Section::kTypesConstantsVars) ||
      d->section == static_cast<uint8_t>(arixv::Section::kExtInstImports);
  if (decl) {
    v |= 1u;
    if (opcode != kOpVariable) v |= 2u;
  }
  if (d->has_result) {
    v |= static_cast<uint8_t>((d->has_result_type ? 2u : 1u) << 2);
  }
  return v;
}

uint8_t FastDeclInfo(uint16_t opcode) {
  const auto& tbl = GetDeclOpcodeTable();
  if (opcode < DeclOpcodeTable::kFastMax) return tbl.info[opcode];
  return SlowDeclInfo(opcode);
}

bool IsDecl(uint16_t opcode, bool types_only) {
  return (FastDeclInfo(opcode) & (types_only ? 2u : 1u)) != 0;
}

// Copies instruction words and remaps the base ID positions among them.
void AddRemapped(const BaseView& b, uint32_t off, const uint32_t* w,
                 uint32_t n, uint32_t before, ContextSink& out,
                 std::vector<uint32_t>* tmp) {
  tmp->assign(w, w + n);
  if (b.map) {
    const uint32_t* lo = std::lower_bound(b.ids, b.ids + b.num_ids, off);
    for (const uint32_t* p = lo; p < b.ids + b.num_ids && *p < off + n; ++p) {
      uint32_t& v = (*tmp)[*p - off];
      if (v < b.map_size) v = b.map[v];
    }
  }
  out.Add(before, tmp->data(), n);
}

// ---- Policies ------------------------------------------------------------------
class NullPolicy : public ContextPolicy {
 public:
  std::string Name() const override { return "null"; }
  void Context(const MemberView&, ContextSink&) override {}
};

// Collects, for each literal span, the whole instructions of the available
// copy spans since the previous literal span (walked from each span start).
template <class Pick>
void ForEachLiteralWithPrecedingCopies(const MemberView& m, ContextSink& out,
                                       Pick&& pick) {
  struct Inst {
    const uint32_t* w;
    uint32_t n;
  };
  std::vector<Inst> insts;
  for (uint32_t s = 0; s < m.num_spans; ++s) {
    const SpanView& sp = m.spans[s];
    if (sp.copy) {
      if (!sp.available) continue;
      out.Walked(Walk(sp.words, sp.len, [&](const uint32_t* w, uint32_t n,
                                            uint32_t) {
        insts.push_back({w, n});
      }));
      continue;
    }
    const size_t first = pick(insts.size());
    for (size_t i = first; i < insts.size(); ++i) {
      out.Add(s, insts[i].w, insts[i].n);
    }
    insts.clear();
  }
}

class CopiedAllPolicy : public ContextPolicy {
 public:
  std::string Name() const override { return "copied-all"; }
  void Context(const MemberView& m, ContextSink& out) override {
    ForEachLiteralWithPrecedingCopies(m, out, [](size_t) { return size_t{0}; });
  }
};

class WindowPolicy : public ContextPolicy {
 public:
  explicit WindowPolicy(uint32_t k) : k_(k) {}
  std::string Name() const override { return "window" + std::to_string(k_); }
  void Context(const MemberView& m, ContextSink& out) override {
    ForEachLiteralWithPrecedingCopies(
        m, out, [&](size_t n) { return n > k_ ? n - k_ : size_t{0}; });
  }

 private:
  uint32_t k_;
};

// The member's copied global section, from body word 0 to the first
// OpFunction. After a literal or unavailable span the walk resumes at the
// next copy span's start (assumed to be an instruction boundary; a wrong
// guess only injects a poor context, identically in encoder and decoder).
class DeclPolicy : public ContextPolicy {
 public:
  DeclPolicy(bool types_only, bool dedup)
      : types_only_(types_only), dedup_(dedup) {
    if (dedup_) {
      last_tag_.assign(1024, 0);
      last_hash_.resize(1024);
    }
  }
  std::string Name() const override {
    return std::string(types_only_ ? "decl-types" : "decl") +
           (dedup_ ? "-dedup" : "");
  }
  void BeginBlock(uint32_t) override {
    last_hi_.clear();
    if (++gen_ == 0) {
      std::fill(last_tag_.begin(), last_tag_.end(), 0u);
      gen_ = 1;
    }
  }
  void Context(const MemberView& m, ContextSink& out) override {
    uint32_t first_literal = kNone;
    for (uint32_t s = 0; s < m.num_spans && first_literal == kNone; ++s) {
      if (!m.spans[s].copy) first_literal = s;
    }
    if (first_literal == kNone) return;
    const uint8_t* const decl_tbl = GetDeclOpcodeTable().info;
    const uint8_t decl_mask = types_only_ ? 2u : 1u;
    const uint8_t check_mask = static_cast<uint8_t>(decl_mask | 0x80u);
    uint32_t next = 0;  // next instruction start (body word)
    bool synced = true;
    for (uint32_t s = 0; s < m.num_spans; ++s) {
      const SpanView& sp = m.spans[s];
      if (!sp.copy || !sp.available) {
        synced = false;
        continue;
      }
      if (!synced || next < sp.at) next = sp.at;
      synced = true;
      // A header can skip over one or more adjacent spans. Keep that
      // distance as a word offset, never a pointer outside this copy.
      const uint32_t end = sp.at + sp.len;
      while (next < end) {
        const uint32_t* p = sp.words + (next - sp.at);
        const uint32_t w0 = *p;
        const uint32_t wc = w0 >> 16;
#ifndef ARIXV_JOINT_BENCH
        out.Walked(1);
#endif
        if (wc == 0) return;
        const uint16_t op = static_cast<uint16_t>(w0 & 0xffffu);
        const uint8_t info =
            op < DeclOpcodeTable::kFastMax ? decl_tbl[op] : SlowDeclInfo(op);
        if ((info & check_mask) != 0) {
          if (op == kOpFunction) return;
          if (wc <= end - next &&
              Fresh(p, wc, info >> 2)) {
            out.Add(first_literal, p, wc);
          }
        }
        next += wc;
      }
    }
  }

 private:
  static constexpr uint32_t kFastIdCap = 65536u;
  // dedup: skip a declaration whose words equal the last one this policy
  // injected for the same result ID in this block (the model has seen it;
  // the residual may have redefined the ID since, which only costs ratio).
  ARIXV_FORCE_INLINE bool Fresh(const uint32_t* w, uint32_t wc, uint32_t rp) {
    if (!dedup_) return true;
    if (rp == 0 || rp >= wc) return true;
    uint64_t h = 0xcbf29ce484222325ull;
    if (wc == 4) {
      h = (h ^ w[0]) * 0x100000001b3ull;
      h = (h ^ w[1]) * 0x100000001b3ull;
      h = (h ^ w[2]) * 0x100000001b3ull;
      h = (h ^ w[3]) * 0x100000001b3ull;
    } else if (wc == 3) {
      h = (h ^ w[0]) * 0x100000001b3ull;
      h = (h ^ w[1]) * 0x100000001b3ull;
      h = (h ^ w[2]) * 0x100000001b3ull;
    } else {
      for (uint32_t i = 0; i < wc; ++i) h = (h ^ w[i]) * 0x100000001b3ull;
    }
    const uint32_t id = w[rp];
    if (id < kFastIdCap) {
      if (id >= last_tag_.size()) {
        GrowFast(id);
      }
      if (last_tag_[id] == gen_ && last_hash_[id] == h) return false;
      last_tag_[id] = gen_;
      last_hash_[id] = h;
      return true;
    }
    return FreshHi(id, h);
  }
  ARIXV_NOINLINE void GrowFast(uint32_t id) {
    size_t n = std::max<size_t>(256, last_tag_.size());
    while (n <= id) n *= 2;
    if (n > kFastIdCap) n = kFastIdCap;
    last_tag_.resize(n, 0);
    last_hash_.resize(n);
  }
  ARIXV_NOINLINE bool FreshHi(uint32_t id, uint64_t h) {
    auto it = last_hi_.find(id);
    if (it != last_hi_.end() && it->second == h) return false;
    last_hi_[id] = h;
    return true;
  }
  bool types_only_, dedup_;
  uint32_t gen_ = 1;
  std::vector<uint32_t> last_tag_;
  std::vector<uint64_t> last_hash_;
  std::unordered_map<uint32_t, uint64_t> last_hi_;
};

class BaseDeclPolicy : public ContextPolicy {
 public:
  std::string Name() const override { return "base-decl"; }
  void BeginBlock(uint32_t) override { cache_.clear(); }
  void Context(const MemberView& m, ContextSink& out) override {
    uint32_t first_literal = kNone;
    for (uint32_t s = 0; s < m.num_spans && first_literal == kNone; ++s) {
      if (!m.spans[s].copy) first_literal = s;
    }
    if (first_literal == kNone || m.num_bases == 0) return;
    const BaseView& b = m.bases[0];
    if (!b.available) return;
    auto it = cache_.find(b.key);
    if (it == cache_.end()) {
      // Decoders would cache this per base: walked once per block.
      std::vector<uint32_t> offs;
      bool done = false;
      out.Walked(Walk(b.body, b.body_words,
                      [&](const uint32_t* w, uint32_t, uint32_t off) {
                        if (done) return;
                        const uint16_t op = static_cast<uint16_t>(w[0] & 0xffffu);
                        if (op == kOpFunction) {
                          done = true;
                          return;
                        }
                        if (IsDecl(op, false)) offs.push_back(off);
                      }));
      it = cache_.emplace(b.key, std::move(offs)).first;
    }
    for (uint32_t off : it->second) {
      AddRemapped(b, off, b.body + off, b.body[off] >> 16, first_literal, out,
                  &tmp_);
    }
  }

 private:
  std::unordered_map<uint32_t, std::vector<uint32_t>> cache_;
  std::vector<uint32_t> tmp_;
};

// The base words literal span s replaces: between the neighbouring copy
// spans of one slot, else as many words as the literal after the previous
// copy, else (first span) up to the next copy's source. At most 4x the
// literal length + 64 words. False if there is none or the base is
// unavailable.
bool GapFor(const MemberView& m, uint32_t s, uint32_t* slot, uint32_t* gs,
            uint32_t* ge) {
  const SpanView& sp = m.spans[s];
  const SpanView* prev = s > 0 && m.spans[s - 1].copy ? &m.spans[s - 1] : nullptr;
  const SpanView* next =
      s + 1 < m.num_spans && m.spans[s + 1].copy ? &m.spans[s + 1] : nullptr;
  if (prev && next && prev->slot == next->slot &&
      next->src > prev->src + prev->len) {
    *slot = prev->slot;
    *gs = prev->src + prev->len;
    *ge = next->src;
  } else if (prev) {
    *slot = prev->slot;
    *gs = prev->src + prev->len;
    *ge = *gs + sp.len;
  } else if (next && s == 0) {
    *slot = next->slot;
    *gs = 0;
    *ge = next->src;
  } else {
    return false;
  }
  if (*slot >= m.num_bases) return false;
  const BaseView& b = m.bases[*slot];
  if (!b.available || *gs >= b.body_words) return false;
  *ge = std::min({*ge, *gs + 4 * sp.len + 64, b.body_words});
  return *ge > *gs;
}

class BaseGapPolicy : public ContextPolicy {
 public:
  std::string Name() const override { return "base-gap"; }
  void Context(const MemberView& m, ContextSink& out) override {
    for (uint32_t s = 0; s < m.num_spans; ++s) {
      uint32_t slot, gs, ge;
      if (m.spans[s].copy || !GapFor(m, s, &slot, &gs, &ge)) continue;
      const BaseView& b = m.bases[slot];
      out.Walked(Walk(b.body + gs, ge - gs,
                      [&](const uint32_t* w, uint32_t n, uint32_t off) {
                        AddRemapped(b, gs + off, w, n, s, out, &tmp_);
                      }));
    }
  }

 private:
  std::vector<uint32_t> tmp_;
};

// Instruction starts and result-ID definitions of a base, walked once per
// block and base (a decoder would cache them with the base's ID positions).
struct BaseIndex {
  std::vector<uint32_t> starts;
  std::unordered_map<uint32_t, uint32_t> defs;  // result ID -> first def
  uint32_t walked_pos = 0;
  bool done = false;
};

// Windows only need instruction boundaries. Gap prediction only needs
// definitions. Keep each cache homogeneous across all its base lookups.
template <bool Definitions>
class BaseIndexCache {
 public:
  void Clear() {
    map_.clear();
    last_key_ = kNone;
    last_val_ = nullptr;
  }
  const BaseIndex& Get(const BaseView& b, ContextSink& out) {
    if (b.key == last_key_ && last_val_ != nullptr) return *last_val_;
    auto it = map_.find(b.key);
    if (it != map_.end()) {
      last_key_ = b.key;
      last_val_ = &it->second;
      return it->second;
    }
    BaseIndex& x = map_[b.key];
    if constexpr (!Definitions) {
      x.starts.reserve(b.body_words / 4 + 16);
    }
    out.Walked(Walk(b.body, b.body_words,
                    [&](const uint32_t* w, uint32_t n, uint32_t off) {
                      if constexpr (!Definitions) {
                        x.starts.push_back(off);
                        return;
                      }
                      const arixv::InstructionDesc* d =
                          arixv::FindInstruction(w[0] & 0xffffu);
                      if (!d || !d->has_result) return;
                      const uint32_t rp = d->has_result_type ? 2 : 1;
                      if (rp < n) x.defs.emplace(w[rp], off);
                    }));
    x.done = true;
    last_key_ = b.key;
    last_val_ = &x;
    return x;
  }
#ifdef ARIXV_JOINT_BENCH
  const BaseIndex& GetUntil(const BaseView& b, uint32_t limit) {
    static_assert(!Definitions, "GetUntil is only for instruction starts");
    BaseIndex* xp = nullptr;
    if (b.key == last_key_ && last_val_ != nullptr) {
      xp = last_val_;
    } else {
      auto r = map_.try_emplace(b.key);
      xp = &r.first->second;
      if (r.second) {
        xp->starts.reserve(std::min<uint32_t>(b.body_words, limit) / 4 + 16);
      }
      last_key_ = b.key;
      last_val_ = xp;
    }
    BaseIndex& x = *xp;
    if (!x.done && x.walked_pos < limit) {
      const uint32_t* const w = b.body;
      const uint32_t n = b.body_words;
      const uint32_t stop = limit < n ? limit : n;
      uint32_t p = x.walked_pos;
      while (p < stop) {
        const uint32_t wc = w[p] >> 16;
        if (wc - 1u >= n - p) {
          x.done = true;
          break;
        }
        x.starts.push_back(p);
        p += wc;
      }
      x.walked_pos = p;
      if (p >= n) x.done = true;
    }
    return x;
  }
#endif

 private:
  std::unordered_map<uint32_t, BaseIndex> map_;
  uint32_t last_key_ = kNone;
  BaseIndex* last_val_ = nullptr;
};

// The last k instructions of the copy span right before each literal span,
// located through the cached instruction starts of its base (no walk of
// the member) and read from the member's copied words.
class BaseWindowPolicy : public ContextPolicy {
 public:
  explicit BaseWindowPolicy(uint32_t k) : k_(k) {}
  std::string Name() const override { return "bwindow" + std::to_string(k_); }
  void BeginBlock(uint32_t) override { cache_.Clear(); }
  void Context(const MemberView& m, ContextSink& out) override {
    for (uint32_t s = 1; s < m.num_spans; ++s) {
      const SpanView& p = m.spans[s - 1];
      if (m.spans[s].copy || !p.copy || !p.available) continue;
      const BaseView& b = m.bases[p.slot];
      if (!b.available) continue;
      const uint32_t end = p.src + p.len;
      const uint32_t* sbeg = nullptr;
      const uint32_t* send = nullptr;
#ifdef ARIXV_JOINT_BENCH
      if (b.inst_starts != nullptr) {
        sbeg = b.inst_starts;
        send = b.inst_starts + b.num_inst_starts;
      } else {
        const BaseIndex& x = cache_.GetUntil(b, end);
        sbeg = x.starts.data();
        send = sbeg + x.starts.size();
      }
#else
      const BaseIndex& x = cache_.Get(b, out);
      sbeg = x.starts.data();
      send = sbeg + x.starts.size();
#endif
      const uint32_t* it = std::lower_bound(sbeg, send, end);
      if (k_ <= 16) {
        uint32_t picked_buf[16];
        uint32_t npicked = 0;
        while (it != sbeg && npicked < k_) {
          --it;
          if (*it < p.src) break;
          const uint32_t rel = *it - p.src;
          const uint32_t wc = p.words[rel] >> 16;
          if (wc == 0 || wc > p.len - rel) continue;
          picked_buf[npicked++] = rel;
        }
        while (npicked > 0) {
          const uint32_t rel = picked_buf[--npicked];
          out.Add(s, p.words + rel, p.words[rel] >> 16);
        }
      } else {
        picked_.clear();
        while (it != sbeg && picked_.size() < k_) {
          --it;
          if (*it < p.src) break;
          const uint32_t rel = *it - p.src;
          const uint32_t wc = p.words[rel] >> 16;
          if (wc == 0 || wc > p.len - rel) continue;
          picked_.push_back(rel);
        }
        for (auto r = picked_.rbegin(); r != picked_.rend(); ++r) {
          out.Add(s, p.words + *r, p.words[*r] >> 16);
        }
      }
    }
  }

 private:
  uint32_t k_;
  BaseIndexCache<false> cache_;
  std::vector<uint32_t> picked_;
};

// For each literal span, the base definitions of the IDs its base gap
// references (remapped), once per member: a causal stand-in for the
// definitions the literal itself will reference.
class GapDefsPolicy : public ContextPolicy {
 public:
  std::string Name() const override { return "gap-defs"; }
  void BeginBlock(uint32_t) override { cache_.Clear(); }
  void Context(const MemberView& m, ContextSink& out) override {
    done_.clear();
    for (uint32_t s = 0; s < m.num_spans; ++s) {
      uint32_t slot, gs, ge;
      if (m.spans[s].copy || !GapFor(m, s, &slot, &gs, &ge)) continue;
      const BaseView& b = m.bases[slot];
      const BaseIndex& x = cache_.Get(b, out);
      const uint32_t* lo = std::lower_bound(b.ids, b.ids + b.num_ids, gs);
      for (const uint32_t* q = lo; q < b.ids + b.num_ids && *q < ge; ++q) {
        const auto d = x.defs.find(b.body[*q]);
        if (d == x.defs.end() || (d->second >= gs && d->second < ge)) continue;
        if (!done_.insert((uint64_t{slot} << 32) | d->second).second) continue;
        AddRemapped(b, d->second, b.body + d->second, b.body[d->second] >> 16,
                    s, out, &tmp_);
      }
    }
  }

 private:
  BaseIndexCache<true> cache_;
  std::unordered_set<uint64_t> done_;
  std::vector<uint32_t> tmp_;
};

class ComboPolicy : public ContextPolicy {
 public:
  explicit ComboPolicy(std::vector<std::unique_ptr<ContextPolicy>> parts)
      : parts_(std::move(parts)) {}
  std::string Name() const override {
    std::string n;
    for (const auto& p : parts_) n += (n.empty() ? "" : "+") + p->Name();
    return n;
  }
  void BeginBlock(uint32_t b) override {
    for (auto& p : parts_) p->BeginBlock(b);
  }
  void Context(const MemberView& m, ContextSink& out) override {
    for (auto& p : parts_) p->Context(m, out);
  }

 private:
  std::vector<std::unique_ptr<ContextPolicy>> parts_;
};

#ifndef ARIXV_JOINT_BENCH
// ---- Engine --------------------------------------------------------------------
// The synthetic residual module exactly as the pack's (§6.1, ComputeOracle).
std::vector<uint32_t> ResidualHeader(const Trace& t, uint32_t b) {
  std::vector<uint32_t> h = {arixv::pack::bulk::kSpirvMagic, 0, 0,
                             t.blocks[b].residual_bound, 0};
  const Block& blk = t.blocks[b];
  for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members;
       ++mi) {
    const Member& m = t.members[mi];
    if (m.kind == Kind::kDelta && m.literal_words) {
      const uint32_t* w =
          reinterpret_cast<const uint32_t*>(t.modules[m.module].data());
      h[1] = w[1];
      h[2] = w[2];
      break;
    }
  }
  return h;
}

bool Costs(const std::vector<uint32_t>& mod, std::vector<double>* cum) {
  std::vector<uint8_t> payload;
  return ::arixv::research::EncodeModuleInstCosts(
      reinterpret_cast<const uint8_t*>(mod.data()), mod.size() * 4, payload,
      *cum);
}

uint32_t GammaBits(uint64_t x) {
  uint32_t l = 0;
  while ((x >> (l + 1)) != 0) ++l;
  return 2 * l + 1;
}
uint32_t VarintBytes(uint64_t x) {
  uint32_t n = 1;
  while (x >= 0x80) {
    x >>= 7;
    ++n;
  }
  return n;
}

struct BlockInject {
  std::vector<uint32_t> starts;  // residual instruction starts (walk)
  uint32_t tail = 0;             // first word not walked
  std::vector<std::vector<uint32_t>> before;  // per start: context words
  std::vector<uint32_t> before_insts;          // per start: context count
};

class Sink : public ContextSink {
 public:
  // Literal span index -> residual word offset (kNone if not literal), and
  // the member's residual range.
  std::vector<uint32_t> res_off;
  uint32_t res_end = 0;
  BlockInject* bi = nullptr;
  uint64_t walked = 0, dropped = 0, rejected = 0;
  void Add(uint32_t before_span, const uint32_t* words, uint32_t n) override {
    if (before_span >= res_off.size() || res_off[before_span] == kNone ||
        n == 0 || (words[0] >> 16) != n) {
      ++rejected;
      return;
    }
    const auto it = std::lower_bound(bi->starts.begin(), bi->starts.end(),
                                     res_off[before_span]);
    if (it == bi->starts.end() || *it >= res_end) {
      ++dropped;
      return;
    }
    const size_t i = static_cast<size_t>(it - bi->starts.begin());
    bi->before[i].insert(bi->before[i].end(), words, words + n);
    ++bi->before_insts[i];
  }
  void Walked(uint64_t h) override { walked += h; }
};

#endif
}  // namespace

const char* OrderName(Order o) {
  return o == Order::kUpfront ? "upfront" : "member";
}

std::unique_ptr<ContextPolicy> MakeNullPolicy() {
  return std::make_unique<NullPolicy>();
}
std::unique_ptr<ContextPolicy> MakeCopiedAllPolicy() {
  return std::make_unique<CopiedAllPolicy>();
}
std::unique_ptr<ContextPolicy> MakeWindowPolicy(uint32_t k) {
  return std::make_unique<WindowPolicy>(k);
}
std::unique_ptr<ContextPolicy> MakeDeclPolicy(bool types_only, bool dedup) {
  return std::make_unique<DeclPolicy>(types_only, dedup);
}
std::unique_ptr<ContextPolicy> MakeBaseDeclPolicy() {
  return std::make_unique<BaseDeclPolicy>();
}
std::unique_ptr<ContextPolicy> MakeBaseGapPolicy() {
  return std::make_unique<BaseGapPolicy>();
}
std::unique_ptr<ContextPolicy> MakeBaseWindowPolicy(uint32_t k) {
  return std::make_unique<BaseWindowPolicy>(k);
}
std::unique_ptr<ContextPolicy> MakeGapDefsPolicy() {
  return std::make_unique<GapDefsPolicy>();
}
std::unique_ptr<ContextPolicy> MakeComboPolicy(
    std::vector<std::unique_ptr<ContextPolicy>> parts) {
  return std::make_unique<ComboPolicy>(std::move(parts));
}

std::unique_ptr<ContextPolicy> MakePolicy(const std::string& name) {
  if (name.find('+') != std::string::npos) {
    std::vector<std::unique_ptr<ContextPolicy>> parts;
    size_t a = 0;
    while (a <= name.size()) {
      size_t e = name.find('+', a);
      if (e == std::string::npos) e = name.size();
      auto p = MakePolicy(name.substr(a, e - a));
      if (!p) return nullptr;
      parts.push_back(std::move(p));
      a = e + 1;
    }
    return MakeComboPolicy(std::move(parts));
  }
  if (name == "null") return MakeNullPolicy();
  if (name == "copied-all") return MakeCopiedAllPolicy();
  if (name == "decl") return MakeDeclPolicy(false, false);
  if (name == "decl-types") return MakeDeclPolicy(true, false);
  if (name == "decl-dedup") return MakeDeclPolicy(false, true);
  if (name == "decl-types-dedup") return MakeDeclPolicy(true, true);
  if (name == "base-decl") return MakeBaseDeclPolicy();
  if (name == "base-gap") return MakeBaseGapPolicy();
  if (name == "gap-defs") return MakeGapDefsPolicy();
  if (name.rfind("bwindow", 0) == 0 && name.size() > 7) {
    const unsigned long k = std::strtoul(name.c_str() + 7, nullptr, 10);
    if (k >= 1 && k <= 1024) return MakeBaseWindowPolicy(static_cast<uint32_t>(k));
  }
  if (name.rfind("window", 0) == 0 && name.size() > 6) {
    const unsigned long k = std::strtoul(name.c_str() + 6, nullptr, 10);
    if (k >= 1 && k <= 1024) return MakeWindowPolicy(static_cast<uint32_t>(k));
  }
  return nullptr;
}

#ifndef ARIXV_JOINT_BENCH
std::vector<std::string> DefaultPolicyNames() {
  return {"null",
          // References: every copied instruction, and local windows found
          // by walking every copy span.
          "copied-all", "window4", "window16",
          // Sparse: declarations, base gaps, base-indexed windows, the
          // definitions a base gap references, and combinations.
          "decl", "decl-types", "decl-dedup", "decl-types-dedup", "base-decl",
          "base-gap", "gap-defs", "bwindow1", "bwindow4", "bwindow8",
          "bwindow16", "decl+bwindow1", "decl+bwindow4", "decl+bwindow8",
          "decl+bwindow16", "decl-types+bwindow4", "decl-types+bwindow16",
          "decl-dedup+bwindow4", "decl-dedup+bwindow8", "decl-dedup+bwindow16",
          "decl-types-dedup+bwindow8", "decl+gap-defs", "bwindow4+gap-defs",
          "decl+bwindow4+gap-defs", "base-gap+gap-defs"};
}

bool ScoreResidualContext(const Trace& t, ContextPolicy& p,
                          const ScoreOptions& opts, ContextScore* out,
                          std::string* err) {
  *out = ContextScore{};
  out->policy = p.Name();
  out->order = opts.order;
  out->pack_bytes = t.pack.size();
  const Oracle& o = t.oracle;
  if (!o.have_inst_costs || o.residual_inst_bits.size() != t.blocks.size()) {
    *err = "needs oracle per-instruction costs (--oracle=inst)";
    return false;
  }
  bool matches = true, reproduced = true;
  std::vector<SpanView> spans;
  std::vector<BaseView> bases;
  std::vector<std::vector<uint32_t>> maps;
  std::vector<double> base_cum, cum;
  for (uint32_t b = 0; b < t.blocks.size(); ++b) {
    const Block& blk = t.blocks[b];
    // ARX2 members are decoded instruction by instruction too.
    for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members;
         ++mi) {
      if (t.members[mi].kind == Kind::kArx2) {
        out->arx2_insts += t.members[mi].inst_begin.size();
      }
    }
    if (blk.stored || blk.residual_words == 0) continue;
    const std::vector<uint32_t>& res = t.residuals[b];
    BlockInject bi;
    {
      uint32_t pos = 0;
      Walk(res.data(), static_cast<uint32_t>(res.size()),
           [&](const uint32_t*, uint32_t n, uint32_t off) {
             bi.starts.push_back(off);
             pos = off + n;
           });
      bi.tail = pos;
    }
    bi.before.assign(bi.starts.size(), {});
    bi.before_insts.assign(bi.starts.size(), 0);
    const std::vector<uint32_t> header = ResidualHeader(t, b);

    // Policy calls, member by member in coding order.
    p.BeginBlock(b);
    Sink sink;
    sink.bi = &bi;
    for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members;
         ++mi) {
      const Member& m = t.members[mi];
      if (m.kind != Kind::kDelta || m.literal_words == 0) continue;
      const uint32_t* body = BodyOf(t, mi);
      MemberView v;
      v.block = b;
      v.member = mi;
      v.order = opts.order;
      std::memcpy(v.header,
                  reinterpret_cast<const uint32_t*>(t.modules[m.module].data()),
                  sizeof v.header);
      v.body_words = BodyWords(m);
      bases.assign(m.num_bases, BaseView{});
      maps.assign(m.num_bases, {});
      for (uint32_t s = 0; s < m.num_bases; ++s) {
        const Base& bs = t.bases[m.first_base + s];
        const Member& bm = t.members[bs.member];
        BaseView& bv = bases[s];
        bv.key = bs.member;
        bv.shared = bs.shared;
        bv.available = opts.order == Order::kMember || bs.shared;
        bv.body_words = BodyWords(bm);
        if (bs.remap) {
          detail::BuildRemapTable(t, m.first_base + s, &maps[s]);
          bv.map = maps[s].data();
          bv.map_size = static_cast<uint32_t>(maps[s].size());
        }
        if (bv.available) {
          bv.body = BodyOf(t, bs.member);
          bv.ids = bm.ids.data();
          bv.num_ids = static_cast<uint32_t>(bm.ids.size());
        }
      }
      spans.assign(m.num_spans, SpanView{});
      sink.res_off.assign(m.num_spans, kNone);
      sink.res_end = 0;
      for (uint32_t s = 0; s < m.num_spans; ++s) {
        const Span& sp = t.spans[m.first_span + s];
        SpanView& sv = spans[s];
        sv.copy = sp.copy;
        sv.at = sp.at;
        sv.len = sp.len;
        if (sp.copy) {
          sv.slot = sp.slot;
          sv.src = sp.src;
          sv.available = bases[sp.slot].available;
          if (sv.available) sv.words = body + sp.at;
        } else {
          sink.res_off[s] = sp.res_off;
          sink.res_end = std::max(sink.res_end, sp.res_off + sp.len);
          if (opts.leak_literals_for_test) sv.words = body + sp.at;
        }
      }
      // Copied instructions of this member (for the processing ratio).
      for (uint32_t s = 0; s < m.num_spans; ++s) {
        const Span& sp = t.spans[m.first_span + s];
        if (!sp.copy) continue;
        const auto lo = std::lower_bound(m.inst_begin.begin(),
                                         m.inst_begin.end(), sp.at);
        const auto hi = std::lower_bound(lo, m.inst_begin.end(), sp.at + sp.len);
        out->copied_insts += static_cast<uint64_t>(hi - lo);
      }
      v.num_spans = spans.size();
      v.spans = spans.data();
      v.num_bases = bases.size();
      v.bases = bases.data();
      p.Context(v, sink);
    }

    // Baseline and replay modules.
    std::vector<uint32_t> base_mod = header;
    base_mod.insert(base_mod.end(), res.begin(), res.end());
    std::vector<uint32_t> mod = header;
    std::vector<uint8_t> is_ctx;
    uint64_t inj_insts = 0, inj_words = 0;
    for (size_t i = 0; i < bi.starts.size(); ++i) {
      mod.insert(mod.end(), bi.before[i].begin(), bi.before[i].end());
      is_ctx.insert(is_ctx.end(), bi.before_insts[i], 1);
      inj_insts += bi.before_insts[i];
      inj_words += bi.before[i].size();
      const uint32_t s0 = bi.starts[i];
      const uint32_t n = res[s0] >> 16;
      mod.insert(mod.end(), res.begin() + s0, res.begin() + s0 + n);
      is_ctx.push_back(0);
    }
    mod.insert(mod.end(), res.begin() + bi.tail, res.end());
    if (!Costs(base_mod, &base_cum) || !Costs(mod, &cum)) {
      *err = "EncodeModuleInstCosts needs ARIXV_STATS set";
      return false;
    }
    BlockScore bs;
    bs.block = b;
    bs.residual_insts = static_cast<uint32_t>(bi.starts.size());
    bs.residual_bytes = blk.residual_bytes;
    bs.baseline_bits = base_cum.back() - base_cum.front();
    const std::vector<double>& ob = o.residual_inst_bits[b];
    if (ob.size() != base_cum.size() ||
        std::fabs((ob.back() - ob.front()) - bs.baseline_bits) >
            std::max(Tol(ob), Tol(base_cum))) {
      matches = false;
    }
    // The model must frame the instructions as the walk does: the baseline
    // has one cost entry per walked instruction (+ an opaque tail if any),
    // and the replay exactly the injected ones more.
    const size_t base_n = base_cum.size() - 2;
    const bool framed = base_n >= bi.starts.size() &&
                        cum.size() == base_cum.size() + inj_insts;
    if (!framed) {
      ++out->parse_mismatches;
      bs.replay_bits = bs.baseline_bits;
    } else {
      double ctx = 0;
      for (size_t k = 0; k < is_ctx.size(); ++k) {
        if (is_ctx[k]) ctx += cum[k + 2] - cum[k + 1];
      }
      bs.replay_bits = (cum.back() - cum.front()) - ctx;
      bs.injected_insts = inj_insts;
      bs.injected_words = inj_words;
    }
    bs.walked = sink.walked;
    bs.dropped = sink.dropped;
    bs.rejected = sink.rejected;
    const double tol = std::max(Tol(cum), Tol(base_cum));
    if (inj_insts != 0 || std::fabs(bs.replay_bits - bs.baseline_bits) > tol) {
      reproduced = false;
    }
    ++out->blocks;
    out->residual_insts += bs.residual_insts;
    out->arx2_insts += bs.residual_insts;
    out->injected_insts += bs.injected_insts;
    out->injected_words += bs.injected_words;
    out->walked += bs.walked;
    out->dropped += bs.dropped;
    out->rejected += bs.rejected;
    out->baseline_bits += bs.baseline_bits;
    out->replay_bits += bs.replay_bits;
    if (bs.replay_bits < bs.baseline_bits - tol) ++out->blocks_better;
    if (bs.replay_bits > bs.baseline_bits + tol) ++out->blocks_worse;

    // Encoder choice per block and its framing.
    const double save_bits = bs.baseline_bits - bs.replay_bits;
    double gamma = 0;
    int64_t varint = 0;
    if (opts.as_format_option) {
      const int64_t new_len = static_cast<int64_t>(blk.residual_bytes) -
                              static_cast<int64_t>(std::llround(save_bits / 8));
      gamma = static_cast<double>(GammaBits(static_cast<uint64_t>(
                  std::max<int64_t>(new_len, 1)))) -
              GammaBits(blk.residual_bytes);
    }
    const bool use = save_bits - gamma > tol;
    if (opts.as_format_option) {
      const double extra_bits = 1 + (use ? gamma : 0);  // mode bit + γ
      const int64_t cmd_new = static_cast<int64_t>(blk.cmd_bytes) +
                              static_cast<int64_t>(std::ceil(extra_bits / 8));
      varint = static_cast<int64_t>(VarintBytes(
                   static_cast<uint64_t>(std::max<int64_t>(cmd_new, 0)))) -
               VarintBytes(blk.cmd_bytes);
      out->mode_signal_bits += 1;
      out->varint_bytes += varint;
    }
    if (use) {
      ++out->blocks_chosen;
      out->chosen_saving_bytes += save_bits / 8;
      out->gamma_bits += gamma;
    }
    bs.gamma_bits = use ? gamma : 0;
    bs.varint_bytes = varint;
    out->per_block.push_back(bs);
  }
  out->baseline_matches_trace = matches;
  out->baseline_reproduced = reproduced;
  out->coding_saving_bytes = (out->baseline_bits - out->replay_bits) / 8;
  if (opts.as_format_option && out->blocks > 0) out->selector_bytes = 1;
  out->net_bytes = out->chosen_saving_bytes - out->mode_signal_bits / 8 -
                   out->gamma_bits / 8 - static_cast<double>(out->varint_bytes) -
                   out->selector_bytes;
  return true;
}

// ---- Oracles -------------------------------------------------------------------------
bool ScoreOracleDefs(const Trace& t, OracleScore* out, std::string* err) {
  *out = OracleScore{};
  out->name = "oracle-defs";
  if (!t.oracle.have_inst_costs) {
    *err = "needs oracle per-instruction costs (--oracle=inst)";
    return false;
  }
  std::vector<double> base_cum, cum;
  for (uint32_t b = 0; b < t.blocks.size(); ++b) {
    const Block& blk = t.blocks[b];
    if (blk.stored || blk.residual_words == 0) continue;
    const std::vector<uint32_t>& res = t.residuals[b];
    // Residual word -> (member, body word) through the literal spans.
    struct Lit {
      uint32_t res_off, len, member, at;
    };
    std::vector<Lit> lits;
    for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members;
         ++mi) {
      const Member& m = t.members[mi];
      if (m.kind != Kind::kDelta) continue;
      for (uint32_t s = m.first_span; s < m.first_span + m.num_spans; ++s) {
        const Span& sp = t.spans[s];
        if (!sp.copy) lits.push_back({sp.res_off, sp.len, mi, sp.at});
      }
    }
    std::sort(lits.begin(), lits.end(),
              [](const Lit& a, const Lit& c) { return a.res_off < c.res_off; });
    auto locate = [&](uint32_t w) -> const Lit* {
      auto it = std::upper_bound(
          lits.begin(), lits.end(), w,
          [](uint32_t x, const Lit& l) { return x < l.res_off; });
      if (it == lits.begin()) return nullptr;
      --it;
      return w < it->res_off + it->len ? &*it : nullptr;
    };
    // Per member: result ID -> defining instruction inside a copy span.
    uint32_t cur_member = kNone;
    std::unordered_map<uint32_t, uint32_t> defs;  // id -> body word
    std::unordered_set<uint32_t> injected;
    const uint32_t* body = nullptr;
    const Member* mem = nullptr;
    std::vector<uint32_t> mod = ResidualHeader(t, b);
    std::vector<uint8_t> is_ctx;
    std::vector<uint32_t> base_mod = mod;
    base_mod.insert(base_mod.end(), res.begin(), res.end());
    uint32_t pos = 0;
    uint64_t inj = 0;
    Walk(res.data(), static_cast<uint32_t>(res.size()),
         [&](const uint32_t* w, uint32_t n, uint32_t off) {
           pos = off + n;
           const Lit* l = locate(off);
           if (l && l->member != cur_member) {
             cur_member = l->member;
             mem = &t.members[cur_member];
             body = BodyOf(t, cur_member);
             defs.clear();
             injected.clear();
             for (uint32_t s = mem->first_span;
                  s < mem->first_span + mem->num_spans; ++s) {
               const Span& sp = t.spans[s];
               if (!sp.copy) continue;
               auto lo = std::lower_bound(mem->inst_begin.begin(),
                                          mem->inst_begin.end(), sp.at);
               for (; lo != mem->inst_begin.end() && *lo < sp.at + sp.len; ++lo) {
                 const uint32_t* iw = body + *lo;
                 const uint32_t wc = iw[0] >> 16;
                 if (wc == 0 || *lo + wc > sp.at + sp.len) continue;
                 const arixv::InstructionDesc* d =
                     arixv::FindInstruction(iw[0] & 0xffffu);
                 if (!d || !d->has_result) continue;
                 const uint32_t rp = d->has_result_type ? 2 : 1;
                 if (rp < wc) defs.emplace(iw[rp], *lo);
               }
             }
           }
           if (l) {
             // The instruction's ID operands: the member's ID positions.
             const uint32_t at = l->at + (off - l->res_off);
             auto lo = std::lower_bound(mem->ids.begin(), mem->ids.end(), at);
             for (; lo != mem->ids.end() && *lo < at + n; ++lo) {
               const uint32_t v = body[*lo];
               const auto d = defs.find(v);
               if (d == defs.end() || !injected.insert(v).second) continue;
               const uint32_t* dw = body + d->second;
               mod.insert(mod.end(), dw, dw + (dw[0] >> 16));
               is_ctx.push_back(1);
               ++inj;
             }
           }
           mod.insert(mod.end(), w, w + n);
           is_ctx.push_back(0);
         });
    mod.insert(mod.end(), res.begin() + pos, res.end());
    if (!Costs(base_mod, &base_cum) || !Costs(mod, &cum)) {
      *err = "EncodeModuleInstCosts needs ARIXV_STATS set";
      return false;
    }
    const double base = base_cum.back() - base_cum.front();
    out->baseline_bits += base;
    if (cum.size() != base_cum.size() + inj) {
      out->replay_bits += base;
      continue;
    }
    double ctx = 0;
    for (size_t k = 0; k < is_ctx.size(); ++k) {
      if (is_ctx[k]) ctx += cum[k + 2] - cum[k + 1];
    }
    out->replay_bits += (cum.back() - cum.front()) - ctx;
    out->injected_insts += inj;
  }
  return true;
}

bool ScoreOracleStandalone(const Trace& t, OracleScore* out, std::string* err) {
  *out = OracleScore{};
  out->name = "oracle-standalone";
  Report r;
  if (!RunExperiment(t, "residual-context", &r) || r.rows.empty()) {
    *err = "needs oracle per-instruction costs (--oracle=inst)";
    return false;
  }
  for (const ReportRow& row : r.rows) {
    if (row.name == "residual_instructions") out->baseline_bits = row.value * 8;
    if (row.name == "same_instructions_in_own_module") {
      out->replay_bits = row.value * 8;
    }
  }
  return true;
}

// ---- JSON ----------------------------------------------------------------------------
namespace {
std::string F(double v) {
  if (std::fabs(v) < 5e-4) v = 0;  // no "-0.000" from accumulator noise
  char b[64];
  std::snprintf(b, sizeof b, "%.3f", v);
  return b;
}
std::string U(uint64_t v) { return std::to_string(v); }
}  // namespace

std::string ScoreJson(const ContextScore& s) {
  std::string j = "{\"policy\":\"" + s.policy + "\",\"order\":\"" +
                  OrderName(s.order) + "\"";
  auto kv = [&](const char* k, const std::string& v) {
    j += ",\"";
    j += k;
    j += "\":" + v;
  };
  kv("pack_bytes", U(s.pack_bytes));
  kv("blocks", U(s.blocks));
  kv("residual_insts", U(s.residual_insts));
  kv("copied_insts", U(s.copied_insts));
  kv("arx2_insts", U(s.arx2_insts));
  kv("injected_insts", U(s.injected_insts));
  kv("injected_words", U(s.injected_words));
  kv("walked", U(s.walked));
  kv("dropped", U(s.dropped));
  kv("rejected", U(s.rejected));
  kv("parse_mismatches", U(s.parse_mismatches));
  kv("baseline_model_bytes", F(s.baseline_bits / 8));
  kv("replay_estimate_bytes", F(s.replay_bits / 8));
  kv("baseline_matches_trace", s.baseline_matches_trace ? "true" : "false");
  kv("baseline_reproduced", s.baseline_reproduced ? "true" : "false");
  kv("blocks_better", U(s.blocks_better));
  kv("blocks_worse", U(s.blocks_worse));
  kv("blocks_chosen", U(s.blocks_chosen));
  kv("coding_saving_bytes", F(s.coding_saving_bytes));
  kv("chosen_saving_bytes", F(s.chosen_saving_bytes));
  kv("mode_signal_bits", F(s.mode_signal_bits));
  kv("selector_bytes", F(s.selector_bytes));
  kv("gamma_bits", F(s.gamma_bits));
  kv("varint_bytes", std::to_string(s.varint_bytes));
  kv("net_bytes", F(s.net_bytes));
  return j + "}";
}

std::string OracleJson(const OracleScore& s) {
  return "{\"policy\":\"" + s.name + "\",\"order\":\"oracle\"" +
         ",\"baseline_model_bytes\":" + F(s.baseline_bits / 8) +
         ",\"replay_oracle_bytes\":" + F(s.replay_bits / 8) +
         ",\"coding_saving_bytes\":" + F((s.baseline_bits - s.replay_bits) / 8) +
         ",\"injected_insts\":" + U(s.injected_insts) + "}";
}

#endif
}  // namespace rctx
}  // namespace arixv_trace
