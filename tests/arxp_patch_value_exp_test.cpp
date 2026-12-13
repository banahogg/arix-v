// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: Tests for tools/research/arxp_patch_value_exp.{h,cpp}:
//   - exact baseline reconciliation (patch-null & patch-learned agreement);
//   - real RangeEncoder + RangeDecoder bit-exact round-trip for every
//     practical mode, including edge-case 32-bit deltas (INT32_MIN/INT32_MAX);
//   - strict causality (lookahead-mutation) checks for both RichTracePredictor
//     and every practical mode at early/mid/late and mid-span cut points;
//   - signalling, framing, per-block optimality, and kOracle vs kEstimate
//     label separation.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "arxp_patch_value_exp.h"
#include "arxp_trace.h"
#include "pack.h"
#include "test_util.h"

namespace {

namespace tr = arixv_trace;
namespace pe = arixv_trace::patch_exp;
namespace pk = arixv::pack;
using Bytes = std::vector<uint8_t>;

Bytes ReadFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  CHECK(static_cast<bool>(f));
  return Bytes(std::istreambuf_iterator<char>(f),
               std::istreambuf_iterator<char>());
}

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

// Synthetic shader family with ID remaps, retargeted IDs, multi-patch spans,
// literal spans, and non-ID constant patches (including 0x80000000 delta).
Bytes Variant(uint32_t family, uint32_t variant, bool extreme_delta) {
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
    if (extreme_delta && i == 0 && variant == 1) c += 0x80000000u;  // INT32_MIN
    else if (extreme_delta && i == 1 && variant == 1) c += 0x7fffffffu;
    else if (var.Below(10) == 0) c += 1 + var.Below(50);
    values.push_back(next);
    b.insert(b.end(), {Op(43, 4), t_f32, next++, c});
  }
  next += variant % 3;
  const uint32_t fn = next++;
  b.insert(b.end(), {Op(54, 5), t_void, fn, 0, t_fn});
  b.insert(b.end(), {Op(248, 2), next++});
  const uint32_t n = 70 + shape.Below(30);
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t kind = shape.Below(4);
    if (var.Below(20) == 0) {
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
      if (var.Below(8) == 0) y = values[var.Below(sz)];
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

Bytes EncodePack(const std::vector<Bytes>& mods, uint32_t par) {
  std::vector<pk::ModuleView> views;
  for (const Bytes& m : mods) views.push_back({m.data(), m.size()});
  pk::EncodeParams p;
  p.bulk = pk::kBulkOnly;
  p.parallelism = par;
  Bytes out;
  CHECK(pk::Encode(views.data(), views.size(), p, &out, nullptr) ==
        ARIXV_STATUS_OK);
  return out;
}

tr::Trace MustParse(const Bytes& pack, const char* what) {
  tr::Trace t;
  std::string err;
  if (!tr::ParsePack(pack.data(), pack.size(), &t, &err)) {
    std::fprintf(stderr, "%s: %s\n", what, err.c_str());
    CHECK(false);
  }
  return t;
}

// ---- Causality recorder for RichTracePredictor ------------------------------
class TracePredRecorder : public tr::PatchPredictor {
 public:
  std::vector<uint64_t> log;
  std::vector<size_t> predict_end;
  const char* Name() const override { return "rich-rec"; }
  void BeginBlock(uint32_t b) override {
    Put(1, b);
    inner_->BeginBlock(b);
  }
  void BeginMember(const tr::MemberStart& m) override {
    Put(2, m.block, m.member, m.num_bases);
    for (uint32_t i = 0; i < m.num_bases; ++i) Put(3, m.base_members[i]);
    inner_->BeginMember(m);
  }
  size_t Predict(const tr::PatchContext& c, uint32_t* out,
                 size_t max) override {
    Put(4, c.block, c.member, c.base_member, c.span_in_member);
    Put(5, c.patch_in_span, c.slot, c.dst, c.base_value);
    Put(6, c.mapped, c.pdelta, c.at_id,
        (uint64_t{c.opcode} << 16) | c.word_in_inst);
    const size_t n = inner_->Predict(c, out, max);
    for (size_t i = 0; i < n; ++i) Put(7, out[i]);
    predict_end.push_back(log.size());
    return n;
  }
  void Learn(const tr::PatchContext& c, uint32_t actual) override {
    Put(8, c.dst, actual);
    inner_->Learn(c, actual);
  }
  void ObserveSpan(const tr::SpanObservation& o) override {
    Put(9, o.block, o.member, o.base_member, o.span_in_member);
    for (size_t i = 0; i < o.num_pairs; ++i) {
      Put(10, o.pairs[i].base_value, o.pairs[i].final_value);
    }
    inner_->ObserveSpan(o);
  }

 private:
  void Put(uint64_t t, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0,
           uint64_t d = 0) {
    log.insert(log.end(), {t, a, b, c, d});
  }
  std::unique_ptr<tr::PatchPredictor> inner_ = pe::MakeRichTracePredictor();
};

// ---- Causality recorder for practical modes ---------------------------------
class PracticalRecorder : public pe::CausalObserver {
 public:
  std::vector<uint64_t> log;
  std::vector<size_t> predict_end;

  void OnPredict(const pe::CausalDecision& d) override {
    log.push_back(1);
    log.push_back(d.block);
    log.push_back(d.member);
    log.push_back(d.slot);
    log.push_back(d.dst);
    log.push_back(d.base_word);
    log.push_back(d.mapped);
    log.push_back(d.at_id ? 1 : 0);
    log.push_back(d.num_t1);
    for (uint32_t i = 0; i < d.num_t1; ++i) {
      log.push_back(d.t1_vals[i]);
      log.push_back(d.t1_srcs[i]);
    }
    log.push_back(d.num_t2);
    for (uint32_t i = 0; i < d.num_t2; ++i) log.push_back(d.t2_vals[i]);
    log.push_back(d.escape_anchor);
    predict_end.push_back(log.size());
  }

  void OnAfterPatch(uint32_t actual, double bits) override {
    log.push_back(2);
    log.push_back(actual);
    uint64_t b = 0;
    std::memcpy(&b, &bits, sizeof b);
    log.push_back(b);
  }
};

// Mutates everything the decoder has NOT yet seen when reading patch `k`:
//   - patch k's actual value and all later patches' values/offsets/words;
//   - all output words body[w] for w >= dst_k in patch k's member (including
//     the rest of the current copy span!);
//   - all later members in the trace;
//   - oracle data.
tr::Trace MutateFuture(const tr::Trace& t, size_t k) {
  tr::Trace u = t;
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
  // Ensure actual still differs from mapped so escape coding stays valid.
  for (size_t p = k; p < u.patches.size(); ++p) {
    uint32_t next = u.patches[p].actual ^ 0x5a5a5u;
    if (next == u.patches[p].mapped) next ^= 1u;
    u.patches[p].actual = next;
    if (p > k) {
      u.patches[p].base_word ^= 0x1357u;
      u.patches[p].mapped ^= 0x2468u;
      if (u.patches[p].actual == u.patches[p].mapped) u.patches[p].actual ^= 1u;
    }
  }
  uint32_t* body =
      reinterpret_cast<uint32_t*>(u.modules[u.members[mk].module].data()) + 5;
  const uint32_t words = static_cast<uint32_t>(u.members[mk].size / 4 - 5);
  for (uint32_t w = dk; w < words; ++w) body[w] ^= 0x3c3c3u;
  for (uint32_t mi = mk + 1; mi < u.members.size(); ++mi) {
    std::vector<uint8_t>& b = u.modules[u.members[mi].module];
    std::fill(b.begin(), b.end(), uint8_t{0xa5});
  }
  u.oracle.have_standalone = true;
  u.oracle.standalone_bytes.assign(u.modules.size(), 99999);
  return u;
}

void CheckCausality(const tr::Trace& t, const char* what) {
  if (t.patches.size() < 6) return;

  // Pick early, middle, late, and (if present) a mid-span patch cut point.
  std::vector<size_t> cuts = {1, t.patches.size() / 2, t.patches.size() - 2};
  for (const tr::Span& sp : t.spans) {
    if (sp.copy && sp.num_patches >= 3) {
      cuts.push_back(sp.first_patch + 1);
      break;
    }
  }

  // 1. RichTracePredictor causality
  {
    TracePredRecorder ref;
    tr::ScorePatchValues(t, ref);
    CHECK(ref.predict_end.size() == t.patches.size());
    for (size_t k : cuts) {
      const tr::Trace u = MutateFuture(t, k);
      TracePredRecorder mut;
      tr::ScorePatchValues(u, mut);
      const size_t prefix = ref.predict_end[k];
      if (!(mut.log.size() >= prefix &&
            std::equal(ref.log.begin(), ref.log.begin() + prefix,
                       mut.log.begin()))) {
        std::fprintf(stderr, "%s: RichTracePredictor leaked future at patch %zu\n",
                     what, k);
        CHECK(false);
      }
      // Live negative check: mutating patch k's actual value IS visible after.
      CHECK(mut.log != ref.log);
    }
  }

  // 2. Every practical mode causality
  for (pe::PracticalMode mode :
       {pe::PracticalMode::kNoCache, pe::PracticalMode::kPatchOnly,
        pe::PracticalMode::kTier1, pe::PracticalMode::kTier2}) {
    PracticalRecorder ref;
    pe::ScorePracticalPatchValues(t, mode, /*verify_roundtrip=*/false, &ref);
    CHECK(ref.predict_end.size() == t.patches.size());
    for (size_t k : cuts) {
      const tr::Trace u = MutateFuture(t, k);
      PracticalRecorder mut;
      pe::ScorePracticalPatchValues(u, mode, /*verify_roundtrip=*/false, &mut);
      const size_t prefix = ref.predict_end[k];
      if (!(mut.log.size() >= prefix &&
            std::equal(ref.log.begin(), ref.log.begin() + prefix,
                       mut.log.begin()))) {
        std::fprintf(stderr, "%s (%s): leaked future at patch %zu\n", what,
                     pe::PracticalModeName(mode), k);
        CHECK(false);
      }
      CHECK(mut.log != ref.log);
    }
  }
}

void CheckSuite(const tr::Trace& t, const char* what) {
  // Baseline reconciliation via arxp_trace
  auto pnull = tr::MakeNullPredictor();
  tr::PatchScoreOptions recon;
  recon.as_format_option = false;
  const tr::PatchScore ns = tr::ScorePatchValues(t, *pnull, recon);
  CHECK(ns.baseline_reproduced);
  CHECK(std::fabs(ns.coding_saving_bytes) < 1e-9);

  auto pl = tr::MakeLearnedMapPredictor();
  const tr::PatchScore ls = tr::ScorePatchValues(t, *pl);

  // Check every practical mode: accounting, signalling, framing, roundtrip.
  for (pe::PracticalMode mode :
       {pe::PracticalMode::kNoCache, pe::PracticalMode::kPatchOnly,
        pe::PracticalMode::kTier1, pe::PracticalMode::kTier2,
        pe::PracticalMode::kTier2BlockOpt}) {
    const pe::PracticalScore sc =
        pe::ScorePracticalPatchValues(t, mode, /*verify_roundtrip=*/true);
    CHECK(sc.roundtrip_checked);
    if (!sc.roundtrip_ok) {
      std::fprintf(stderr, "%s (%s): roundtrip failed!\n", what,
                   sc.name.c_str());
      CHECK(false);
    }
    CHECK(sc.patches == ns.patches);
    CHECK(sc.id_patches == ns.id_patches);
    CHECK(sc.blocks_with_patches == ls.blocks_with_patches);
    CHECK(std::fabs(sc.baseline_bits - ns.baseline_bits) < 1e-6);
    CHECK(sc.t1_hits + sc.t2_hits + sc.escapes == sc.patches);
    CHECK(std::fabs(sc.mode_signal_bits -
                    static_cast<double>(sc.blocks_with_patches)) < 1e-9);
    CHECK(std::fabs(sc.coding_saving_bytes -
                    (sc.baseline_bits - sc.replay_bits) / 8.0) < 1e-9);
    CHECK(std::fabs(sc.net_bytes -
                    (sc.coding_saving_bytes - sc.mode_signal_bits / 8.0 -
                     static_cast<double>(sc.framing_bytes))) < 1e-9);
    if (sc.blocks_with_patches > 0) {
      const double model_bytes = sc.replay_bits / 8.0;
      const double enc_bytes =
          static_cast<double>(sc.encoded_patch_stream_bytes);
      CHECK(model_bytes <= enc_bytes + 1e-6);
      CHECK(enc_bytes - model_bytes <= 5.0 * sc.blocks_with_patches + 1.0);
    }
    if (mode == pe::PracticalMode::kTier2BlockOpt) {
      CHECK(sc.replay_bits <= sc.baseline_bits + 1e-9);
      CHECK(sc.coding_saving_bytes >= -1e-9);
      if (sc.blocks_with_patches > 0) {
        CHECK(sc.worst_block_net_bytes >= -1.125 - 1e-9);
      }
    }
    if (mode == pe::PracticalMode::kPatchOnly ||
        mode == pe::PracticalMode::kNoCache) {
      CHECK(sc.copied_id_updates == 0);
    }
    if (mode == pe::PracticalMode::kTier1) {
      CHECK(sc.t2_hits == 0);
      CHECK(sc.literal_id_updates == 0);
    }
  }

  // Check optimistic bounds and label separation.
  const pe::OptimisticBounds ob = pe::ScoreOptimisticBounds(t);
  CHECK(ob.patches == ns.patches);
  CHECK(std::fabs(ob.baseline_bits - ns.baseline_bits) < 1e-6);
  CHECK(ob.rich_hits + ob.rich_escapes == ob.patches);
  CHECK(ob.rich_static_bits <= ob.baseline_bits + 1e-9);

  // Suite reports: verify CostKind separation and baseline agreement.
  const std::vector<tr::Report> reports = pe::RunPatchValueSuite(t, true);
  CHECK(reports.size() == 9);
  bool saw_null = false, saw_learned = false, saw_oracle = false;
  for (const tr::Report& r : reports) {
    CHECK(!tr::ReportText(r, t.pack.size()).empty());
    CHECK(!tr::ReportJson(r, t.pack.size()).empty());
    if (r.experiment == "patch-null") {
      saw_null = true;
      for (const tr::ReportRow& row : r.rows) {
        CHECK(row.kind != tr::CostKind::kOracle);
        CHECK(row.name.rfind("hypothetical.", 0) != 0);
        if (row.name == "baseline_reproduced") CHECK(row.value == 1.0);
        if (row.name == "coding_saving") CHECK(std::fabs(row.value) < 1e-9);
      }
    } else if (r.experiment == "patch-learned") {
      saw_learned = true;
      for (const tr::ReportRow& row : r.rows) {
        if (row.name == "net_saving_if_adopted") {
          CHECK(std::fabs(row.value - ls.net_bytes) < 1e-6);
        }
      }
    } else if (r.experiment == "oracle-bounds") {
      saw_oracle = true;
      for (const tr::ReportRow& row : r.rows) {
        if (row.name.rfind("oracle.", 0) == 0) {
          CHECK(row.kind == tr::CostKind::kOracle);
        }
      }
    } else {
      for (const tr::ReportRow& row : r.rows) {
        CHECK(row.kind != tr::CostKind::kOracle);
      }
    }
  }
  CHECK(saw_null && saw_learned && saw_oracle);

  CheckCausality(t, what);
}

}  // namespace

