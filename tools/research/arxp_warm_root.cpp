// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: Complete round-tripping ARXW warm-root container encoder and
// parallel two-stage decoder built on top of frozen rich-local.
#include "arxp_warm_root.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>

#include "arixv/arixv.h"
#include "pack.h"
#include "pack_bulk.h"
#include "pack_features.h"
#include "range_coder.h"

namespace arixv_trace::warm_root {

namespace bulk = ::arixv::pack::bulk;
namespace ft = ::arixv::pack::features;
namespace pk = ::arixv::pack;
namespace rctx = ::arixv_trace::rctx;

namespace {

using Clock = std::chrono::steady_clock;
using Bytes = std::vector<uint8_t>;
using Words = std::vector<uint32_t>;

// Wire root_mode (1..7) -> RootCodecConfig.
wr::RootCodecConfig ConfigForWireMode(uint8_t wire_mode,
                                      const Policy* override_policy) {
  wr::RootCodecConfig c;
  switch (wire_mode) {
    case 1:
      c.mode = wr::RootCodecMode::kContCold;
      c.families = wr::kFamNone;
      break;
    case 2:
      c.mode = wr::RootCodecMode::kWarmStat;
      c.families = wr::kFamV1;
      break;
    case 3:
      c.mode = wr::RootCodecMode::kWarmStat;
      c.families = wr::kFamExtAll;
      break;
    case 4:
      c.mode = wr::RootCodecMode::kV1Fast;
      c.families = wr::kFamV1;
      break;
    case 5:
      c.mode = wr::RootCodecMode::kV1;
      c.families = wr::kFamV1;
      break;
    case 6:
      c.mode = wr::RootCodecMode::kV1;
      c.families = wr::kFamExtAll;
      break;
    case 7:
      c.mode = wr::RootCodecMode::kV1Fast;
      c.families = wr::kFamExtAll;
      break;
    default:
      c.mode = wr::RootCodecMode::kIndependent;
      c.families = wr::kFamNone;
      break;
  }
  if (override_policy && override_policy->use_override) {
    c.families = override_policy->override_families;
    c.age = override_policy->override_age;
  }
  return c;
}

bool WireModeUsesV1(uint8_t wire_mode) {
  return wire_mode >= 4 && wire_mode <= 7;
}
bool WireModeUsesExt(uint8_t wire_mode) {
  return wire_mode == 3 || wire_mode == 6 || wire_mode == 7;
}

void EncodeBulkField(arixv::RangeEncoder& rc, bulk::Models& md, Field f,
                     uint32_t v) {
  switch (f) {
    case kHasResidual: rc.EncodeBit(md.has_residual, v ? 1 : 0); return;
    case kResidualWords: bulk::EncGamma(rc, md.residual_words, v); return;
    case kResidualLen: bulk::EncGamma(rc, md.residual_len, v); return;
    case kDup: rc.EncodeBit(md.dup, v ? 1 : 0); return;
    case kDupDist: bulk::EncGamma(rc, md.dup_dist, v); return;
    case kDelta: rc.EncodeBit(md.delta, v ? 1 : 0); return;
    case kArx2Len: bulk::EncGamma(rc, md.arx2_len, v); return;
    case kNumBases: bulk::EncGamma(rc, md.num_bases, v); return;
    case kBaseDist: bulk::EncGamma(rc, md.base_dist, v); return;
    case kSameHdr: rc.EncodeBit(md.same_hdr, v ? 1 : 0); return;
    case kHdrWord: bulk::EncFull(rc, md.hdr_word, v); return;
    case kBoundDelta: bulk::EncFull(rc, md.bound_delta, v); return;
    case kUsesRemap: rc.EncodeBit(md.uses_remap, v ? 1 : 0); return;
    case kNumRuns: bulk::EncU32(rc, md.num_runs, v); return;
    case kRunSkip: bulk::EncU32(rc, md.run_skip, v); return;
    case kRunCount: bulk::EncGamma(rc, md.run_count, v); return;
    case kRunDdelta: bulk::EncFull(rc, md.run_ddelta, v); return;
    case kNumOverrides: bulk::EncU32(rc, md.num_overrides, v); return;
    case kOvSkip: bulk::EncU32(rc, md.ov_skip, v); return;
    case kOvDelta: bulk::EncFull(rc, md.ov_delta, v); return;
    case kSpanIsCopyAfterLiteral:
      rc.EncodeBit(md.span_is_copy[0], v ? 1 : 0);
      return;
    case kSpanIsCopyAfterCopy:
      rc.EncodeBit(md.span_is_copy[1], v ? 1 : 0);
      return;
    case kSwitchBase: rc.EncodeBit(md.switch_base, v ? 1 : 0); return;
    case kBaseSlot: bulk::EncU32(rc, md.base_slot, v); return;
    case kSpanLenLiteral: bulk::EncGamma(rc, md.span_len[0], v); return;
    case kSpanLenCopy: bulk::EncGamma(rc, md.span_len[1], v); return;
    case kSrcIsExpected: rc.EncodeBit(md.src_is_expected, v ? 1 : 0); return;
    case kSrcDelta: bulk::EncFull(rc, md.src_delta, v); return;
    case kHasPatches: rc.EncodeBit(md.has_patches, v ? 1 : 0); return;
    case kNumPatches: bulk::EncGamma(rc, md.num_patches, v); return;
    case kPatchSkip: bulk::EncU32(rc, md.patch_skip, v); return;
    case kPatchSameDelta: rc.EncodeBit(md.patch_same_delta, v ? 1 : 0); return;
    case kPatchDelta: bulk::EncFull(rc, md.patch_delta, v); return;
    default: return;
  }
}

bool ReadVar(const uint8_t* p, size_t n, size_t* pos, uint64_t* out) {
  uint64_t r = 0;
  for (unsigned shift = 0; shift < 64; shift += 7) {
    if (*pos >= n) return false;
    const uint8_t c = p[(*pos)++];
    if (shift == 63 && (c & 0xfe)) return false;
    r |= uint64_t{c & 0x7fu} << shift;
    if (!(c & 0x80)) {
      if (c == 0 && shift > 0) return false;
      *out = r;
      return true;
    }
  }
  return false;
}

struct WarmDirectory {
  uint8_t magic3 = 'P';
  uint8_t codec = 0;
  uint32_t s1 = 0;
  std::vector<uint64_t> sizes, lengths;
  std::vector<uint8_t> stored;
  std::vector<std::vector<uint32_t>> order;
  size_t offset = 0;
};

bool InspectWarm(const Bytes& p, WarmDirectory& d) {
  if (p.size() < 16 || p[0] != 'A' || p[1] != 'R' || p[2] != 'X' ||
      (p[3] != 'P' && p[3] != 'K' && p[3] != 'W')) {
    return false;
  }
  d.magic3 = p[3];
  const uint8_t pack_flags = p[5];
  d.codec = p[6];
  size_t pos = 8;
  uint64_t m = 0, s1 = 0, s2 = 0;
  if (!ReadVar(p.data(), p.size(), &pos, &m) ||
      !ReadVar(p.data(), p.size(), &pos, &s1) ||
      !ReadVar(p.data(), p.size(), &pos, &s2)) {
    return false;
  }
  d.s1 = static_cast<uint32_t>(s1);
  const size_t nb = static_cast<size_t>(s1 + s2);
  d.sizes.resize(m);
  std::vector<uint32_t> blk(m);
  for (size_t i = 0; i < m; ++i) {
    uint64_t b = 0;
    if (!ReadVar(p.data(), p.size(), &pos, &d.sizes[i]) ||
        !ReadVar(p.data(), p.size(), &pos, &b) || b >= nb) {
      return false;
    }
    blk[i] = static_cast<uint32_t>(b);
  }
  std::vector<uint32_t> positions;
  if (!(pack_flags & 1)) {
    positions.resize(m);
    for (size_t i = 0; i < m; ++i) {
      uint64_t ord = 0;
      if (!ReadVar(p.data(), p.size(), &pos, &ord)) return false;
      positions[i] = static_cast<uint32_t>(ord);
    }
  }
  d.lengths.resize(nb);
  d.stored.resize(nb);
  for (size_t b = 0; b < nb; ++b) {
    uint64_t lv = 0;
    if (!ReadVar(p.data(), p.size(), &pos, &lv)) return false;
    d.lengths[b] = lv >> 1;
    d.stored[b] = static_cast<uint8_t>(lv & 1);
  }
  if (pos + 8 > p.size()) return false;
  d.offset = pos + 8;
  d.order.assign(nb, {});
  for (uint32_t i = 0; i < m; ++i) d.order[blk[i]].push_back(i);
  if (!(pack_flags & 1)) {
    for (auto& o : d.order) {
      Words by_pos(o.size());
      for (auto i : o) by_pos[positions[i]] = i;
      o.swap(by_pos);
    }
  }
  return true;
}

// Resumable rich-local (window=8) residual context sink for WarmResidualStream.
class WarmResContext : public rctx::ContextSink {
 public:
  WarmResContext() : policy_(rctx::MakePolicy("decl-dedup+bwindow8")) {}
  bool MemberData(wr::WarmResidualStream& stream, const rctx::MemberView& v,
                  size_t& cursor) {
    entries_.clear();
    policy_->Context(v, *this);
    size_t next = 0;
    for (size_t j = 0; j < v.num_spans; ++j) {
      const auto& sp = v.spans[j];
      if (sp.copy) continue;
      while (next < entries_.size() && entries_[next].before <= j) {
        const auto& e = entries_[next++];
        stream.Observe(e.words, e.n);
      }
      cursor += sp.len;
      if (!stream.Through(cursor)) return false;
    }
    return true;
  }
  void Add(uint32_t before, const uint32_t* words, uint32_t n) override {
    entries_.push_back({before, words, n});
  }
  void Walked(uint64_t) override {}

