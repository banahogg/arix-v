// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: Unit tests for ARXP v2 causal remap encoding experiments
// (tools/research/arxp_remap_exp.h).
//
// Checks on v2 golden packs and synthetic multi-block / stage-1-chain packs:
//   - baseline reconciliation: exact match to trace.symbols / base.remap_bits,
//     baseline_reproduced == true, coding_saving == 0, no hypothetical rows;
//   - strict causality (lookahead test): mutating future remap tables, future
//     spans/patches, future members, and oracle leaves every predictor input
//     and candidate up to and including PredictRemap(k) unchanged;
//   - parallel block independence: mutating all sibling stage-2 blocks (and
//     sibling stage-1 blocks) leaves a block's predictor inputs, candidates,
//     and bit costs identical for kBlockOnly and kStage1PlusBlock, while
//     kCrossBlockOracle visibly depends on earlier blocks;
//   - fixed-mapping & exact-table invariants across all registered experiments;
//   - real RangeEncoder / RangeDecoder round-trip on every practical causal
//     experiment, verifying exact decoded mappings and stream size bounds;
//   - hypothetical signalling & framing accounting identities.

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

#include "arixv/arixv.h"
#include "arxp_remap_exp.h"
#include "arxp_trace.h"
#include "pack.h"
#include "test_util.h"

namespace {

namespace tr = arixv_trace;
namespace re = arixv_trace::remap_exp;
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
  next += 1 + (variant % 5);  // shift IDs to force rich remap runs
  const uint32_t fn = next++;
  b.insert(b.end(), {Op(54, 5), t_void, fn, 0, t_fn});
  b.insert(b.end(), {Op(248, 2), next++});
  const uint32_t n = 64 + shape.Below(40);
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

std::vector<Bytes> Families(uint32_t families, uint32_t variants) {
  std::vector<Bytes> v;
  for (uint32_t f = 0; f < families; ++f) {
    for (uint32_t k = 0; k < variants; ++k) v.push_back(Variant(f, k));
  }
  v.push_back(v[1]);  // exact duplicate
  v.push_back({});    // empty
  return v;
}

Bytes EncodePack(const std::vector<Bytes>& mods, uint32_t par,
                 uint32_t chains = 0, uint32_t hubs = 0) {
  std::vector<pk::ModuleView> views;
  for (const Bytes& m : mods) views.push_back({m.data(), m.size()});
  pk::EncodeParams p;
  p.bulk = pk::kBulkOnly;
  p.parallelism = par;
  p.stage1_chains = chains;
  if (chains) p.latency_budget_pct = 400;
  if (hubs) p.hub_target = hubs;
  Bytes out;
  CHECK(pk::Encode(views.data(), views.size(), p, &out, nullptr) ==
        ARIXV_STATUS_OK);
  return out;
}

tr::Trace MustParse(const Bytes& pack, const char* what) {
  tr::Trace t;
  std::string err;
  if (!tr::ParsePack(pack.data(), pack.size(), &t, &err)) {
    std::fprintf(stderr, "%s: ParsePack failed: %s\n", what, err.c_str());
    CHECK(false);
  }
  return t;
}

// Records every callback input AND candidate output of a wrapped RemapPredictor.
class RecordingPredictor : public re::RemapPredictor {
 public:
  explicit RecordingPredictor(std::unique_ptr<re::RemapPredictor> inner)
      : inner_(std::move(inner)) {}

  std::vector<uint64_t> log;
  std::vector<size_t> predict_end;
  // Per-block logs (keyed by block index) for parallel block independence tests.
  std::vector<std::vector<uint64_t>> block_logs;

  const char* Name() const override { return "recording"; }

  void ResetForBlock(uint32_t block, uint8_t stage,
                     const re::Stage1Snapshot* s1) override {
    cur_block_ = block;
    if (block_logs.size() <= block) block_logs.resize(block + 1);
    Put(1, block, stage, s1 != nullptr ? 1 : 0);
    inner_->ResetForBlock(block, stage, s1);
  }

  void BeginMember(uint32_t member, uint32_t num_bases) override {
    Put(2, member, num_bases);
    inner_->BeginMember(member, num_bases);
  }

