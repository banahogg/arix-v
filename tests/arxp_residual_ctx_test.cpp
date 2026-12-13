// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: tests for the residual-context experiments
// (tools/research/arxp_residual_ctx.h,
// docs/development/arxp-residual-context.md).
//
//   arxp_residual_ctx_test --golden-dir tests/golden [--trace FILE.arxt ...]
//
// On the v2 golden packs, synthetic variant families (P=1/4/8, with and
// without stage-1 chains) and any traces given:
//   - baseline: the re-encoded residual equals the trace's oracle costs, and
//     the null policy reproduces it (no context, replay == baseline) in
//     both decode orders;
//   - every policy frames: the model parses the injected stream with exactly
//     the injected instructions more, nothing is rejected, and the net
//     identity (saving - signalling - framing) holds;
//   - the upfront order offers nothing without stage-1 bases (P=1);
//   - causality: every policy input up to member k is unchanged when
//     everything the decoder has not seen at member k (under that order) is
//     scrambled; a deliberate leak of literal words is detected;
//   - determinism: two runs give identical scores.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "arixv/arixv.h"
#include "arxp_residual_ctx.h"
#include "arxp_trace.h"
#include "pack.h"
#include "test_util.h"

namespace {

namespace tr = arixv_trace;
namespace rc = arixv_trace::rctx;
namespace pk = arixv::pack;
using Bytes = std::vector<uint8_t>;

Bytes ReadFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  CHECK(static_cast<bool>(f));
  return Bytes(std::istreambuf_iterator<char>(f),
               std::istreambuf_iterator<char>());
}

// ---- Synthetic variant families (as in arxp_trace_test) ----------------------------
uint32_t Op(uint16_t opcode, uint16_t words) {
  return (static_cast<uint32_t>(words) << 16) | opcode;
}

// Neither partial declarations nor words inside one are context. A
// literal span resets framing, so the following complete copy is usable.
void CheckSplitDeclaration() {
  struct Sink : rc::ContextSink {
    unsigned count = 0;
    void Walked(uint64_t) override {}
    void Add(uint32_t before, const uint32_t* words, uint32_t n) override {
      CHECK(before == 2 && n == 2 && words[1] == 42);
      ++count;
    }
  } sink;
  const uint32_t head[] = {Op(30, 65535)};
  const uint32_t inside[] = {Op(19, 2), 17};
  const uint32_t after[] = {Op(19, 2), 42};
  const rc::SpanView spans[] = {{true, true, 0, 1, 0, 0, head},
                                {true, true, 1, 2, 0, 0, inside},
                                {false, false, 3, 1},
                                {true, true, 4, 2, 0, 0, after}};
  rc::MemberView m;
  m.spans = spans;
  m.num_spans = 4;
  m.body_words = 6;
  rc::MakePolicy("decl-dedup")->Context(m, sink);
  CHECK(sink.count == 1);
}

struct Rng {
  uint64_t x;
  uint32_t Next() {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return static_cast<uint32_t>(x >> 32);
  }
  uint32_t Below(uint32_t n) { return Next() % n; }
};

