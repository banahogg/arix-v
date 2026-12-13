// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: tests for the ARXP v2 decision-trace library
// (tools/research/arxp_trace.h, docs/development/arxp-trace.md).
//
//   arxp_trace_test --golden-dir tests/golden [--pack FILE.arxp ...]
//
// Checks, on the committed v2 golden packs, synthetic variant families and
// any extra packs given:
//   - the trace reader reproduces every module (ParsePack compares with
//     arixv_pack_decode);
//   - reconciliation: re-encoding the symbol log gives the pack's command
//     streams byte for byte, symbol costs repeat exactly, and the byte
//     accounting covers the pack;
//   - determinism: two encodes give identical traces and files, and a
//     serialized trace reloads to the same records;
//   - replay: the null patch predictor reproduces the baseline patch cost
//     exactly; ID sites agree with the patch records; every experiment runs;
//   - malformed traces and v1 packs are rejected.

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
#include "arxp_trace.h"
#include "pack.h"
#include "test_util.h"

namespace {

namespace tr = arixv_trace;
namespace pk = arixv::pack;
using Bytes = std::vector<uint8_t>;

Bytes ReadFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  CHECK(static_cast<bool>(f));
  return Bytes(std::istreambuf_iterator<char>(f),
               std::istreambuf_iterator<char>());
}