 private:
  std::unique_ptr<rctx::ContextPolicy> policy_;
  struct Entry {
    uint32_t before;
    const uint32_t* words;
    uint32_t n;
  };
  std::vector<Entry> entries_;
};

bool EncodeRichResidual(const Trace& t, const Block& b,
                        const wr::WarmModelSnapshot* init_model,
                        uint32_t warm_fams, wr::AgePolicy warm_age,
                        Bytes& bytes) {
  bytes.clear();
  WarmResContext context;
  Words w(b.residual_words + 5);
  size_t n = w.size() * 4;
  if (arixv_decode(t.pack.data() + b.payload_off + b.varint_bytes + b.cmd_bytes,
                   b.residual_bytes, w.data(), &n, nullptr) != ARIXV_STATUS_OK) {
    return false;
  }
  wr::WarmResidualStream stream(w, bytes, init_model, warm_fams, warm_age);
  size_t cursor = 0;
  for (uint32_t mi = b.first_member; mi < b.first_member + b.num_members;
       ++mi) {
    const auto& m = t.members[mi];
    if (!m.literal_words) continue;
    rctx::MemberView v;
    v.block = b.index;
    v.member = mi;
    v.order = rctx::Order::kMember;
    const auto* data =
        reinterpret_cast<const uint32_t*>(t.modules[m.module].data());
    std::memcpy(v.header, data, 20);
    v.body_words = static_cast<uint32_t>(m.size / 4 - 5);
    std::vector<rctx::BaseView> bases;
    bases.reserve(m.num_bases);
    for (uint32_t i = 0; i < m.num_bases; ++i) {
      const auto key = t.bases[m.first_base + i].member;
      const auto& bm = t.members[key];
      bases.push_back(
          {key, key < b.ns, true,
           reinterpret_cast<const uint32_t*>(t.modules[bm.module].data()) + 5,
           static_cast<uint32_t>(bm.size / 4 - 5), bm.ids.data(),
           static_cast<uint32_t>(bm.ids.size())});
    }
    std::vector<rctx::SpanView> spans;
    spans.reserve(m.num_spans);
    for (uint32_t i = 0; i < m.num_spans; ++i) {
      const auto& sp = t.spans[m.first_span + i];
      spans.push_back({sp.copy, sp.copy, sp.at, sp.len, sp.slot, sp.src,
                       sp.copy ? data + 5 + sp.at : nullptr});
    }
    v.bases = bases.data();
    v.num_bases = bases.size();
    v.spans = spans.data();
    v.num_spans = spans.size();
    if (!context.MemberData(stream, v, cursor)) return false;
  }
  return stream.Finish();
}

bool EncodeBlockCommands(const Trace& t, const Block& b, size_t res_size_override,
                         bool skip_arx2_len, Bytes& cmd) {
  cmd.clear();
  joint::Tables tables(/*graph=*/false, b.index, b.stage, nullptr);
  uint32_t last_remap_member = kNone;
  arixv::RangeEncoder rc(cmd);
  bulk::Models models{};
  auto stream = joint::MakeStream();
  uint32_t member = kNone, next_span = 0;
  std::vector<Words> maps;
  for (uint32_t i = b.first_symbol; i < b.first_symbol + b.num_symbols; ++i) {
    const Symbol& sym = t.symbols[i];
    if (sym.field >= kUsesRemap && sym.field <= kOvDelta) {
      if (last_remap_member != sym.member) {
        tables.Encode(rc, t, last_remap_member = sym.member);
      }
      continue;
    }
    if (sym.field == kArx2Len && skip_arx2_len) continue;
    if (sym.field < kHasPatches) {
      const uint32_t val =
          (sym.field == kResidualLen && res_size_override != 0)
              ? static_cast<uint32_t>(res_size_override)
              : sym.value;
      EncodeBulkField(rc, models, sym.field, val);
      continue;
    }
    if (sym.field != kHasPatches) continue;
    const Member& m = t.members[sym.member];
    if (member != sym.member) {
      member = sym.member;
      next_span = m.first_span;
      maps.assign(m.num_bases, {});
      for (uint32_t s = 0; s < m.num_bases; ++s) {
        if (t.bases[m.first_base + s].remap) {
          detail::BuildRemapTable(t, m.first_base + s, &maps[s]);
        }
      }
    }
    const uint32_t end = m.first_span + m.num_spans;
    while (next_span < end && !t.spans[next_span].copy) ++next_span;
    if (next_span == end) return false;
    const Span& sp = t.spans[next_span++];
    const Base& base = t.bases[m.first_base + sp.slot];
    const Member& bm = t.members[base.member];
    const auto* src = t.modules[bm.module].data() + 20 + 4ull * sp.src;
    joint::Copy copy{member,        m.num_bases, sp.slot,       base.member,
                     sp.len,        src,         bm.ids.data(), bm.max_id,
                     maps[sp.slot], sp.src,      sp.ib,         sp.ie};
    joint::Patches patches;
    for (uint32_t j = 0; j < sp.num_patches; ++j) {
      const Patch& patch = t.patches[sp.first_patch + j];
      patches.offsets.push_back(patch.off);
      patches.values.push_back(patch.actual);
    }
    stream->Encode(rc, copy, patches);
  }
  rc.Flush();
  return true;
}

void AppendVar(Bytes& out, size_t n) {
  while (n >= 128) {
    out.push_back(static_cast<uint8_t>(n | 128));
    n >>= 7;
  }
  out.push_back(static_cast<uint8_t>(n));
}

}  // namespace

// ---------------------------------------------------------------------------
// Persistent worker pool (same pattern as arxp_live.cpp)
// ---------------------------------------------------------------------------
class WorkerPool {
 public:
  explicit WorkerPool(unsigned workers) {
    for (unsigned i = 1; i < workers; ++i) {
      threads_.emplace_back([this] { Loop(); });
    }
  }
  ~WorkerPool() {
    {
      std::lock_guard<std::mutex> l(mu_);
      stop_ = true;
      ++gen_;
    }
    cv_.notify_all();
    for (auto& t : threads_) t.join();
  }
  void Run(size_t n, const std::function<void(size_t)>& task) {
    if (n == 0) return;
    {
      std::lock_guard<std::mutex> l(mu_);
      task_ = &task;
      n_ = n;
      next_.store(0);
      active_ = threads_.size();
      ++gen_;
    }
    cv_.notify_all();
    Work();
    std::unique_lock<std::mutex> l(mu_);
    done_cv_.wait(l, [this] { return active_ == 0; });
    task_ = nullptr;
  }