Bytes Variant(uint32_t family, uint32_t variant) {
  Rng shape{0x9e3779b97f4a7c15ull + family * 7919ull};
  Rng var{0xc2b2ae3d27d4eb4full + family * 104729ull + variant * 31ull};
  std::vector<uint32_t> b;
  uint32_t next = 1;
  const uint32_t t_void = next++, t_fn = next++, t_f32 = next++, t_ptr = next++;
  b.insert(b.end(), {Op(17, 2), 1});
  b.insert(b.end(), {Op(14, 3), 0, 1});
  b.insert(b.end(), {Op(19, 2), t_void});
  b.insert(b.end(), {Op(33, 3), t_fn, t_void});
  b.insert(b.end(), {Op(22, 3), t_f32, 32});
  b.insert(b.end(), {Op(32, 4), t_ptr, 1, t_f32});
  std::vector<uint32_t> vars, values;
  for (int i = 0; i < 4; ++i) {
    vars.push_back(next);
    b.insert(b.end(), {Op(59, 4), t_ptr, next++, 1});
  }
  for (int i = 0; i < 8; ++i) {
    uint32_t c = 0x3f800000u + shape.Below(1000);
    if (var.Below(16) == 0) c += 1 + var.Below(50);
    values.push_back(next);
    b.insert(b.end(), {Op(43, 4), t_f32, next++, c});
  }
  // Extra types only some variants declare: literal spans in the globals.
  if (var.Below(3) == 0) b.insert(b.end(), {Op(23, 4), next++, t_f32, 4});
  next += variant % 3;
  const uint32_t fn = next++;
  b.insert(b.end(), {Op(54, 5), t_void, fn, 0, t_fn});
  b.insert(b.end(), {Op(248, 2), next++});
  const uint32_t n = 60 + shape.Below(40);
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t kind = shape.Below(4);
    if (var.Below(12) == 0) {
      const uint32_t a = values[var.Below(static_cast<uint32_t>(values.size()))];
      values.push_back(next);
      b.insert(b.end(), {Op(127, 4), t_f32, next++, a});
    }
    if (kind == 0) {
      const uint32_t v = vars[shape.Below(4)];
      values.push_back(next);
      b.insert(b.end(), {Op(61, 4), t_f32, next++, v});
    } else {
      const uint32_t sz = static_cast<uint32_t>(values.size());
      uint32_t x = values[sz - 1 - shape.Below(std::min<uint32_t>(sz, 6))];
      uint32_t y = values[sz - 1 - shape.Below(std::min<uint32_t>(sz, 12))];
      if (var.Below(10) == 0) y = values[var.Below(sz)];
      values.push_back(next);
      b.insert(b.end(), {Op(kind == 1 ? 129 : 133, 5), t_f32, next++, x, y});
    }
  }
  b.insert(b.end(), {Op(253, 1), Op(56, 1)});
  Bytes out;
  auto put = [&](uint32_t w) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(w >> (8 * i)));
  };
  put(0x07230203u);
  put(0x00010300u);
  put(0);
  put(next);
  put(0);
  for (uint32_t w : b) put(w);
  return out;
}

Bytes Encode(uint32_t families, uint32_t variants, uint32_t par,
             uint32_t chains) {
  std::vector<Bytes> mods;
  for (uint32_t f = 0; f < families; ++f) {
    for (uint32_t k = 0; k < variants; ++k) mods.push_back(Variant(f, k));
  }
  std::vector<pk::ModuleView> views;
  for (const Bytes& m : mods) views.push_back({m.data(), m.size()});
  pk::EncodeParams p;
  p.bulk = pk::kBulkOnly;
  p.parallelism = par;
  p.stage1_chains = chains;
  if (chains) p.latency_budget_pct = 400;
  Bytes out;
  CHECK(pk::Encode(views.data(), views.size(), p, &out, nullptr) ==
        ARIXV_STATUS_OK);
  return out;
}

tr::Trace MustTrace(const Bytes& pack, const char* what) {
  tr::Trace t;
  std::string err;
  if (!tr::ParsePack(pack.data(), pack.size(), &t, &err) ||
      !tr::ComputeOracle(&t, true, &err)) {
    std::fprintf(stderr, "%s: %s\n", what, err.c_str());
    CHECK(false);
  }
  return t;
}

// ---- Recording policy ------------------------------------------------------------------
uint64_t Fnv(uint64_t h, const void* p, size_t n) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
  return h;
}