// ---- Synthetic variant families ----------------------------------------------
uint32_t Op(uint16_t opcode, uint16_t words) {
  return (static_cast<uint32_t>(words) << 16) | opcode;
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

// A shader-like module of `family`: types, constants, input variables and
// one function of arithmetic. Variants of a family share most instructions;
// they shift later IDs (remap runs), retarget a few operands (ID patches),
// change a few constants (literal patches) and insert extra instructions
// (literal spans).
Bytes Variant(uint32_t family, uint32_t variant) {
  Rng shape{0x9e3779b97f4a7c15ull + family * 7919ull};
  Rng var{0xc2b2ae3d27d4eb4full + family * 104729ull + variant * 31ull};
  std::vector<uint32_t> b;
  uint32_t next = 1;
  const uint32_t t_void = next++, t_fn = next++, t_f32 = next++, t_ptr = next++;
  b.insert(b.end(), {Op(17, 2), 1});        // OpCapability Shader
  b.insert(b.end(), {Op(14, 3), 0, 1});     // OpMemoryModel
  b.insert(b.end(), {Op(19, 2), t_void});   // OpTypeVoid
  b.insert(b.end(), {Op(33, 3), t_fn, t_void});
  b.insert(b.end(), {Op(22, 3), t_f32, 32});
  b.insert(b.end(), {Op(32, 4), t_ptr, 1, t_f32});  // Input pointer
  std::vector<uint32_t> vars, values;
  for (int i = 0; i < 4; ++i) {
    vars.push_back(next);
    b.insert(b.end(), {Op(59, 4), t_ptr, next++, 1});  // OpVariable Input
  }
  for (int i = 0; i < 8; ++i) {
    uint32_t c = 0x3f800000u + shape.Below(1000);
    if (var.Below(16) == 0) c += 1 + var.Below(50);  // literal difference
    values.push_back(next);
    b.insert(b.end(), {Op(43, 4), t_f32, next++, c});  // OpConstant
  }
  next += variant % 3;  // later IDs shift: remap runs
  const uint32_t fn = next++;
  b.insert(b.end(), {Op(54, 5), t_void, fn, 0, t_fn});  // OpFunction
  b.insert(b.end(), {Op(248, 2), next++});              // OpLabel
  const uint32_t n = 60 + shape.Below(40);
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t kind = shape.Below(4);
    if (var.Below(24) == 0) {
      // An extra instruction only this variant has.
      const uint32_t a = values[var.Below(static_cast<uint32_t>(values.size()))];
      values.push_back(next);
      b.insert(b.end(), {Op(127, 4), t_f32, next++, a});  // OpFNegate
    }
    if (kind == 0) {
      const uint32_t v = vars[shape.Below(4)];
      values.push_back(next);
      b.insert(b.end(), {Op(61, 4), t_f32, next++, v});  // OpLoad
    } else {
      const uint32_t sz = static_cast<uint32_t>(values.size());
      uint32_t x = values[sz - 1 - shape.Below(std::min<uint32_t>(sz, 6))];
      uint32_t y = values[sz - 1 - shape.Below(std::min<uint32_t>(sz, 12))];
      if (var.Below(10) == 0) y = values[var.Below(sz)];  // retargeted
      values.push_back(next);
      b.insert(b.end(), {Op(kind == 1 ? 129 : 133, 5), t_f32, next++, x, y});
    }
  }
  b.insert(b.end(), {Op(253, 1), Op(56, 1)});  // OpReturn OpFunctionEnd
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

std::vector<Bytes> Families(uint32_t families, uint32_t variants) {
  std::vector<Bytes> v;
  for (uint32_t f = 0; f < families; ++f) {
    for (uint32_t k = 0; k < variants; ++k) v.push_back(Variant(f, k));
  }
  v.push_back(v[1]);  // an exact duplicate
  v.push_back({});    // an empty module
  v.push_back({1, 2, 3, 4, 5, 6, 7});  // not SPIR-V
  return v;
}

Bytes Encode(const std::vector<Bytes>& mods, const pk::EncodeParams& p) {
  std::vector<pk::ModuleView> views;
  for (const Bytes& m : mods) views.push_back({m.data(), m.size()});
  Bytes out;
  CHECK(pk::Encode(views.data(), views.size(), p, &out, nullptr) ==
        ARIXV_STATUS_OK);
  return out;
}

pk::EncodeParams BulkParams(uint32_t par, uint32_t chains = 0) {
  pk::EncodeParams p;
  p.bulk = pk::kBulkOnly;
  p.parallelism = par;
  p.stage1_chains = chains;
  if (chains) p.latency_budget_pct = 400;
  return p;
}

// ---- Checks -------------------------------------------------------------------------
struct Seen {
  uint64_t delta = 0, dup = 0, arx2 = 0, stored = 0, patches = 0,
           id_patches = 0, remaps = 0, literal_spans = 0, shared_bases = 0,
           stage1_delta = 0, later_stage1_delta = 0;
} g_seen;

// Records every input a predictor receives, and predicts with the learned
// map so the scorer's coding path runs too.
class Recorder : public tr::PatchPredictor {
 public:
  std::vector<uint64_t> log;
  size_t predicts = 0;
  size_t predict_at = 0;  // log size after the last Predict
  std::vector<size_t> predict_end;  // log size after each Predict
  const char* Name() const override { return "recorder"; }
  void BeginBlock(uint32_t b) override {
    Put(1, b);
    inner_->BeginBlock(b);
  }
  void BeginMember(const tr::MemberStart& m) override {
    Put(2, m.block, m.member, m.num_bases);
    for (uint32_t i = 0; i < m.num_bases; ++i) Put(3, m.base_members[i]);
    inner_->BeginMember(m);
  }
  size_t Predict(const tr::PatchContext& c, uint32_t* out, size_t max) override {
    Ctx(4, c);
    const size_t n = inner_->Predict(c, out, max);
    for (size_t i = 0; i < n; ++i) Put(5, out[i]);
    predict_end.push_back(log.size());
    return n;
  }
  void Learn(const tr::PatchContext& c, uint32_t actual) override {
    Ctx(6, c);
    Put(7, actual);
    inner_->Learn(c, actual);
  }
  void ObserveSpan(const tr::SpanObservation& o) override {
    Put(8, o.block, o.member, o.base_member);
    Put(9, o.span_in_member, o.slot, o.at, o.len);
    for (size_t i = 0; i < o.num_pairs; ++i) {
      Put(10, o.pairs[i].base_value, o.pairs[i].final_value);
    }
    inner_->ObserveSpan(o);
  }

 private:
  void Put(uint64_t tag, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0,
           uint64_t d = 0) {
    log.insert(log.end(), {tag, a, b, c, d});
  }
  void Ctx(uint64_t tag, const tr::PatchContext& c) {
    Put(tag, c.block, c.member, c.base_member, c.span_in_member);
    Put(tag, c.patch_in_span, c.slot, c.dst, c.base_value);
    Put(tag, c.mapped, c.pdelta, c.at_id, (uint64_t{c.opcode} << 16) | c.word_in_inst);
  }
  std::unique_ptr<tr::PatchPredictor> inner_ = tr::MakeLearnedMapPredictor();
};

// Lookahead regression: changing everything the decoder has not yet seen
// when it reads patch k (patch k's value and every later value, the rest of
// its member, every later member, the oracle) must leave every predictor
// input up to and including Predict(k) unchanged.
void CheckCausal(const tr::Trace& t, const char* what) {
  if (t.patches.size() < 4) return;
  Recorder ref;
  tr::ScorePatchValues(t, ref);
  CHECK(ref.predict_end.size() == t.patches.size());
  for (size_t k : {size_t{1}, t.patches.size() / 2, t.patches.size() - 2}) {
    tr::Trace u = t;
    // Patch k's member and position.
    uint32_t mk = tr::kNone, dk = 0;
    for (uint32_t mi = 0; mi < u.members.size() && mk == tr::kNone; ++mi) {
      const tr::Member& m = u.members[mi];
      if (m.kind != tr::Kind::kDelta) continue;
      for (uint32_t s = m.first_span; s < m.first_span + m.num_spans; ++s) {
        const tr::Span& sp = u.spans[s];
        if (k >= sp.first_patch && k < sp.first_patch + sp.num_patches) {
          mk = mi;
          dk = sp.at + u.patches[k].off;
        }
      }
    }
    CHECK(mk != tr::kNone);
    for (size_t p = k; p < u.patches.size(); ++p) u.patches[p].actual ^= 0x5a5a5u;
    uint32_t* body = reinterpret_cast<uint32_t*>(u.modules[u.members[mk].module].data()) + 5;
    const uint32_t words = static_cast<uint32_t>(u.members[mk].size / 4 - 5);
    for (uint32_t w = dk; w < words; ++w) body[w] ^= 0x3c3c3u;
    for (uint32_t mi = mk + 1; mi < u.members.size(); ++mi) {
      std::vector<uint8_t>& b = u.modules[u.members[mi].module];
      std::fill(b.begin(), b.end(), uint8_t{0xa5});
    }
    u.oracle.have_standalone = true;
    u.oracle.standalone_bytes.assign(u.modules.size(), 12345);
    Recorder mut;
    tr::ScorePatchValues(u, mut);
    const size_t prefix = ref.predict_end[k];
    if (!(mut.log.size() >= prefix &&
          std::equal(ref.log.begin(), ref.log.begin() + prefix, mut.log.begin()))) {
      std::fprintf(stderr, "%s: predictor inputs before patch %zu depend on "
                   "later data\n", what, k);
      CHECK(false);
    }
    // The change is visible right after (Learn reveals patch k's value).
    CHECK(mut.log != ref.log);
  }
}

void CheckTrace(const tr::Trace& t, const char* what) {
  const tr::Reconciliation rc = tr::Reconcile(t);
  if (!rc.ok) {
    std::fprintf(stderr, "%s: reconciliation failed: accounted %llu of %llu, "
                 "%u of %u streams, %u cost mismatches\n", what,
                 static_cast<unsigned long long>(rc.accounted),
                 static_cast<unsigned long long>(rc.pack_bytes),
                 rc.cmd_streams_reencoded_equal, rc.coded_blocks,
                 rc.symbol_cost_mismatches);
  }
  CHECK(rc.ok);
  // Reconciliation notices a changed symbol value or cost.
  if (!t.symbols.empty()) {
    tr::Trace bad = t;
    bad.symbols[bad.symbols.size() / 2].bits += 0.5;
    CHECK(!tr::Reconcile(bad).ok);
    bad = t;
    tr::Symbol& s = bad.symbols[bad.symbols.size() / 2];
    s.value = tr::Info(s.field).coding == tr::Coding::kBit ? 1 - s.value
                                                            : s.value + 1;
    CHECK(!tr::Reconcile(bad).ok);
  }
  // Model cost is close to the coded size: flush and rounding only.
  if (rc.coded_blocks) {
    const double model = rc.cmd_model_bits / 8;
    CHECK(model <= static_cast<double>(rc.cmd) + 1e-6);
    CHECK(static_cast<double>(rc.cmd) - model <= 5.0 * rc.coded_blocks + 1);
  }
  // Per-member and per-block costs partition the symbols.
  double sym = 0, members = 0, blocks = 0;
  for (const tr::Symbol& s : t.symbols) sym += s.bits;
  for (const tr::Member& m : t.members) members += m.cmd_bits;
  for (const tr::Block& b : t.blocks) {
    blocks += b.cmd_model_bits;
    double f = 0;
    for (int k = 0; k < tr::kNumFields; ++k) f += b.field_bits[k];
    CHECK(std::fabs(f - b.cmd_model_bits) < 1e-6);
  }
  CHECK(std::fabs(sym - blocks) < 1e-6);
  double block_level = 0;
  for (const tr::Symbol& s : t.symbols) {
    if (s.member == tr::kNone) block_level += s.bits;
  }
  CHECK(std::fabs(sym - members - block_level) < 1e-6);
  // Records: spans tile each delta member; patches reproduce the output.
  for (const tr::Member& m : t.members) {
    switch (m.kind) {
      case tr::Kind::kDelta: ++g_seen.delta; break;
      case tr::Kind::kDup: ++g_seen.dup; break;
      case tr::Kind::kArx2: ++g_seen.arx2; break;
      case tr::Kind::kStored: ++g_seen.stored; break;
      default: break;
    }
    if (m.kind == tr::Kind::kDup) {
      CHECK(t.modules[t.members[m.dup_member].module] == t.modules[m.module]);
    }
    if (m.kind != tr::Kind::kDelta) continue;
    if (t.blocks[m.block].stage == 1) {
      ++g_seen.stage1_delta;
      // A stage-1 block after the first still sees no shared members.
      if (m.block > 0) ++g_seen.later_stage1_delta;
    }
    const uint32_t* body =
        reinterpret_cast<const uint32_t*>(t.modules[m.module].data()) + 5;
    uint32_t at = 0;
    for (uint32_t s = m.first_span; s < m.first_span + m.num_spans; ++s) {
      const tr::Span& sp = t.spans[s];
      CHECK(sp.at == at);
      at += sp.len;
      if (!sp.copy) {
        ++g_seen.literal_spans;
        const std::vector<uint32_t>& res = t.residuals[m.block];
        CHECK(std::memcmp(res.data() + sp.res_off, body + sp.at,
                          4 * size_t{sp.len}) == 0);
        continue;
      }
      for (uint32_t p = sp.first_patch; p < sp.first_patch + sp.num_patches;
           ++p) {
        const tr::Patch& pt = t.patches[p];
        CHECK(pt.off < sp.len);
        CHECK(body[sp.at + pt.off] == pt.actual);
        CHECK(pt.actual == pt.mapped + pt.delta && pt.actual != pt.mapped);
        ++g_seen.patches;
        g_seen.id_patches += pt.at_id;
      }
    }
    CHECK(at == m.size / 4 - 5);
    for (uint32_t b = m.first_base; b < m.first_base + m.num_bases; ++b) {
      g_seen.remaps += t.bases[b].remap;
      g_seen.shared_bases += t.bases[b].shared;
    }
  }
  CheckCausal(t, what);
  // ID sites: an unpatched site keeps the remapped value, a patched site is
  // the patch at an ID position, and every ID patch is one site.
  uint64_t patched_sites = 0;
  tr::ForEachIdSite(t, [&](const tr::IdSite& s, uint32_t actual,
                           uint32_t patch) {
    if (patch == tr::kNone) {
      CHECK(actual == s.mapped);
    } else {
      const tr::Patch& pt = t.patches[patch];
      CHECK(pt.at_id && pt.mapped == s.mapped && pt.actual == actual &&
            pt.base_word == s.base_value);
      ++patched_sites;
    }
  });
  uint64_t id_patches = 0;
  for (const tr::Patch& p : t.patches) id_patches += p.at_id;
  CHECK(patched_sites == id_patches);
  // Replay: no predictions reproduce the baseline patch cost exactly, and
  // a reconciliation adds no hypothetical format overhead.
  auto null = tr::MakeNullPredictor();
  tr::PatchScoreOptions recon;
  recon.as_format_option = false;
  const tr::PatchScore ns = tr::ScorePatchValues(t, *null, recon);
  double base = 0;
  for (const tr::Symbol& s : t.symbols) {
    if (s.field == tr::kPatchSameDelta || s.field == tr::kPatchDelta) {
      base += s.bits;
    }
  }
  CHECK(std::fabs(ns.baseline_bits - base) < 1e-6);
  CHECK(std::fabs(ns.replay_bits - ns.baseline_bits) < 1e-6);
  CHECK(ns.baseline_reproduced);
  CHECK(ns.escapes == ns.patches);
  CHECK(ns.mode_signal_bits == 0 && ns.framing_bytes == 0);
  CHECK(std::fabs(ns.coding_saving_bytes) < 1e-6 &&
        ns.net_bytes == ns.coding_saving_bytes);
  // The same predictor scored as a format option pays only the overhead.
  const tr::PatchScore nf = tr::ScorePatchValues(t, *null);
  CHECK(nf.baseline_reproduced);
  CHECK(nf.mode_signal_bits == nf.blocks_with_patches);
  CHECK(std::fabs(nf.net_bytes - (nf.coding_saving_bytes -
                                  nf.mode_signal_bits / 8 -
                                  static_cast<double>(nf.framing_bytes))) <
        1e-9);
  auto learned = tr::MakeLearnedMapPredictor();
  const tr::PatchScore ls = tr::ScorePatchValues(t, *learned);
  CHECK(ls.patches == ns.patches);
  CHECK(ls.baseline_bits == ns.baseline_bits);
  CHECK(ls.patches == 0 || !ls.baseline_reproduced);  // it offers candidates
  CHECK(std::fabs(ls.coding_saving_bytes -
                  (ls.baseline_bits - ls.replay_bits) / 8) < 1e-9);
  CHECK(std::fabs(ls.net_bytes - (ls.coding_saving_bytes -
                                  ls.mode_signal_bits / 8 -
                                  static_cast<double>(ls.framing_bytes))) <
        1e-9);
  uint64_t outcomes = ls.escapes;
  for (uint64_t h : ls.hits) outcomes += h;
  CHECK(outcomes == ls.patches);
  {
    // Report rows keep reconciliation and hypothetical overhead apart.
    auto value = [](const tr::Report& r, const std::string& name, double* v) {
      for (const tr::ReportRow& row : r.rows) {
        if (row.name == name) {
          *v = row.value;
          return true;
        }
      }
      return false;
    };
    tr::Report trade;
    CHECK(tr::RunExperiment(t, "remap-trade", &trade));
    double minimum, local, modal, selected;
    CHECK(value(trade, "min_id_patches", &minimum));
    CHECK(value(trade, "min_span_id_patches", &local));
    CHECK(value(trade, "modal.patches", &modal));
    CHECK(value(trade, "selected.pack", &selected));
    CHECK(local <= minimum && minimum <= ls.id_patches);
    CHECK(modal == ls.patches - ls.id_patches + minimum);
    CHECK(selected <= t.pack.size());
    tr::Trace refitted;
    CHECK(tr::RefitOverrides(t, &refitted));
    CHECK(refitted.pack.size() == selected && refitted.modules == t.modules);
    CHECK(!refitted.oracle.have_standalone && tr::Reconcile(refitted).ok);
    double fixed, broken;
    CHECK(value(trade, "last_fixed", &fixed));
    CHECK(value(trade, "last_broken", &broken));
    CHECK(fixed <= ls.id_patches);
    CHECK(ls.id_patches - fixed + broken >= local);
    tr::Report rn, rl;
    CHECK(tr::RunExperiment(t, "patch-null", &rn));
    CHECK(tr::RunExperiment(t, "patch-learned", &rl));
    double v = -1, saving = 0, signal = 0, framing = 0, net = 0;
    CHECK(value(rn, "baseline_reproduced", &v) && v == 1);
    CHECK(value(rn, "coding_saving", &v) && std::fabs(v) < 1e-6);
    for (const tr::ReportRow& row : rn.rows) {
      CHECK(row.name.rfind("hypothetical.", 0) != 0);
      CHECK(row.name.find("net_saving") == std::string::npos);
    }
    CHECK(!value(rl, "baseline_reproduced", &v));
    CHECK(value(rl, "coding_saving", &saving));
    CHECK(value(rl, "hypothetical.mode_signal", &signal));
    CHECK(value(rl, "hypothetical.framing_change", &framing));
    CHECK(value(rl, "net_saving_if_adopted", &net));
    CHECK(std::fabs(net - (saving - signal - framing)) < 1e-6);
  }
  for (const std::string& e : tr::ExperimentNames()) {
    tr::Report r;
    CHECK(tr::RunExperiment(t, e, &r));
    CHECK(!tr::ReportText(r, t.pack.size()).empty());
  }
  tr::Report r;
  CHECK(!tr::RunExperiment(t, "no-such-experiment", &r));
  // Serialization round trip, and determinism of the file.
  const Bytes file = tr::Serialize(t);
  tr::Trace u;
  std::string err;
  CHECK(tr::Deserialize(file.data(), file.size(), &u, &err));
  CHECK(u.pack == t.pack && u.meta == t.meta && u.symbols.size() == t.symbols.size());
  for (size_t i = 0; i < t.symbols.size(); ++i) {
    CHECK(u.symbols[i].value == t.symbols[i].value &&
          u.symbols[i].field == t.symbols[i].field &&
          u.symbols[i].bits == t.symbols[i].bits);
  }
  CHECK(tr::Serialize(u) == file);
  CHECK(tr::RecordsJsonl(u) == tr::RecordsJsonl(t));
  // Truncated files fail cleanly.
  for (size_t cut : {size_t{0}, size_t{3}, size_t{11}, file.size() / 2,
                     file.size() - 1}) {
    tr::Trace v;
    CHECK(!tr::Deserialize(file.data(), cut, &v, &err));
  }
}

tr::Trace MustParse(const Bytes& pack, const char* what) {
  tr::Trace t;
  t.meta = std::string("{\"test\":\"") + what + "\"}";
  std::string err;
  if (!tr::ParsePack(pack.data(), pack.size(), &t, &err)) {
    std::fprintf(stderr, "%s: %s\n", what, err.c_str());
    CHECK(false);
  }
  return t;
}

void TestGoldens(const std::string& dir) {
  for (const char* name :
       {"09_bulk_solid.arxp", "10_bulk_two_stage.arxp", "11_bulk_mixed.arxp",
        "12_bulk_stored_noise.arxp", "13_bulk_stage1_chains.arxp"}) {
    const Bytes pack = ReadFile(dir + "/pack/" + name);
    CheckTrace(MustParse(pack, name), name);
  }
  // v1 packs are out of scope and rejected.
  const Bytes v1 = ReadFile(dir + "/pack/02_two_stage.arxp");
  tr::Trace t;
  std::string err;
  CHECK(!tr::ParsePack(v1.data(), v1.size(), &t, &err));
  CHECK(err.find("v2") != std::string::npos);
}

// Differential check on mutated packs: wherever arixv_pack_decode accepts a
// pack, the independent trace reader must accept it and agree (ParsePack
// compares every module); where it rejects, the reader must fail cleanly.
// Header bytes are covered by the checksum, so mutations hit payloads.
void TestMutations(const std::string& dir) {
  uint64_t accepted = 0, rejected = 0, noncanonical = 0;
  for (const char* name : {"13_bulk_stage1_chains.arxp", "10_bulk_two_stage.arxp"}) {
    const Bytes pack = ReadFile(dir + "/pack/" + name);
    arixv_pack_info info{};
    info.struct_size = sizeof info;
    CHECK(arixv_pack_inspect(pack.data(), pack.size(), &info) == ARIXV_STATUS_OK);
    const size_t header = pk::HeaderBytes(pack.data(), pack.size());
    CHECK(header > 0);
    std::vector<arixv_pack_module_info> mi(info.module_count);
    CHECK(arixv_pack_inspect_modules(pack.data(), pack.size(), mi.data(),
                                     info.module_count) == ARIXV_STATUS_OK);
    std::vector<Bytes> bufs(info.module_count);
    std::vector<void*> outs(info.module_count);
    std::vector<size_t> caps(info.module_count);
    for (uint32_t i = 0; i < info.module_count; ++i) {
      bufs[i].resize(static_cast<size_t>(mi[i].size) + 1);
      outs[i] = bufs[i].data();
      caps[i] = static_cast<size_t>(mi[i].size);
    }
    arixv_pack_outputs po{};
    po.struct_size = sizeof po;
    po.module_count = info.module_count;
    po.outs = outs.data();
    po.caps = caps.data();
    const bool small = pack.size() < 1024;
    for (size_t at = header; at < pack.size(); at += small ? 1 : 3) {
      for (uint8_t mask : {uint8_t{0x01}, uint8_t{0x10}, uint8_t{0x80}}) {
        if (!small && mask != 0x10) continue;
        Bytes m = pack;
        m[at] ^= mask;
        const bool ok =
            arixv_pack_decode(m.data(), m.size(), &po, nullptr) == ARIXV_STATUS_OK;
        tr::Trace t;
        std::string err;
        const bool parsed = tr::ParsePack(m.data(), m.size(), &t, &err);
        if (ok != parsed) {
          std::fprintf(stderr, "%s byte %zu mask %02x: decoder %s, reader %s (%s)\n",
                       name, at, mask, ok ? "accepts" : "rejects",
                       parsed ? "accepts" : "rejects", err.c_str());
        }
        CHECK(ok == parsed);
        if (parsed) {
          ++accepted;
          // A mutated stream can decode like a canonical one with different
          // bytes (range-coder slack), so only the accounting and symbol
          // costs must hold; byte-identical re-encoding is for encoder output.
          const tr::Reconciliation rc = tr::Reconcile(t);
          CHECK(rc.accounted == rc.pack_bytes && rc.symbol_cost_mismatches == 0);
          noncanonical += rc.cmd_streams_reencoded_equal != rc.coded_blocks;
        } else {
          ++rejected;
        }
      }
    }
  }
  CHECK(accepted > 0 && rejected > 0);
  std::printf("mutations: %llu accepted by both (%llu with non-canonical "
              "command bytes), %llu rejected by both\n",
              static_cast<unsigned long long>(accepted),
              static_cast<unsigned long long>(noncanonical),
              static_cast<unsigned long long>(rejected));
}

void TestSynthetic() {
  struct Case {
    uint32_t families, variants, par, chains, hubs;
  };
  // The last case chains many hubs of two families into two stage-1
  // blocks, so the second stage-1 block holds delta members.
  for (const Case c : {Case{3, 8, 1, 0, 0}, Case{3, 8, 4, 0, 0},
                       Case{3, 8, 8, 0, 0}, Case{3, 8, 8, 1, 0},
                       Case{3, 8, 8, 2, 0}, Case{2, 24, 16, 2, 12}}) {
    const std::vector<Bytes> mods = Families(c.families, c.variants);
    pk::EncodeParams p = BulkParams(c.par, c.chains);
    if (c.hubs) p.hub_target = c.hubs;
    const Bytes a = Encode(mods, p);
    const Bytes b = Encode(mods, p);
    CHECK(a == b);
    char what[64];
    std::snprintf(what, sizeof what, "synthetic P=%u chains=%u", c.par,
                  c.chains);
    const tr::Trace ta = MustParse(a, what);
    const tr::Trace tb = MustParse(b, what);
    CHECK(tr::Serialize(ta) == tr::Serialize(tb));
    CheckTrace(ta, what);
    // Oracle data: standalone sizes are what arixv_encode produces.
    tr::Trace o = ta;
    std::string err;
    CHECK(tr::ComputeOracle(&o, false, &err));
    CHECK(o.oracle.have_standalone && !o.oracle.have_inst_costs);
    CHECK(o.oracle.standalone_bytes.size() == o.modules.size());
    const Bytes f = tr::Serialize(o);
    tr::Trace back;
    CHECK(tr::Deserialize(f.data(), f.size(), &back, &err));
    CHECK(back.oracle.standalone_bytes == o.oracle.standalone_bytes);
    if (tr::InstCostsAvailable()) {
      CHECK(tr::ComputeOracle(&o, true, &err));
      CHECK(o.oracle.have_inst_costs);
      // Residual instruction costs approach the residual streams' size.
      tr::Report r;
      CHECK(tr::RunExperiment(o, "residual-context", &r));
      double framing = -1;
      for (const tr::ReportRow& row : r.rows) {
        if (row.name == "residual_framing") framing = row.value;
      }
      CHECK(framing >= 0);
      const Bytes g = tr::Serialize(o);
      CHECK(tr::Deserialize(g.data(), g.size(), &back, &err));
      CHECK(back.oracle.module_inst_bits == o.oracle.module_inst_bits);
    } else {
      CHECK(!tr::ComputeOracle(&o, true, &err));
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::string golden;
  std::vector<std::string> packs;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--golden-dir" && i + 1 < argc) {
      golden = argv[++i];
    } else if (a == "--pack" && i + 1 < argc) {
      packs.push_back(argv[++i]);
    } else {
      std::fprintf(stderr, "usage: arxp_trace_test --golden-dir DIR [--pack FILE]...\n");
      return 2;
    }
  }
  if (tr::InstCostsAvailable()) setenv("ARIXV_STATS", "1", 1);
  if (!golden.empty()) {
    TestGoldens(golden);
    TestMutations(golden);
  }
  TestSynthetic();
  for (const std::string& p : packs) {
    const Bytes pack = ReadFile(p);
    CheckTrace(MustParse(pack, p.c_str()), p.c_str());
  }
  // The suite must reach every record kind it checks.
  CHECK(g_seen.delta && g_seen.dup && g_seen.arx2 && g_seen.stored);
  CHECK(g_seen.patches && g_seen.id_patches && g_seen.remaps);
  CHECK(g_seen.literal_spans && g_seen.shared_bases && g_seen.stage1_delta);
  CHECK(g_seen.later_stage1_delta);
  std::printf("arxp_trace_test: ok (%llu delta, %llu dup, %llu arx2, %llu stored "
              "members; %llu patches, %llu at IDs; %llu remap bases)\n",
              static_cast<unsigned long long>(g_seen.delta),
              static_cast<unsigned long long>(g_seen.dup),
              static_cast<unsigned long long>(g_seen.arx2),
              static_cast<unsigned long long>(g_seen.stored),
              static_cast<unsigned long long>(g_seen.patches),
              static_cast<unsigned long long>(g_seen.id_patches),
              static_cast<unsigned long long>(g_seen.remaps));
  return 0;
}