 private:
  void Work() {
    for (;;) {
      const size_t i = next_.fetch_add(1);
      if (i >= n_) return;
      (*task_)(i);
    }
  }
  void Loop() {
    uint64_t seen = 0;
    for (;;) {
      {
        std::unique_lock<std::mutex> l(mu_);
        cv_.wait(l, [&] { return gen_ != seen; });
        seen = gen_;
        if (stop_) return;
      }
      Work();
      {
        std::lock_guard<std::mutex> l(mu_);
        if (--active_ == 0) done_cv_.notify_one();
      }
    }
  }
  std::vector<std::thread> threads_;
  std::mutex mu_;
  std::condition_variable cv_, done_cv_;
  uint64_t gen_ = 0;
  bool stop_ = false;
  const std::function<void(size_t)>* task_ = nullptr;
  size_t n_ = 0;
  size_t active_ = 0;
  std::atomic<size_t> next_{0};
};

void WorkerPoolDeleter::operator()(WorkerPool* p) const { delete p; }

WorkerPoolPtr CreateWorkerPool(unsigned workers) {
  return WorkerPoolPtr(new WorkerPool(workers));
}

// ---------------------------------------------------------------------------
// Built-in experiment policies
// ---------------------------------------------------------------------------
std::vector<Policy> AllPolicies() {
  return {
      // Exact frozen rich-local baseline.
      {"rich-local", {}, false, false, false, false, false},

      // Implementable per-block only (strictly block-local, no S1->S2 root
      // sharing).
      {"pb-cont-cold", {1}, false, false, false, false, false},
      {"pb-warm-v1", {2}, false, false, false, false, false},
      {"pb-warm-ext", {3}, false, false, false, false, false},
      {"pb-v1-fast", {4}, false, false, false, false, false},
      {"pb-v1", {5}, false, false, false, false, false},
      {"pb-v1-ext", {6}, false, false, false, false, false},
      {"pb-v1-fast-ext", {7}, false, false, false, false, false},
      {"pb-hybrid", {3, 6}, false, false, false, false, false},
      {"pb-warm-ext-wres", {3}, false, false, false, false, true},

      // Two-stage parallel-safe: S1 publishes read-only root state to S2.
      {"s1s2-warm-v1-first", {2}, true, false, false, false, false},
      {"s1s2-warm-ext-first", {3}, true, false, false, false, false},
      {"s1s2-warm-ext-first-wres", {3}, true, false, false, false, true},
      {"s1s2-warm-ext-best", {3}, true, true, false, false, false},
      {"s1s2-warm-ext-best-wres", {3}, true, true, false, false, true},
      {"s1s2-v1-fast", {4}, true, false, true, false, false},
      {"s1s2-v1", {5}, true, false, true, false, false},
      {"s1s2-v1-ext", {6}, true, true, true, false, false},
      {"s1s2-v1-fast-ext", {7}, true, true, true, false, false},
      {"s1s2-hybrid-fast", {3, 7}, true, true, true, false, false},
      {"s1s2-hybrid-fast-wres", {3, 7}, true, true, true, false, true},
      {"s1s2-hybrid", {3, 6}, true, true, true, false, false},
      {"s1s2-hybrid-s1delta", {3, 6}, true, true, true, true, false},
      {"s1s2-hybrid-wres", {3, 6}, true, true, true, false, true},
  };
}

bool FindPolicy(const std::string& name, Policy* out) {
  for (auto& p : AllPolicies()) {
    if (name == p.name) {
      *out = std::move(p);
      return true;
    }
  }
  return false;
}

uint64_t Fnv1a64(const Bytes& bytes) {
  uint64_t hash = 14695981039346656037ull;
  for (uint8_t b : bytes) hash = (hash ^ b) * 10995981039346656037ull;
  // Use standard FNV-1a 64 prime (matching arxp_live.cpp).
  hash = 14695981039346656037ull;
  for (uint8_t b : bytes) hash = (hash ^ b) * 1099511628211ull;
  return hash;
}

// ---------------------------------------------------------------------------
// BakeWarmPack
// ---------------------------------------------------------------------------
bool BakeWarmPack(const Trace& t, const Policy& policy, Bytes* result,
                  BakeReport* report_out) {
  const auto t_start = Clock::now();
  BakeReport rep{};
  result->clear();

  std::vector<pk::ModuleView> views;
  views.reserve(t.modules.size());
  for (const auto& m : t.modules) views.push_back({m.data(), m.size()});

  std::vector<std::vector<uint32_t>> layout;
  std::vector<uint8_t> stored;
  std::vector<Bytes> payloads;
  layout.reserve(t.blocks.size());
  stored.reserve(t.blocks.size());
  payloads.reserve(t.blocks.size());

  // Published Stage-1 root state (indexed by Stage-1 block index).
  std::vector<wr::WarmModelSnapshot> s1_models(t.s1);
  std::vector<wr::V1SharedBase> s1_bases;
  bool any_s2_used_s1_model = false;
  uint8_t max_s1_sel_used = 0;
  bool any_s2_used_s1_bases = false;
  bool any_s2_used_ext_model = false;

  const bool pure_rich_local =
      policy.try_root_modes.empty() && !policy.allow_warm_residual;

  for (const Block& b : t.blocks) {
    layout.emplace_back();
    for (uint32_t j = 0; j < b.num_members; ++j) {
      layout.back().push_back(t.members[b.first_member + j].module);
    }
    stored.push_back(b.stored);
    const auto start = t.pack.begin() + b.payload_off;
    if (b.stored) {
      payloads.emplace_back(start, start + b.payload_bytes);
      continue;
    }

    // Collect this block's ARX2 root views in coding order.
    std::vector<pk::ModuleView> roots;
    std::vector<uint32_t> root_members;
    for (uint32_t j = 0; j < b.num_members; ++j) {
      const Member& m = t.members[b.first_member + j];
      if (m.kind == Kind::kArx2) {
        roots.push_back({t.modules[m.module].data(), t.modules[m.module].size()});
        root_members.push_back(b.first_member + j);
      }
    }

    // 1. Build standard rich-local residual (cold) and command streams.
    Bytes res_cold;
    if (b.residual_bytes) {
      if (!EncodeRichResidual(t, b, nullptr, wr::kFamNone,
                              wr::AgePolicy::kCarry, res_cold)) {
        return false;
      }
      if (res_cold.size() >= b.residual_bytes) res_cold.clear();
    }

    Bytes cmd_indep;
    if (!EncodeBlockCommands(t, b, res_cold.size(), /*skip_arx2_len=*/false,
                             cmd_indep)) {
      return false;
    }

    // Assemble baseline rich-local candidate (root_mode = 0, no meta byte).
    auto assemble_indep = [&](const Bytes& cmd, const Bytes& res_use,
                              uint8_t meta_byte) {
      Bytes p;
      const uint8_t mode = static_cast<uint8_t>(
          1u | (!res_use.empty() ? 2u : 0u) | 8u |
          (meta_byte ? kBlockHasRootMeta : 0u));
      p.push_back(mode);
      if (meta_byte) p.push_back(meta_byte);
      AppendVar(p, cmd.size());
      p.insert(p.end(), cmd.begin(), cmd.end());
      p.insert(p.end(), res_use.begin(), res_use.end());
      p.insert(p.end(),
               start + b.varint_bytes + b.cmd_bytes +
                   (res_use.empty() ? 0 : b.residual_bytes),
               start + b.payload_bytes);
      return p;
    };

    Bytes best_payload = assemble_indep(cmd_indep, res_cold, 0);
    uint8_t best_root_mode = 0;
    uint8_t best_meta = 0;
    wr::WarmModelSnapshot best_s1_model;
    std::vector<wr::V1SharedBase> best_s1_bases;
    wr::RootEncodeStats best_root_stats{};

    // Pre-encode command stream with skipped kArx2Len (reused across root
    // candidates for the same residual size).
    Bytes cmd_warm_coldres;
    bool have_cmd_warm_coldres = false;

    const bool has_s1_models =
        b.stage == 2 && policy.allow_s1_model && !s1_models.empty();
    const bool has_s1_bases =
        b.stage == 2 && policy.allow_s1_bases && !s1_bases.empty();

    // Build candidate s1_model_sel choices for Stage-2 blocks.
    std::vector<uint8_t> s1_sel_cands = {0};
    if (has_s1_models) {
      if (policy.pick_best_s1_model) {
        const size_t limit = std::min<size_t>(s1_models.size(), 31);
        for (size_t i = 0; i < limit; ++i) {
          if (s1_models[i].Valid()) s1_sel_cands.push_back(uint8_t(i + 1));
        }
      } else {
        for (size_t i = 0; i < s1_models.size() && i < 31; ++i) {
          if (s1_models[i].Valid()) {
            s1_sel_cands.push_back(uint8_t(i + 1));
            break;
          }
        }
      }
    }

    // Try candidate warm-root modes when block has >= 1 root.
    // Note: for blocks with 1 root and no Stage-1 context, a continuous stream
    // with no Stage-1 context could still save the 9-byte ARX2 header +
    // kArx2Len, so we evaluate it honestly too (with per-block fallback!).
    if (!roots.empty() && !policy.try_root_modes.empty()) {
      if (!have_cmd_warm_coldres) {
        if (!EncodeBlockCommands(t, b, res_cold.size(), /*skip_arx2_len=*/true,
                                 cmd_warm_coldres)) {
          return false;
        }
        have_cmd_warm_coldres = true;
      }

      // If pick_best_s1_model and multiple s1 models exist, select the best
      // s1_model_sel once using a fast warm-stat pass on the first root so we
      // never repeat v1 PlanBlock per s1 model (keeps bake work strictly
      // bounded).
      auto pick_s1_for_mode = [&](uint8_t wire_mode) -> std::vector<uint8_t> {
        if (s1_sel_cands.size() <= 2) return s1_sel_cands;
        const wr::RootCodecConfig base_cfg = ConfigForWireMode(wire_mode, &policy);
        if (base_cfg.families == wr::kFamNone) return {0};
        wr::RootCodecConfig probe_cfg;
        probe_cfg.mode = wr::RootCodecMode::kWarmStat;
        probe_cfg.families = base_cfg.families;
        probe_cfg.age = base_cfg.age;
        uint8_t best_sel = 0;
        size_t best_sz = SIZE_MAX;
        Bytes tmp;
        for (uint8_t sel : s1_sel_cands) {
          if (sel == 0) continue;
          if (!wr::EncodeWarmRootStream(roots.data(), 1, probe_cfg,
                                        &s1_models[sel - 1], nullptr, 0, &tmp)) {
            continue;
          }
          if (tmp.size() < best_sz) {
            best_sz = tmp.size();
            best_sel = sel;
          }
        }
        if (best_sel != 0) return {0, best_sel};
        return {0};
      };

      for (uint8_t wire_mode : policy.try_root_modes) {
        const wr::RootCodecConfig cfg = ConfigForWireMode(wire_mode, &policy);
        const bool is_v1 = WireModeUsesV1(wire_mode);
        const std::vector<uint8_t> sels = pick_s1_for_mode(wire_mode);
        std::vector<bool> base_opts = {false};
        if (is_v1 && has_s1_bases) base_opts.push_back(true);

        for (bool use_bases : base_opts) {
          for (uint8_t sel : sels) {
            if (cfg.families == wr::kFamNone && sel != 0) continue;
            const wr::WarmModelSnapshot* init_m =
                sel ? &s1_models[sel - 1] : nullptr;
            Bytes root_bytes;
            wr::WarmModelSnapshot final_m;
            std::vector<wr::V1SharedBase> own_b;
            wr::RootEncodeStats rstats{};
            const bool need_s1_pub_m = b.stage == 1 && policy.allow_s1_model;
            const bool need_s1_pub_b = b.stage == 1 && policy.allow_s1_bases;
            if (!wr::EncodeWarmRootStream(
                    roots.data(), roots.size(), cfg, init_m,
                    use_bases ? s1_bases.data() : nullptr,
                    use_bases ? s1_bases.size() : 0, &root_bytes,
                    need_s1_pub_m ? &final_m : nullptr,
                    need_s1_pub_b ? &own_b : nullptr, &rstats)) {
              return false;
            }
            rep.root_plan_ms += rstats.plan_ms;
            rep.root_encode_ms += rstats.encode_ms;

            const uint8_t meta = static_cast<uint8_t>(
                (sel & 31u) | (use_bases ? kMetaUseS1Bases : 0u));
            Bytes cand;
            const uint8_t mode_byte = static_cast<uint8_t>(
                1u | (!res_cold.empty() ? 2u : 0u) | 8u | (wire_mode << 4) |
                (meta ? kBlockHasRootMeta : 0u));
            cand.push_back(mode_byte);
            if (meta) cand.push_back(meta);
            AppendVar(cand, cmd_warm_coldres.size());
            cand.insert(cand.end(), cmd_warm_coldres.begin(),
                        cmd_warm_coldres.end());
            if (!res_cold.empty()) {
              cand.insert(cand.end(), res_cold.begin(), res_cold.end());
            } else if (b.residual_bytes) {
              cand.insert(cand.end(), start + b.varint_bytes + b.cmd_bytes,
                          start + b.varint_bytes + b.cmd_bytes +
                              b.residual_bytes);
            }
            cand.insert(cand.end(), root_bytes.begin(), root_bytes.end());

            // Strict improvement required (ties keep simpler/faster mode).
            if (cand.size() < best_payload.size()) {
              best_payload = std::move(cand);
              best_root_mode = wire_mode;
              best_meta = meta;
              best_s1_model = std::move(final_m);
              best_s1_bases = std::move(own_b);
              best_root_stats = rstats;
            }
          }
        }
      }
    }

    // Optional Root -> Residual warming ablation: warm the block's residual
    // from Stage-1 selected model (or first root if member 0 is a root).
    if (policy.allow_warm_residual && b.residual_bytes) {
      const wr::WarmModelSnapshot* res_warm = nullptr;
      uint8_t cand_meta = best_meta;
      wr::WarmModelSnapshot local_first_root_m;
      if (b.stage == 2 && (best_meta & 31u) != 0) {
        res_warm = &s1_models[(best_meta & 31u) - 1];
      } else if (b.stage == 2 && has_s1_models && best_root_mode == 0) {
        for (size_t i = 0; i < s1_models.size() && i < 31; ++i) {
          if (s1_models[i].Valid()) {
            res_warm = &s1_models[i];
            cand_meta =
                static_cast<uint8_t>((best_meta & ~31u) | (uint8_t(i + 1)));
            break;
          }
        }
      } else if (!roots.empty() && !(best_meta & kMetaUseS1Bases) &&
                 t.members[b.first_member].kind == Kind::kArx2) {
        // Member 0 of this block is a standalone/warm root decoded before any
        // delta member.
        const auto arx2_off =
            b.payload_off + b.varint_bytes + b.cmd_bytes + b.residual_bytes;
        const auto arx2_len = t.members[b.first_member].arx2_bytes;
        if (wr::AnalyzeSingleArx2ForPublish(
                t.pack.data() + arx2_off, arx2_len,
                t.modules[t.members[b.first_member].module].size(), true,
                wr::kFamExtAll, false, &local_first_root_m, nullptr) &&
            local_first_root_m.Valid()) {
          res_warm = &local_first_root_m;
        }
      }
      if (res_warm && res_warm->Valid()) {
        Bytes res_w;
        if (EncodeRichResidual(t, b, res_warm, wr::kFamExtAll,
                               wr::AgePolicy::kCarry, res_w) &&
            res_w.size() <
                (res_cold.empty() ? b.residual_bytes : res_cold.size())) {
          Bytes cmd_w;
          if (!EncodeBlockCommands(t, b, res_w.size(), best_root_mode != 0,
                                   cmd_w)) {
            return false;
          }
          const uint8_t meta_w = static_cast<uint8_t>(cand_meta | kMetaWarmResidual);
          Bytes cand;
          if (best_root_mode == 0) {
            cand = assemble_indep(cmd_w, res_w, meta_w);
          } else {
            // Re-extract the winning root stream tail from best_payload.
            // Better: compute its offset in best_payload.
            const size_t hdr_len = (best_meta ? 2u : 1u);
            size_t ppos = hdr_len;
            uint64_t old_cmd_len = 0;
            ReadVar(best_payload.data(), best_payload.size(), &ppos,
                    &old_cmd_len);
            const size_t old_res_bytes =
                res_cold.empty() ? b.residual_bytes : res_cold.size();
            const size_t root_off =
                ppos + static_cast<size_t>(old_cmd_len) + old_res_bytes;
            const uint8_t mode_byte = static_cast<uint8_t>(
                1u | 2u | 8u | (best_root_mode << 4) | kBlockHasRootMeta);
            cand.push_back(mode_byte);
            cand.push_back(meta_w);
            AppendVar(cand, cmd_w.size());
            cand.insert(cand.end(), cmd_w.begin(), cmd_w.end());
            cand.insert(cand.end(), res_w.begin(), res_w.end());
            cand.insert(cand.end(), best_payload.begin() + root_off,
                        best_payload.end());
          }
          if (cand.size() < best_payload.size()) {
            best_payload = std::move(cand);
            best_meta = meta_w;
          }
        }
      }
    }

    // Per-block fallback to refitted v2 (exact same criterion as arxp_live).
    bool fell_back_to_v2 = false;
    if (best_payload.size() >= b.payload_bytes + 1) {
      ++rep.block_fallbacks_to_v2;
      fell_back_to_v2 = true;
      best_payload.assign(1, 0);
      best_payload.insert(best_payload.end(), start, start + b.payload_bytes);
      best_root_mode = 0;
      best_meta = 0;
    }

    // Accounting.
    if (best_root_mode != 0) {
      ++rep.warm_root_blocks;
      ++rep.warm_root_mode_counts[best_root_mode];
      rep.root_copied_insts += best_root_stats.copied_insts;
      rep.root_total_insts += best_root_stats.total_insts;
    }
    if (best_meta != 0) ++rep.s1_meta_bytes;
    if (best_meta & kMetaWarmResidual) ++rep.warm_res_blocks;
    if (b.stage == 2) {
      const uint8_t sel_used = static_cast<uint8_t>(best_meta & 31u);
      if (sel_used != 0) {
        any_s2_used_s1_model = true;
        if (sel_used > max_s1_sel_used) max_s1_sel_used = sel_used;
        if (WireModeUsesExt(best_root_mode) ||
            (best_meta & kMetaWarmResidual) ||
            (policy.use_override && (policy.override_families & ~7u) != 0)) {
          any_s2_used_ext_model = true;
        }
      }
      if (best_meta & kMetaUseS1Bases) any_s2_used_s1_bases = true;
    }

    // Publish Stage-1 state matching exactly what the Stage-1 decoder will
    // produce for this block.
    if (b.stage == 1 && (policy.allow_s1_model || policy.allow_s1_bases)) {
      if (best_root_mode != 0 && !fell_back_to_v2) {
        if (policy.allow_s1_model) s1_models[b.index] = std::move(best_s1_model);
        if (policy.allow_s1_bases) {
          for (auto& vb : best_s1_bases) {
            if (vb.valid) s1_bases.push_back(std::move(vb));
          }
        }
      } else {
        // Independent ARX2 roots (either rich-local mode or v2 fallback).
        size_t arx2_pos =
            b.payload_off + b.varint_bytes + b.cmd_bytes + b.residual_bytes;
        for (uint32_t j = 0; j < b.num_members; ++j) {
          const Member& m = t.members[b.first_member + j];
          if (m.kind != Kind::kArx2) continue;
          wr::WarmModelSnapshot sm;
          wr::V1SharedBase vb;
          const uint32_t pub_fams =
              policy.use_override ? policy.override_families : wr::kFamExtAll;
          if (!wr::AnalyzeSingleArx2ForPublish(
                  t.pack.data() + arx2_pos, m.arx2_bytes,
                  t.modules[m.module].size(), policy.allow_s1_model, pub_fams,
                  policy.allow_s1_bases, &sm, &vb)) {
            return false;
          }
          arx2_pos += m.arx2_bytes;
          if (policy.allow_s1_model && sm.Valid()) {
            s1_models[b.index] = std::move(sm);
          }
          if (policy.allow_s1_bases && vb.valid) {
            s1_bases.push_back(std::move(vb));
          }
        }
      }
      if (policy.allow_s1_bases && policy.include_s1_delta_bases) {
        for (uint32_t j = 0; j < b.num_members; ++j) {
          const Member& m = t.members[b.first_member + j];
          if (m.kind != Kind::kDelta) continue;
          wr::V1SharedBase vb;
          if (wr::BuildV1BaseFromModule(t.modules[m.module].data(),
                                        t.modules[m.module].size(),
                                        /*copy_words=*/true, &vb)) {
            s1_bases.push_back(std::move(vb));
          }
        }
      }
    }

    payloads.push_back(std::move(best_payload));
  }

  uint8_t pack_codec_flags = 0;
  if (any_s2_used_s1_model) {
    pack_codec_flags |= kPackNeedS1Model;
    if (any_s2_used_ext_model) pack_codec_flags |= kPackS1ExtFams;
    if (max_s1_sel_used == 1) pack_codec_flags |= kPackS1ModelFirstOnly;
  }
  if (any_s2_used_s1_bases) {
    pack_codec_flags |= kPackNeedS1Bases;
    if (policy.include_s1_delta_bases) pack_codec_flags |= kPackNeedS1DeltaBases;
  }

  // Record published Stage-1 memory only when actually requested by pack flags.
  if (pack_codec_flags & kPackNeedS1Model) {
    const size_t n_m =
        (pack_codec_flags & kPackS1ModelFirstOnly) ? std::min<size_t>(1, s1_models.size())
                                                   : s1_models.size();
    for (size_t i = 0; i < n_m; ++i) {
      rep.s1_model_mem_bytes += s1_models[i].MemoryBytes();
    }
  }
  if (pack_codec_flags & kPackNeedS1Bases) {
    for (const auto& vb : s1_bases) rep.s1_base_mem_bytes += vb.MemoryBytes();
  }

  pk::WriteContainer(pk::kVersionBulk, pack_codec_flags, views.data(),
                     views.size(), layout, t.s1, payloads, stored, result);
  if (result->size() >= t.pack.size()) {
    *result = t.pack;
    rep.pack_fallback_to_v2 = true;
  } else {
    (*result)[3] = pure_rich_local ? 'K' : 'W';
  }

  rep.bake_ms =
      std::chrono::duration<double, std::milli>(Clock::now() - t_start).count();
  if (report_out) *report_out = rep;
  return true;
}

// ---------------------------------------------------------------------------
// DecodeWarmPackWithPool
// ---------------------------------------------------------------------------
namespace {

struct DecodeJob {
  uint32_t bi = 0, first = 0;
  bool stage1 = false;
  uint8_t pack_codec = 0;
  const uint8_t* data = nullptr;
  size_t len = 0;
  std::vector<uint64_t> sizes;
  std::vector<uint8_t*> outs;
  std::vector<bulk::Member> own;
  std::vector<bulk::OwnScan> scans;
  wr::WarmModelSnapshot s1_model_out;
  std::vector<wr::V1SharedBase> s1_bases_out;