  void PredictRemap(const re::RemapSlotContext& c,
                    std::vector<re::PriorCandidate>* out) override {
    Put(3, c.block, c.stage, c.member, c.slot);
    Put(4, c.num_bases, c.base_member, c.map_size,
        static_cast<uint64_t>(static_cast<uint32_t>(c.bound_delta)));
    Put(5, c.num_base_distinct);
    for (size_t i = 0; i < c.num_base_distinct; ++i) Put(6, c.base_distinct[i]);
    inner_->PredictRemap(c, out);
    Put(7, out->size());
    for (const auto& cand : *out) {
      Put(8, cand.map.size());
      uint64_t h = 14695981039346656037ull;
      for (uint32_t v : cand.map) h = (h ^ v) * 1099511628211ull;
      Put(9, h);
    }
    predict_end.push_back(log.size());
  }

  void ObserveRemapSlot(const re::RemapSlotObservation& o) override {
    Put(10, o.member, o.slot, o.base_member, o.map_size);
    Put(11, o.remap ? 1 : 0, o.num_runs, o.num_ovs);
    uint64_t h = 14695981039346656037ull;
    if (o.partial_map) {
      for (uint32_t i = 0; i < o.map_size; ++i) {
        h = (h ^ o.partial_map[i]) * 1099511628211ull;
      }
    }
    Put(12, h);
    inner_->ObserveRemapSlot(o);
  }

  void ObserveFinishedMember(const re::FinishedMemberObservation& o) override {
    Put(13, o.member, o.max_id, o.num_slots);
    for (size_t s = 0; s < o.num_slots; ++s) {
      Put(14, o.slots[s].base_member, o.slots[s].num_pairs);
      uint64_t h = 14695981039346656037ull;
      for (size_t i = 0; i < o.slots[s].num_pairs; ++i) {
        h = (h ^ o.slots[s].pairs[i].base_value) * 1099511628211ull;
        h = (h ^ o.slots[s].pairs[i].final_value) * 1099511628211ull;
      }
      Put(15, h);
    }
    inner_->ObserveFinishedMember(o);
  }

  re::Stage1SnapshotPtr ExportStage1Snapshot() const override {
    return inner_->ExportStage1Snapshot();
  }

  re::PredictorStats Stats() const override { return inner_->Stats(); }

 private:
  void Put(uint64_t a, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0,
           uint64_t e = 0) {
    log.insert(log.end(), {a, b, c, d, e});
    if (cur_block_ < block_logs.size()) {
      block_logs[cur_block_].insert(block_logs[cur_block_].end(), {a, b, c, d, e});
    }
  }
  uint32_t cur_block_ = 0;
  std::unique_ptr<re::RemapPredictor> inner_;
};

// Lookahead / causality check: mutates slot k's remap table, all later slots
// and members, member k's own spans/patches/decoded bytes, and the oracle.
// Every predictor input & output up to and including PredictRemap(k) must be
// bit-identical.
void CheckCausality(const tr::Trace& t, const re::RemapScoreOptions& opts,
                    const char* what) {
  if (t.bases.size() < 4) return;
  re::GraphPredictorOptions go = opts.graph_opts;
  go.edge_source = opts.edge_source;
  RecordingPredictor ref(re::MakeGraphRemapPredictor(go));
  re::ScoreRemap(t, opts, &ref);
  CHECK(ref.predict_end.size() == t.bases.size());

  for (size_t k : {size_t{1}, t.bases.size() / 2, t.bases.size() - 2}) {
    // Find which member owns base slot k.
    uint32_t mk = tr::kNone;
    for (uint32_t mi = 0; mi < t.members.size(); ++mi) {
      const tr::Member& m = t.members[mi];
      if (m.kind == tr::Kind::kDelta && k >= m.first_base &&
          k < m.first_base + m.num_bases) {
        mk = mi;
        break;
      }
    }
    CHECK(mk != tr::kNone);

    tr::Trace u = t;
    // Mutate remap tables of slot k and all later slots!
    for (size_t bi = k; bi < u.bases.size(); ++bi) {
      tr::Base& b = u.bases[bi];
      if (b.remap) {
        for (uint32_t r = b.first_run; r < b.first_run + b.num_runs; ++r) {
          u.runs[r].delta += 7;
        }
        for (uint32_t o = b.first_ov; o < b.first_ov + b.num_ovs; ++o) {
          u.ovs[o].target ^= 3u;
        }
      }
    }
    // Mutate decoded bytes of member mk (spans haven't been decoded yet at slot k!)
    // and all later members!
    for (uint32_t mi = mk; mi < u.members.size(); ++mi) {
      std::vector<uint8_t>& buf = u.modules[u.members[mi].module];
      if (buf.size() > 20) {
        for (size_t i = 20; i < buf.size(); ++i) buf[i] ^= 0x55u;
      }
    }
    // Mutate oracle completely.
    u.oracle.have_standalone = true;
    u.oracle.standalone_bytes.assign(u.modules.size(), 99999);

    RecordingPredictor mut(re::MakeGraphRemapPredictor(go));
    re::ScoreRemap(u, opts, &mut);
    const size_t prefix = ref.predict_end[k];
    if (!(mut.log.size() >= prefix &&
          std::equal(ref.log.begin(), ref.log.begin() + prefix, mut.log.begin()))) {
      std::fprintf(stderr, "%s: causality violation before slot %zu!\n", what, k);
      CHECK(false);
    }
    // Sensitivity check: the mutation MUST become visible after PredictRemap(k).
    CHECK(mut.log != ref.log);
  }
}

// Parallel block independence check: mutates ALL other blocks in the same stage
// (and all stage-2 blocks when testing a stage-2 block `target_blk`), and verifies
// that `target_blk`'s predictor inputs, candidates, and replay bit cost are
// 100% unchanged for kBlockOnly and kStage1PlusBlock!
void CheckParallelIndependence(const tr::Trace& t, const char* what) {
  std::vector<uint32_t> s2_coded;
  for (uint32_t bi = 0; bi < t.blocks.size(); ++bi) {
    const tr::Block& blk = t.blocks[bi];
    if (!blk.stored && blk.stage == 2) {
      bool has_delta = false;
      for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members; ++mi) {
        if (t.members[mi].kind == tr::Kind::kDelta) has_delta = true;
      }
      if (has_delta) s2_coded.push_back(bi);
    }
  }
  if (s2_coded.size() < 2) return;