// Hashes every input of each Context call (and what it adds), then runs the
// inner policy, so the log covers both inputs and outputs.
class Recorder : public rc::ContextPolicy {
 public:
  struct Call {
    uint32_t block, member;
    uint64_t hash;
  };
  std::vector<Call> calls;
  explicit Recorder(std::unique_ptr<rc::ContextPolicy> inner)
      : inner_(std::move(inner)) {}
  std::string Name() const override { return "rec:" + inner_->Name(); }
  void BeginBlock(uint32_t b) override { inner_->BeginBlock(b); }
  void Context(const rc::MemberView& m, rc::ContextSink& out) override {
    uint64_t h = 0xcbf29ce484222325ull;
    auto put = [&](uint64_t v) { h = Fnv(h, &v, sizeof v); };
    put(m.block);
    put(m.member);
    put(static_cast<uint64_t>(m.order));
    h = Fnv(h, m.header, sizeof m.header);
    put(m.body_words);
    for (size_t s = 0; s < m.num_spans; ++s) {
      const rc::SpanView& sp = m.spans[s];
      put((uint64_t{sp.copy} << 1) | sp.available);
      put(sp.at);
      put(sp.len);
      put(sp.slot);
      put(sp.src);
      put(sp.words != nullptr);
      if (sp.words) h = Fnv(h, sp.words, 4 * size_t{sp.len});
    }
    for (size_t i = 0; i < m.num_bases; ++i) {
      const rc::BaseView& b = m.bases[i];
      put(b.key);
      put((uint64_t{b.shared} << 1) | b.available);
      put(b.body_words);
      if (b.body) h = Fnv(h, b.body, 4 * size_t{b.body_words});
      if (b.ids) h = Fnv(h, b.ids, 4 * size_t{b.num_ids});
      put(b.map_size);
      if (b.map) h = Fnv(h, b.map, 4 * size_t{b.map_size});
    }
    struct Tee : rc::ContextSink {
      rc::ContextSink* out;
      uint64_t* h;
      void Add(uint32_t before, const uint32_t* w, uint32_t n) override {
        *h = Fnv(*h, &before, sizeof before);
        *h = Fnv(*h, w, 4 * size_t{n});
        out->Add(before, w, n);
      }
      void Walked(uint64_t n) override { out->Walked(n); }
    } tee;
    tee.out = &out;
    tee.h = &h;
    inner_->Context(m, tee);
    calls.push_back({m.block, m.member, h});
  }

 private:
  std::unique_ptr<rc::ContextPolicy> inner_;
};

rc::ContextScore Run(const tr::Trace& t, rc::ContextPolicy& p, rc::Order o,
                     bool leak = false) {
  rc::ScoreOptions opts;
  opts.order = o;
  opts.leak_literals_for_test = leak;
  rc::ContextScore s;
  std::string err;
  if (!rc::ScoreResidualContext(t, p, opts, &s, &err)) {
    std::fprintf(stderr, "score: %s\n", err.c_str());
    CHECK(false);
  }
  return s;
}

// Scrambles everything the decoder has not seen when it reaches member k's
// residual under `order`: literal words of member k and of every later
// member of its block, every non-shared member outside the block (and,
// upfront, every copy from an in-block base), all residual words, and the
// oracle's module costs.
void Scramble(tr::Trace* u, uint32_t k, rc::Order order) {
  const tr::Member& mk = u->members[k];
  const tr::Block& blk = u->blocks[mk.block];
  for (uint32_t mi = 0; mi < u->members.size(); ++mi) {
    tr::Member& m = u->members[mi];
    if (m.size < 20) continue;
    uint32_t* body = reinterpret_cast<uint32_t*>(u->modules[m.module].data()) + 5;
    const uint32_t words = static_cast<uint32_t>(m.size / 4 - 5);
    const bool shared = blk.stage == 2 && u->blocks[m.block].stage == 1;
    if (shared) continue;
    if (m.block != mk.block) {
      for (uint32_t w = 0; w < words; ++w) body[w] ^= 0x9e3779b9u;
      continue;
    }
    if (order == rc::Order::kMember && mi < k) continue;
    // Keep only the copy spans the decoder has applied.
    std::vector<uint8_t> keep(words, 0);
    if (m.kind == tr::Kind::kDelta && (order == rc::Order::kUpfront || mi == k)) {
      for (uint32_t s = m.first_span; s < m.first_span + m.num_spans; ++s) {
        const tr::Span& sp = u->spans[s];
        if (!sp.copy) continue;
        if (order == rc::Order::kUpfront &&
            !u->bases[m.first_base + sp.slot].shared) {
          continue;
        }
        std::fill(keep.begin() + sp.at, keep.begin() + sp.at + sp.len, 1);
      }
    }
    for (uint32_t w = 0; w < words; ++w) {
      if (!keep[w]) body[w] ^= 0x5bd1e995u;
    }
  }
  for (auto& r : u->residuals) {
    for (uint32_t& w : r) w ^= 0x1234567u;
  }
  for (auto& v : u->oracle.module_inst_bits) std::fill(v.begin(), v.end(), 7.0);
}