  bool Run(uint8_t mode, uint8_t meta, const std::vector<bulk::Member>& shared,
           const std::vector<wr::WarmModelSnapshot>& s1_models,
           const std::vector<wr::V1SharedBase>& s1_bases,
           const Policy* override_policy) {
    const bool pub_s1_m =
        stage1 && ((pack_codec & kPackNeedS1Model) != 0) &&
        (!(pack_codec & kPackS1ModelFirstOnly) || bi == 0);
    const bool pub_s1_b = stage1 && ((pack_codec & kPackNeedS1Bases) != 0);
    const bool pub_s1_delta_b =
        stage1 && ((pack_codec & kPackNeedS1DeltaBases) != 0);
    const uint32_t pub_fams =
        (override_policy && override_policy->use_override)
            ? override_policy->override_families
            : ((pack_codec & kPackS1ExtFams) ? wr::kFamExtAll : wr::kFamV1);

    if (!mode) {
      if (bulk::DecodeBlock(data, len, sizes.data(), outs.data(), sizes.size(),
                            shared.data(), shared.size(), &own, &scans) !=
          ARIXV_STATUS_OK) {
        return false;
      }
      // If a Stage-1 block fell back to v2 while Stage 2 needs Stage-1 root
      // state, extract from its ARX2 streams directly.
      if (pub_s1_m || pub_s1_b) {
        // Re-locate ARX2 streams in the v2 block payload.
        size_t n = 0, shift = 0;
        const uint8_t* p = data;
        const uint8_t* end = data + len;
        while (p < end) {
          const uint8_t c = *p++;
          n |= size_t(c & 127) << shift;
          if (!(c & 128)) break;
          shift += 7;
        }
        if (n > size_t(end - p)) return false;
        arixv::RangeDecoder rc(p, n);
        p += n;
        bulk::Models md{};
        if (rc.DecodeBit(md.has_residual)) {
          (void)bulk::DecGamma(rc, md.residual_words);
          const auto rbytes = bulk::DecGamma(rc, md.residual_len);
          if (rbytes > size_t(end - p)) return false;
          p += rbytes;
        }
        const uint32_t ns = static_cast<uint32_t>(shared.size());
        for (uint32_t j = 0; j < own.size(); ++j) {
          const uint32_t g = ns + j;
          if (!sizes[j]) continue;
          if (g && rc.DecodeBit(md.dup)) {
            (void)bulk::DecGamma(rc, md.dup_dist);
            continue;
          }
          if (sizes[j] < 20 || sizes[j] % 4 || !rc.DecodeBit(md.delta)) {
            const auto abytes = bulk::DecGamma(rc, md.arx2_len);
            if (abytes > size_t(end - p)) return false;
            wr::WarmModelSnapshot sm;
            wr::V1SharedBase vb;
            if (!wr::DecodeSingleArx2WithPublish(p, abytes, outs[j], sizes[j],
                                                 pub_s1_m, pub_fams, pub_s1_b,
                                                 &sm, &vb)) {
              return false;
            }
            p += abytes;
            if (pub_s1_m && sm.Valid()) s1_model_out = std::move(sm);
            if (pub_s1_b && vb.valid) s1_bases_out.push_back(std::move(vb));
            continue;
          }
          // Advance past v2 delta commands so later ARX2 roots stay aligned.
          const auto nb = bulk::DecGamma(rc, md.num_bases);
          for (uint32_t i = 0; i < nb; ++i) (void)bulk::DecGamma(rc, md.base_dist);
          if (!rc.DecodeBit(md.same_hdr)) {
            for (int i = 0; i < 3; ++i) (void)bulk::DecFull(rc, md.hdr_word);
          }
          (void)bulk::DecFull(rc, md.bound_delta);
          for (uint32_t i = 0; i < nb; ++i) {
            if (rc.DecodeBit(md.uses_remap)) {
              const auto nr = bulk::DecU32(rc, md.num_runs);
              for (uint32_t r = 0; r < nr; ++r) {
                (void)bulk::DecU32(rc, md.run_skip);
                (void)bulk::DecGamma(rc, md.run_count);
                (void)bulk::DecFull(rc, md.run_ddelta);
              }
              const auto no = bulk::DecU32(rc, md.num_overrides);
              for (uint32_t o = 0; o < no; ++o) {
                (void)bulk::DecU32(rc, md.ov_skip);
                (void)bulk::DecFull(rc, md.ov_delta);
              }
            }
          }
          uint32_t prev = 0;
          const uint32_t bw = static_cast<uint32_t>(sizes[j] / 4 - 5);
          for (uint32_t pos = 0; pos < bw;) {
            prev = rc.DecodeBit(md.span_is_copy[prev]);
            if (prev && nb > 1 && rc.DecodeBit(md.switch_base)) {
              (void)bulk::DecU32(rc, md.base_slot);
            }
            const auto cnt = bulk::DecGamma(rc, md.span_len[prev]);
            if (prev) {
              if (!rc.DecodeBit(md.src_is_expected)) {
                (void)bulk::DecFull(rc, md.src_delta);
              }
              if (rc.DecodeBit(md.has_patches)) {
                const auto np = bulk::DecGamma(rc, md.num_patches);
                for (uint32_t pi = 0; pi < np; ++pi) {
                  (void)bulk::DecU32(rc, md.patch_skip);
                  if (!rc.DecodeBit(md.patch_same_delta)) {
                    (void)bulk::DecFull(rc, md.patch_delta);
                  }
                }
              }
            }
            pos += cnt;
          }
        }
        if (pub_s1_delta_b) {
          for (uint32_t j = 0; j < own.size(); ++j) {
            if (own[j].kind != ft::kDelta) continue;
            wr::V1SharedBase vb;
            if (wr::BuildV1BaseFromModule(outs[j], sizes[j], false, &vb)) {
              s1_bases_out.push_back(std::move(vb));
            }
          }
        }
      }
      return true;
    }

    using namespace bulk;
    size_t n = 0, shift = 0;
    const uint8_t* end = data + len;
    while (data < end) {
      const uint8_t c = *data++;
      n |= size_t(c & 127) << shift;
      if (!(c & 128)) break;
      shift += 7;
    }
    if (n > size_t(end - data)) return false;
    arixv::RangeDecoder rc(data, n);
    data += n;

    const uint8_t wire_root_mode = static_cast<uint8_t>((mode >> 4) & 7u);
    const uint8_t s1_sel = static_cast<uint8_t>(meta & 31u);
    const bool use_s1_bases = (meta & kMetaUseS1Bases) != 0;
    const bool warm_residual = (meta & kMetaWarmResidual) != 0;

    const wr::WarmModelSnapshot* s1_init_model = nullptr;
    if (s1_sel != 0) {
      if (s1_sel > s1_models.size() || !s1_models[s1_sel - 1].Valid()) {
        return false;
      }
      s1_init_model = &s1_models[s1_sel - 1];
    }

    bulk::Models md{};
    joint::Tables tables(/*graph=*/false, bi, stage1 ? 1 : 2, nullptr);
    auto patches = joint::MakeStream();
    Words residual;
    const uint8_t* res_data = nullptr;
    size_t res_bytes = 0;
    std::unique_ptr<wr::WarmResidualStream> res_stream;
    std::unique_ptr<WarmResContext> res_ctx;
    size_t cursor = 0;
    if (rc.DecodeBit(md.has_residual)) {
      const auto words = DecGamma(rc, md.residual_words);
      const auto bytes = DecGamma(rc, md.residual_len);
      residual.resize(words + 5);
      if (bytes > size_t(end - data)) return false;
      if (mode & 2) {
        res_data = data;
        res_bytes = bytes;
        if (!warm_residual) {
          res_stream = std::make_unique<wr::WarmResidualStream>(
              residual, res_data, res_bytes, nullptr, wr::kFamNone,
              wr::AgePolicy::kCarry);
          res_ctx = std::make_unique<WarmResContext>();
        }
      } else {
        size_t got = residual.size() * 4;
        if (arixv_decode(data, bytes, residual.data(), &got, nullptr) !=
                ARIXV_STATUS_OK ||
            got != residual.size() * 4) {
          return false;
        }
      }
      data += bytes;
    }

    // If warm-root mode is active, the remaining bytes [data, end) hold the
    // single continuous root stream for all ARX2 roots in this block!
    std::unique_ptr<wr::WarmRootDecoder> root_dec;
    if (wire_root_mode != 0) {
      const wr::RootCodecConfig rcfg =
          ConfigForWireMode(wire_root_mode, override_policy);
      root_dec = std::make_unique<wr::WarmRootDecoder>(
          data, static_cast<size_t>(end - data), rcfg, s1_init_model,
          use_s1_bases ? s1_bases.data() : nullptr,
          use_s1_bases ? s1_bases.size() : 0, pub_s1_m, pub_fams, pub_s1_b);
      data = end;
    }

    wr::WarmModelSnapshot local_first_root_model;
    bool have_first_root = false;

    own.resize(sizes.size());
    scans.resize(own.size());
    const uint32_t ns = static_cast<uint32_t>(shared.size());
    auto at = [&](uint32_t g) -> const bulk::Member& {
      return g < ns ? shared[g] : own[g - ns];
    };
    joint::Patches p;

    for (uint32_t j = 0; j < own.size(); ++j) {
      const uint32_t g = ns + j;
      auto& m = own[j];
      uint8_t* out = outs[j];
      m.bytes = out;
      m.size = sizes[j];
      if (!m.size) continue;
      if (g && rc.DecodeBit(md.dup)) {
        const auto d = DecGamma(rc, md.dup_dist);
        if (d > g || at(g - d).size != m.size) return false;
        std::memcpy(out, at(g - d).bytes, m.size);
        m.kind = ft::kDup;
        continue;
      }
      if (m.size < 20 || m.size % 4 || !rc.DecodeBit(md.delta)) {
        const bool want_local_for_res =
            warm_residual && !s1_init_model && j == 0;
        if (root_dec) {
          if (!root_dec->DecodeNext(out, m.size)) return false;
          if (want_local_for_res) {
            local_first_root_model =
                root_dec->SnapshotCurrentModel(wr::kFamExtAll);
            have_first_root = local_first_root_model.Valid();
          }
        } else {
          const auto abytes = DecGamma(rc, md.arx2_len);
          if (abytes > size_t(end - data)) return false;
          if (pub_s1_m || pub_s1_b || want_local_for_res) {
            wr::WarmModelSnapshot sm;
            wr::V1SharedBase vb;
            if (!wr::DecodeSingleArx2WithPublish(
                    data, abytes, out, m.size, pub_s1_m || want_local_for_res,
                    want_local_for_res ? wr::kFamExtAll : pub_fams, pub_s1_b,
                    &sm, &vb)) {
              return false;
            }
            if (want_local_for_res && sm.Valid()) {
              local_first_root_model = std::move(sm);
              have_first_root = true;
            } else if (pub_s1_m && sm.Valid()) {
              s1_model_out = std::move(sm);
            }
            if (pub_s1_b && vb.valid) s1_bases_out.push_back(std::move(vb));
          } else {
            size_t got = m.size;
            if (arixv_decode(data, abytes, out, &got, nullptr) !=
                    ARIXV_STATUS_OK ||
                got != m.size) {
              return false;
            }
          }
          data += abytes;
        }
        m.kind = ft::kArx2;
        continue;
      }

      m.kind = ft::kDelta;
      const auto nb = DecGamma(rc, md.num_bases);
      if (!nb || nb > kMaxBases) return false;
      rctx::MemberView v;
      v.order = rctx::Order::kMember;
      v.block = bi;
      v.member = first + j;
      v.body_words = static_cast<uint32_t>(m.size / 4 - 5);
      rctx::BaseView bases[kMaxBases];
      v.bases = bases;
      v.num_bases = nb;
      for (uint32_t i = 0; i < nb; ++i) {
        const auto d = DecGamma(rc, md.base_dist);
        if (!d || d > g) return false;
        const auto key = g - d;
        if (key >= ns) EnsureScanned(&own[key - ns], &scans[key - ns]);
        const auto& b = at(key);
        if (!b.indexed) return false;
        bases[i] = {key < ns ? key : first + key - ns,
                    key < ns,
                    true,
                    reinterpret_cast<const uint32_t*>(b.bytes) + 5,
                    static_cast<uint32_t>(b.size / 4 - 5),
                    b.ids,
                    b.nids,
                    nullptr,
                    b.max_id + 1};
      }
      const auto* h = bases[0].body - 5;
      std::memcpy(v.header, h, 20);
      if (!rc.DecodeBit(md.same_hdr)) {
        for (int i : {1, 2, 4}) v.header[i] = DecFull(rc, md.hdr_word);
      }
      const int32_t delta = UnZigZag(DecFull(rc, md.bound_delta));
      v.header[3] += static_cast<uint32_t>(delta);
      std::memcpy(out, v.header, 20);
      auto* body = reinterpret_cast<uint32_t*>(out) + 5;
      std::vector<Words> maps;
      if (!tables.Decode(rc, v, delta, maps)) return false;
      uint32_t expected[kMaxBases] = {};
      uint32_t slot = 0, prev = 0, literals = 0;
      std::vector<rctx::SpanView> spans;
      std::vector<std::pair<uint32_t, uint32_t>> ranges;
      for (uint32_t pos = 0; pos < v.body_words;) {
        prev = rc.DecodeBit(md.span_is_copy[prev]);
        if (prev && nb > 1 && rc.DecodeBit(md.switch_base)) {
          slot = DecU32(rc, md.base_slot);
        }
        const auto count = DecGamma(rc, md.span_len[prev]);
        if (slot >= nb || !count || count > v.body_words - pos) return false;
        if (!prev) {
          spans.push_back({false, false, pos, count});
          literals += count;
        } else {
          auto src = expected[slot];
          if (!rc.DecodeBit(md.src_is_expected)) {
            src += static_cast<uint32_t>(UnZigZag(DecFull(rc, md.src_delta)));
          }
          const auto& b = bases[slot];
          if (uint64_t(src) + count > b.body_words) return false;
          expected[slot] = src + count;
          auto* dst = body + pos;
          std::memcpy(dst, b.body + src, 4ull * count);
          const auto& map = maps[slot];
          uint32_t ib = 0, ie = 0;
          if (b.num_ids) {
            ib = static_cast<uint32_t>(
                std::lower_bound(b.ids, b.ids + b.num_ids, src) - b.ids);
            ie = ib;
            while (ie < b.num_ids && b.ids[ie] < src + count) {
              auto& word = dst[b.ids[ie++] - src];
              if (!map.empty()) word = map[word];
            }
          }
          joint::Copy c{v.member, nb,
                        slot,     b.key,
                        count,    reinterpret_cast<const uint8_t*>(b.body + src),
                        b.ids,    b.map_size - 1,
                        map,      src,
                        ib,       ie};
          p.offsets.clear();
          p.values.clear();
          if (!patches->Decode(rc, c, p)) return false;
          for (size_t i = 0; i < p.offsets.size(); ++i) {
            dst[p.offsets[i]] = p.values[i];
          }
          spans.push_back({true, true, pos, count, slot, src, dst});
          ranges.emplace_back(ib, ie);
        }
        pos += count;
      }
      v.spans = spans.data();
      v.num_spans = spans.size();
      size_t read = cursor + 5;
      if (literals && (mode & 2)) {
        if (!res_stream) {
          const wr::WarmModelSnapshot* init_r =
              s1_init_model ? s1_init_model
                            : (have_first_root ? &local_first_root_model
                                               : nullptr);
          res_stream = std::make_unique<wr::WarmResidualStream>(
              residual, res_data, res_bytes, init_r, wr::kFamExtAll,
              wr::AgePolicy::kCarry);
          res_ctx = std::make_unique<WarmResContext>();
        }
        if (!res_ctx->MemberData(*res_stream, v, cursor)) return false;
      } else {
        cursor += literals;
      }
      size_t k = 0;
      auto& ids = scans[j].ids;
      for (const auto& sp : spans) {
        if (sp.copy) {
          const auto r = ranges[k++];
          InheritIds(bases[sp.slot].ids, r.first, r.second, sp.src, sp.at,
                     reinterpret_cast<const uint8_t*>(sp.words), &ids,
                     &m.max_id);
        } else {
          if (read + sp.len > residual.size()) return false;
          std::memcpy(body + sp.at, residual.data() + read, 4ull * sp.len);
          read += sp.len;
          ScanRange(out + 20, sp.at, sp.len, &ids, &m.max_id);
        }
      }
      m.scanned = m.indexed = true;
      m.ids = ids.data();
      m.nids = static_cast<uint32_t>(ids.size());
      tables.Finish(v, m.max_id);
    }

    if (root_dec) {
      if (!root_dec->Finish()) return false;
      if (pub_s1_m) s1_model_out = root_dec->TakeFinalModel();
      if (pub_s1_b) {
        for (auto& vb : root_dec->TakeOwnBases()) {
          if (vb.valid) s1_bases_out.push_back(std::move(vb));
        }
      }
    }
    if (pub_s1_delta_b) {
      for (uint32_t j = 0; j < own.size(); ++j) {
        if (own[j].kind != ft::kDelta) continue;
        wr::V1SharedBase vb;
        if (wr::BuildV1BaseFromModule(outs[j], sizes[j], false, &vb)) {
          s1_bases_out.push_back(std::move(vb));
        }
      }
    }
    return data == end && !rc.exhausted() && rc.consumed_size() == n &&
           cursor == (residual.empty() ? 0 : residual.size() - 5) &&
           (!res_stream || res_stream->Finish());
  }
};

}  // namespace

bool DecodeWarmPackWithPool(const Bytes& bytes, WorkerPool& pool,
                            std::vector<Bytes>& out,
                            const Policy* override_policy,
                            DecodeTimings* timings) {
  const auto t0 = Clock::now();
  WarmDirectory d;
  if (!InspectWarm(bytes, d)) return false;
  std::vector<DecodeJob> jobs(d.order.size());
  uint32_t first = 0;
  size_t off = d.offset;
  for (uint32_t i = 0; i < jobs.size(); ++i) {
    auto& j = jobs[i];
    j.bi = i;
    j.first = first;
    j.stage1 = i < d.s1;
    j.pack_codec = d.codec;
    j.data = bytes.data() + off;
    j.len = d.lengths[i];
    off += j.len;
    for (uint32_t module : d.order[i]) {
      ++first;
      j.sizes.push_back(d.sizes[module]);
      j.outs.push_back(out[module].data());
    }
  }
  if (off != bytes.size()) return false;

  std::vector<bulk::Member> shared;
  std::vector<wr::WarmModelSnapshot> s1_models(d.s1);
  std::vector<wr::V1SharedBase> s1_bases;
  std::atomic<bool> ok{true};

  auto run = [&](size_t i) {
    auto& j = jobs[i];
    if (d.stored[i]) {
      j.scans.resize(j.sizes.size());
      for (size_t k = 0; k < j.sizes.size(); ++k) {
        const auto n = j.sizes[k];
        if (n) std::memcpy(j.outs[k], j.data, n);
        j.data += n;
        j.own.push_back({j.outs[k], n});
        j.own.back().kind = ft::kStored;
      }
    } else {
      uint8_t mode = 0, meta = 0;
      if (d.magic3 == 'K' || d.magic3 == 'W') {
        if (!j.len) {
          ok = false;
          return;
        }
        mode = *j.data++;
        --j.len;
        if (mode & kBlockHasRootMeta) {
          if (!j.len) {
            ok = false;
            return;
          }
          meta = *j.data++;
          --j.len;
        }
      }
      if (!j.Run(mode, meta, shared, s1_models, s1_bases, override_policy)) {
        ok = false;
        return;
      }
    }
    if (j.stage1) {
      for (size_t k = 0; k < j.own.size(); ++k) {
        bulk::PublishStage1(&j.own[k], &j.scans[k]);
      }
    }
  };

  const auto ts1 = Clock::now();
  pool.Run(d.s1, run);
  const auto ts1_end = Clock::now();
  if (!ok) return false;

  size_t s1_model_mem = 0, s1_base_mem = 0;
  for (size_t i = 0; i < d.s1; ++i) {
    shared.insert(shared.end(), jobs[i].own.begin(), jobs[i].own.end());
    if (jobs[i].s1_model_out.Valid()) {
      s1_model_mem += jobs[i].s1_model_out.MemoryBytes();
      s1_models[i] = std::move(jobs[i].s1_model_out);
    }
    for (auto& vb : jobs[i].s1_bases_out) {
      s1_base_mem += vb.MemoryBytes();
      s1_bases.push_back(std::move(vb));
    }
  }
  const auto tpub_end = Clock::now();

  pool.Run(jobs.size() - d.s1, [&](size_t i) { run(i + d.s1); });
  const auto t_end = Clock::now();

  if (timings) {
    timings->total_ms =
        std::chrono::duration<double, std::milli>(t_end - t0).count();
    timings->stage1_ms =
        std::chrono::duration<double, std::milli>(ts1_end - ts1).count();
    timings->publish_ms =
        std::chrono::duration<double, std::milli>(tpub_end - ts1_end).count();
    timings->stage2_ms =
        std::chrono::duration<double, std::milli>(t_end - tpub_end).count();
    timings->s1_model_mem_bytes = s1_model_mem;
    timings->s1_base_mem_bytes = s1_base_mem;
  }
  return ok;
}

bool DecodeWarmPack(const Bytes& bytes, unsigned workers,
                    std::vector<Bytes>& out, const Policy* override_policy,
                    DecodeTimings* timings) {
  WorkerPool pool(workers);
  return DecodeWarmPackWithPool(bytes, pool, out, override_policy, timings);
}

// ---------------------------------------------------------------------------
// Global Oracles (non-parallel upper bounds)
// ---------------------------------------------------------------------------
bool EvaluateGlobalOracles(const Trace& trace, OracleReport* report) {
  *report = {};
  std::vector<pk::ModuleView> roots;
  for (const auto& m : trace.members) {
    if (m.kind == Kind::kArx2) {
      roots.push_back(
          {trace.modules[m.module].data(), trace.modules[m.module].size()});
      report->standalone_root_bytes += m.arx2_bytes;
    }
  }
  report->num_roots = static_cast<uint32_t>(roots.size());
  if (roots.empty()) return true;

  wr::RootCodecConfig c;
  c.mode = wr::RootCodecMode::kWarmStat;
  c.families = wr::kFamV1;
  if (!wr::RunGlobalRootOracle(roots.data(), roots.size(), c,
                               &report->global_warm_v1_bytes)) {
    return false;
  }

  c.families = wr::kFamExtAll;
  if (!wr::RunGlobalRootOracle(roots.data(), roots.size(), c,
                               &report->global_warm_ext_bytes)) {
    return false;
  }

  c.mode = wr::RootCodecMode::kV1;
  c.families = wr::kFamV1;
  wr::RootEncodeStats st{};
  if (!wr::RunGlobalRootOracle(roots.data(), roots.size(), c,
                               &report->global_v1_bytes, &st)) {
    return false;
  }
  report->v1_plan_ms = st.plan_ms;
  report->v1_copied_insts = st.copied_insts;
  report->v1_total_insts = st.total_insts;

  c.families = wr::kFamExtAll;
  if (!wr::RunGlobalRootOracle(roots.data(), roots.size(), c,
                               &report->global_v1_ext_bytes)) {
    return false;
  }
  return true;
}

}  // namespace arixv_trace::warm_root