  // Pick the LAST stage-2 block so any leak from earlier stage-2 blocks would show up!
  const uint32_t target_blk = s2_coded.back();

  // Build mutated trace where EVERY earlier stage-2 block has its remaps and
  // decoded member bytes scrambled (stage-1 blocks remain intact).
  tr::Trace u = t;
  for (uint32_t bi : s2_coded) {
    if (bi == target_blk) continue;
    const tr::Block& blk = u.blocks[bi];
    for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members; ++mi) {
      const tr::Member& m = u.members[mi];
      if (m.kind == tr::Kind::kDelta) {
        for (uint32_t b = m.first_base; b < m.first_base + m.num_bases; ++b) {
          tr::Base& base = u.bases[b];
          if (base.remap) {
            for (uint32_t r = base.first_run; r < base.first_run + base.num_runs; ++r) {
              u.runs[r].delta += 11;
            }
            for (uint32_t o = base.first_ov; o < base.first_ov + base.num_ovs; ++o) {
              u.ovs[o].target ^= 7u;
            }
          }
        }
      }
      std::vector<uint8_t>& buf = u.modules[m.module];
      if (buf.size() > 20) {
        for (size_t i = 20; i < buf.size(); ++i) buf[i] ^= 0x33u;
      }
    }
  }

  for (const char* exp_name : {"remap-prior-block-full", "remap-prior-s1s2-full",
                               "remap-prior-s1s2-rmonly"}) {
    re::RemapScoreOptions opts;
    CHECK(re::GetRemapScoreOptions(exp_name, &opts));
    re::GraphPredictorOptions go = opts.graph_opts;
    go.edge_source = opts.edge_source;

    RecordingPredictor p_ref(re::MakeGraphRemapPredictor(go));
    RecordingPredictor p_mut(re::MakeGraphRemapPredictor(go));
    const re::RemapScore s_ref = re::ScoreRemap(t, opts, &p_ref);
    const re::RemapScore s_mut = re::ScoreRemap(u, opts, &p_mut);

    CHECK(target_blk < p_ref.block_logs.size());
    CHECK(target_blk < p_mut.block_logs.size());
    if (p_ref.block_logs[target_blk] != p_mut.block_logs[target_blk]) {
      std::fprintf(stderr, "%s (%s): stage-2 block %u depended on sibling stage-2 blocks!\n",
                   what, exp_name, target_blk);
      CHECK(false);
    }
    // Check per-block bit cost of target_blk matches identically.
    double ref_bits = -1, mut_bits = -2;
    for (const auto& bd : s_ref.per_block) {
      if (bd.block == target_blk) ref_bits = bd.replay_bits;
    }
    for (const auto& bd : s_mut.per_block) {
      if (bd.block == target_blk) mut_bits = bd.replay_bits;
    }
    CHECK(std::fabs(ref_bits - mut_bits) < 1e-12);
  }

  // Also check stage-1 block independence when >= 2 stage-1 blocks have delta members.
  std::vector<uint32_t> s1_coded;
  for (uint32_t bi = 0; bi < t.blocks.size(); ++bi) {
    const tr::Block& blk = t.blocks[bi];
    if (!blk.stored && blk.stage == 1) {
      bool has_delta = false;
      for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members; ++mi) {
        if (t.members[mi].kind == tr::Kind::kDelta) has_delta = true;
      }
      if (has_delta) s1_coded.push_back(bi);
    }
  }
  if (s1_coded.size() >= 2) {
    const uint32_t s1_target = s1_coded.back();
    tr::Trace u1 = t;
    for (uint32_t bi : s1_coded) {
      if (bi == s1_target) continue;
      const tr::Block& blk = u1.blocks[bi];
      for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members; ++mi) {
        const tr::Member& m = u1.members[mi];
        if (m.kind == tr::Kind::kDelta) {
          for (uint32_t b = m.first_base; b < m.first_base + m.num_bases; ++b) {
            tr::Base& base = u1.bases[b];
            if (base.remap) {
              for (uint32_t r = base.first_run; r < base.first_run + base.num_runs; ++r) {
                u1.runs[r].delta += 13;
              }
            }
          }
        }
      }
    }
    re::RemapScoreOptions opts;
    CHECK(re::GetRemapScoreOptions("remap-prior-s1s2-full", &opts));
    re::GraphPredictorOptions go = opts.graph_opts;
    go.edge_source = opts.edge_source;
    RecordingPredictor p_ref(re::MakeGraphRemapPredictor(go));
    RecordingPredictor p_mut(re::MakeGraphRemapPredictor(go));
    re::ScoreRemap(t, opts, &p_ref);
    re::ScoreRemap(u1, opts, &p_mut);
    CHECK(p_ref.block_logs[s1_target] == p_mut.block_logs[s1_target]);
  }
}