// Every policy input at members up to k of k's block is unchanged by
// scrambling what the decoder has not seen.
bool CausalAt(const tr::Trace& t, const std::string& policy, rc::Order o,
              uint32_t call, bool leak) {
  Recorder ref(rc::MakePolicy(policy));
  Run(t, ref, o, leak);
  CHECK(call < ref.calls.size());
  const uint32_t k = ref.calls[call].member;
  tr::Trace u = t;
  Scramble(&u, k, o);
  // Scrambled residual words make the baseline differ from the trace's
  // oracle; that is fine here, only policy inputs are compared.
  Recorder mut(rc::MakePolicy(policy));
  Run(u, mut, o, leak);
  CHECK(mut.calls.size() == ref.calls.size());
  for (size_t i = 0; i <= call; ++i) {
    if (ref.calls[i].block != t.members[k].block) continue;
    if (ref.calls[i].hash != mut.calls[i].hash) return false;
  }
  return true;
}

// Determinism: identical counts and choices; costs equal up to the cost
// accumulator's rounding, which depends on what the process encoded before.
bool Near(double a, double b) {
  return std::fabs(a - b) <= 1e-3 + 1e-9 * std::fabs(a);
}
bool SameScore(const rc::ContextScore& a, const rc::ContextScore& b) {
  if (a.per_block.size() != b.per_block.size()) return false;
  for (size_t i = 0; i < a.per_block.size(); ++i) {
    const rc::BlockScore& x = a.per_block[i];
    const rc::BlockScore& y = b.per_block[i];
    if (x.injected_insts != y.injected_insts ||
        x.injected_words != y.injected_words || x.walked != y.walked ||
        x.dropped != y.dropped || !Near(x.baseline_bits, y.baseline_bits) ||
        !Near(x.replay_bits, y.replay_bits) || x.gamma_bits != y.gamma_bits ||
        x.varint_bytes != y.varint_bytes) {
      return false;
    }
  }
  return a.blocks_chosen == b.blocks_chosen &&
         a.blocks_better == b.blocks_better && a.blocks_worse == b.blocks_worse &&
         Near(a.net_bytes * 8, b.net_bytes * 8);
}

struct Totals {
  uint64_t traces = 0, blocks = 0, injected = 0, upfront_injected = 0,
           causal_checks = 0, leaks_detected = 0;
} g;

void CheckTrace(const tr::Trace& t, const char* what) {
  ++g.traces;
  bool has_shared = false;
  for (const tr::Base& b : t.bases) has_shared |= b.shared;
  for (rc::Order o : {rc::Order::kMember, rc::Order::kUpfront}) {
    // Baseline reconciliation.
    auto null = rc::MakeNullPolicy();
    const rc::ContextScore n = Run(t, *null, o);
    CHECK(n.baseline_matches_trace);
    CHECK(n.baseline_reproduced);
    CHECK(n.injected_insts == 0 && n.parse_mismatches == 0);
    CHECK(std::fabs(n.coding_saving_bytes) < 1e-3);
    CHECK(n.blocks_chosen == 0 && n.chosen_saving_bytes == 0);
    g.blocks += n.blocks;
    for (const std::string& name : rc::DefaultPolicyNames()) {
      auto p = rc::MakePolicy(name);
      CHECK(p && p->Name() == name);
      const rc::ContextScore s = Run(t, *p, o);
      if (s.parse_mismatches || s.rejected || !s.baseline_matches_trace) {
        std::fprintf(stderr, "%s %s/%s: mismatches %u rejected %llu\n", what,
                     name.c_str(), rc::OrderName(o), s.parse_mismatches,
                     static_cast<unsigned long long>(s.rejected));
        CHECK(false);
      }
      CHECK(s.blocks == n.blocks);
      // Equal up to the cost accumulator's rounding (see Tol()).
      CHECK(std::fabs(s.baseline_bits - n.baseline_bits) <
            1e-3 + 1e-9 * n.baseline_bits);
      CHECK(s.chosen_saving_bytes >= 0);
      CHECK(s.blocks_chosen <= s.blocks);
      CHECK(s.mode_signal_bits == s.blocks);
      const double net = s.chosen_saving_bytes - s.mode_signal_bits / 8 -
                         s.gamma_bits / 8 - static_cast<double>(s.varint_bytes) -
                         s.selector_bytes;
      CHECK(std::fabs(net - s.net_bytes) < 1e-9);
      double per = 0;
      for (const rc::BlockScore& b : s.per_block) per += b.baseline_bits - b.replay_bits;
      CHECK(std::fabs(per / 8 - s.coding_saving_bytes) < 1e-3);
      if (s.injected_insts == 0) CHECK(std::fabs(s.coding_saving_bytes) < 1e-3);
      if (o == rc::Order::kMember) g.injected += s.injected_insts;
      if (o == rc::Order::kUpfront) {
        g.upfront_injected += s.injected_insts;
        // Without stage-1 bases nothing is available before the residual.
        if (!has_shared) CHECK(s.injected_insts == 0);
      }
      // Determinism.
      auto p2 = rc::MakePolicy(name);
      CHECK(SameScore(s, Run(t, *p2, o)));
    }
    // Causality at three members.
    Recorder probe(rc::MakeNullPolicy());
    Run(t, probe, o);
    const size_t calls = probe.calls.size();
    if (calls == 0) continue;
    for (size_t c : {size_t{0}, calls / 2, calls - 1}) {
      for (const char* name :
           {"copied-all", "decl", "base-decl+base-gap", "window4"}) {
        if (!CausalAt(t, name, o, static_cast<uint32_t>(c), false)) {
          std::fprintf(stderr, "%s %s/%s: inputs at call %zu depend on data "
                       "the decoder has not seen\n", what, name,
                       rc::OrderName(o), c);
          CHECK(false);
        }
        ++g.causal_checks;
      }
    }
  }
}