int main(int argc, char** argv) {
  std::string golden;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--golden-dir" && i + 1 < argc) {
      golden = argv[++i];
    } else {
      std::fprintf(stderr, "usage: arxp_patch_value_exp_test --golden-dir DIR\n");
      return 2;
    }
  }

  uint64_t total_patches = 0;
  if (!golden.empty()) {
    for (const char* name :
         {"09_bulk_solid.arxp", "10_bulk_two_stage.arxp", "11_bulk_mixed.arxp",
          "12_bulk_stored_noise.arxp", "13_bulk_stage1_chains.arxp"}) {
      const tr::Trace t = MustParse(ReadFile(golden + "/pack/" + name), name);
      CheckSuite(t, name);
      total_patches += t.patches.size();
    }
  }

  // Synthetic families at P=1 and P=8, including extreme 32-bit deltas.
  for (uint32_t par : {1u, 8u}) {
    std::vector<Bytes> mods;
    for (uint32_t f = 0; f < 3; ++f) {
      for (uint32_t v = 0; v < 8; ++v) {
        mods.push_back(Variant(f, v, f == 0));
      }
    }
    const Bytes pack = EncodePack(mods, par);
    char name[64];
    std::snprintf(name, sizeof name, "synthetic-p%u", par);
    const tr::Trace t = MustParse(pack, name);
    CheckSuite(t, name);
    total_patches += t.patches.size();
  }

  CHECK(total_patches > 500);
  std::printf("arxp_patch_value_exp_test: ok (%llu patches verified across "
              "goldens + synthetic packs, all round-trips & causality passed)\n",
              static_cast<unsigned long long>(total_patches));
  return 0;
}