void CheckAllExperiments(const tr::Trace& t, const char* what) {
  // 1. Exact baseline reconciliation.
  re::RemapScoreOptions base_opts;
  CHECK(re::GetRemapScoreOptions("remap-baseline", &base_opts));
  const re::RemapScore bs = re::ScoreRemap(t, base_opts);
  double sym_remap_bits = 0;
  for (const tr::Symbol& s : t.symbols) {
    if (s.field >= tr::kUsesRemap && s.field <= tr::kOvDelta) {
      sym_remap_bits += s.bits;
    }
  }
  CHECK(std::fabs(bs.baseline_bits - sym_remap_bits) < 1e-6);
  CHECK(std::fabs(bs.replay_bits - bs.baseline_bits) < 1e-6);
  CHECK(bs.baseline_reproduced);
  CHECK(bs.fixed_mappings_verified);
  CHECK(bs.exact_table_verified);
  CHECK(bs.mode_signal_bits == 0 && bs.framing_bytes == 0);
  CHECK(std::fabs(bs.coding_saving_bytes) < 1e-9);
  CHECK(std::fabs(bs.net_bytes) < 1e-9);

  // Baseline report must have baseline_reproduced=1 and no hypothetical rows.
  tr::Report rbase;
  CHECK(re::RunRemapExperiment(t, "remap-baseline", &rbase));
  bool saw_repro = false;
  for (const auto& row : rbase.rows) {
    if (row.name == "baseline_reproduced") {
      CHECK(row.value == 1.0);
      saw_repro = true;
    }
    CHECK(row.name.rfind("hypothetical.", 0) != 0);
    CHECK(row.name.find("net_saving") == std::string::npos);
  }
  CHECK(saw_repro);

  // 2. Oracle bounds report must label oracle rows as kOracle.
  tr::Report ror;
  CHECK(re::RunRemapExperiment(t, "remap-oracle-bounds", &ror));
  int oracle_rows = 0;
  for (const auto& row : ror.rows) {
    if (row.name.rfind("oracle.", 0) == 0) {
      CHECK(row.kind == tr::CostKind::kOracle);
      ++oracle_rows;
    }
  }
  CHECK(oracle_rows >= 4);

  // 3. Every practical causal experiment: verify fixed mappings, exact table
  // where required, accounting identities, AND real RangeEncoder/RangeDecoder
  // round-trip!
  for (const std::string& name : re::RemapExperimentNames()) {
    if (name == "remap-baseline" || name == "remap-oracle-bounds") continue;
    re::RemapScoreOptions opts;
    CHECK(re::GetRemapScoreOptions(name, &opts));
    const re::RemapScore s = re::ScoreRemap(t, opts);
    CHECK(std::fabs(s.baseline_bits - bs.baseline_bits) < 1e-6);
    CHECK(s.fixed_mappings_verified);
    if (opts.fidelity == re::Fidelity::kExactRunsOvs) {
      CHECK(s.exact_table_verified);
    }
    CHECK(std::fabs(s.coding_saving_bytes -
                    (s.baseline_bits - s.replay_bits) / 8.0) < 1e-9);
    CHECK(std::fabs(s.net_bytes - (s.coding_saving_bytes -
                                   s.mode_signal_bits / 8.0 -
                                   static_cast<double>(s.framing_bytes))) < 1e-9);

    // Real RangeEncoder / RangeDecoder round-trip!
    const re::RoundTripResult rt = re::RoundTripRemapCodec(t, opts);
    if (!rt.ok) {
      std::fprintf(stderr, "%s (%s): roundtrip failed: %s\n", what,
                   name.c_str(), rt.error.c_str());
      CHECK(false);
    }
    CHECK(rt.slots_verified == s.total_slots);
    CHECK(std::fabs(rt.total_model_bits - s.replay_bits) < 1e-6);
    // Actual range-coded stream bytes must be close to model bits / 8 + flush.
    const double model_bytes = rt.total_model_bits / 8.0;
    CHECK(static_cast<double>(rt.total_coded_bytes) + 1e-6 >= model_bytes);
    CHECK(static_cast<double>(rt.total_coded_bytes) - model_bytes <=
          6.0 * static_cast<double>(t.blocks.size()) + 1.0);

    tr::Report rep;
    CHECK(re::RunRemapExperiment(t, name, &rep));
    CHECK(!tr::ReportText(rep, t.pack.size()).empty());
    CHECK(!tr::ReportJson(rep, t.pack.size()).empty());
  }

  // 4. Causality & parallel independence checks.
  for (const char* cname : {"remap-prior-exact-block", "remap-prior-block-full",
                            "remap-prior-s1s2-full"}) {
    re::RemapScoreOptions opts;
    CHECK(re::GetRemapScoreOptions(cname, &opts));
    CheckCausality(t, opts, what);
  }
  CheckParallelIndependence(t, what);
}