// The leak must be caught: the recorder hashes literal words only when the
// views carry them.
void CheckLeakDetected(const tr::Trace& t) {
  Recorder probe(rc::MakeNullPolicy());
  Run(t, probe, rc::Order::kMember);
  CHECK(!probe.calls.empty());
  // With the leak the recorder hashes literal span words (the views carry
  // them); scrambling them must change the hash at the cut member.
  CHECK(!CausalAt(t, "null", rc::Order::kMember, 0, true));
  ++g.leaks_detected;
}

}  // namespace

int main(int argc, char** argv) {
  std::string golden;
  std::vector<std::string> traces;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--golden-dir" && i + 1 < argc) {
      golden = argv[++i];
    } else if (a == "--trace" && i + 1 < argc) {
      traces.push_back(argv[++i]);
    } else {
      std::fprintf(stderr,
                   "usage: arxp_residual_ctx_test --golden-dir DIR "
                   "[--trace FILE.arxt]...\n");
      return 2;
    }
  }
  setenv("ARIXV_STATS", "1", 1);
  CheckSplitDeclaration();
  if (!golden.empty()) {
    for (const char* name :
         {"09_bulk_solid.arxp", "10_bulk_two_stage.arxp", "11_bulk_mixed.arxp",
          "12_bulk_stored_noise.arxp", "13_bulk_stage1_chains.arxp"}) {
      CheckTrace(MustTrace(ReadFile(golden + "/pack/" + name), name), name);
    }
  }
  struct Case {
    uint32_t families, variants, par, chains;
  };
  bool leak_checked = false;
  for (const Case c : {Case{3, 8, 1, 0}, Case{3, 8, 4, 0}, Case{3, 8, 8, 0},
                       Case{3, 8, 8, 2}}) {
    char what[64];
    std::snprintf(what, sizeof what, "synthetic P=%u chains=%u", c.par, c.chains);
    const tr::Trace t = MustTrace(Encode(c.families, c.variants, c.par, c.chains),
                                  what);
    CheckTrace(t, what);
    if (!leak_checked) {
      CheckLeakDetected(t);
      leak_checked = true;
    }
  }
  for (const std::string& p : traces) {
    const Bytes data = ReadFile(p);
    tr::Trace t;
    std::string err;
    CHECK(tr::Deserialize(data.data(), data.size(), &t, &err));
    CheckTrace(t, p.c_str());
  }
  CHECK(g.blocks > 0 && g.injected > 0 && g.upfront_injected > 0);
  CHECK(g.leaks_detected == 1);
  std::printf("arxp_residual_ctx_test: ok (%llu traces, %llu residual blocks, "
              "%llu context instructions member order, %llu upfront, %llu "
              "causality checks)\n",
              static_cast<unsigned long long>(g.traces),
              static_cast<unsigned long long>(g.blocks),
              static_cast<unsigned long long>(g.injected),
              static_cast<unsigned long long>(g.upfront_injected),
              static_cast<unsigned long long>(g.causal_checks));
  return 0;
}