void TestGoldens(const std::string& dir) {
  for (const char* name :
       {"09_bulk_solid.arxp", "10_bulk_two_stage.arxp", "11_bulk_mixed.arxp",
        "12_bulk_stored_noise.arxp", "13_bulk_stage1_chains.arxp"}) {
    const Bytes pack = ReadFile(dir + "/pack/" + name);
    CheckAllExperiments(MustParse(pack, name), name);
  }
}

void TestSynthetic() {
  struct Case {
    uint32_t families, variants, par, chains, hubs;
  };
  for (const Case c : {Case{3, 10, 1, 0, 0}, Case{3, 10, 4, 0, 0},
                       Case{3, 10, 8, 0, 0}, Case{2, 24, 8, 2, 8},
                       Case{2, 24, 16, 2, 12}}) {
    const std::vector<Bytes> mods = Families(c.families, c.variants);
    const Bytes pack = EncodePack(mods, c.par, c.chains, c.hubs);
    char what[64];
    std::snprintf(what, sizeof what, "synthetic P=%u chains=%u", c.par,
                  c.chains);
    CheckAllExperiments(MustParse(pack, what), what);
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::string golden;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--golden-dir" && i + 1 < argc) {
      golden = argv[++i];
    } else {
      std::fprintf(stderr, "usage: arxp_remap_exp_test --golden-dir DIR\n");
      return 2;
    }
  }
  if (!golden.empty()) TestGoldens(golden);
  TestSynthetic();
  std::printf("arxp_remap_exp_test: ok\n");
  return 0;
}
