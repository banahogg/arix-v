// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: tests for the patch-position experiment
// (tools/research/arxp_patch_pos.h,
// docs/development/arxp-patch-positions.md).
//
//   arxp_patch_pos_test --golden-dir tests/golden [--trace FILE.arxt ...]
//
// On the v2 golden packs, synthetic variant families and any traces given:
//   - baseline: the "base" scheme replays the pack's has_patches,
//     num_patches and patch_skip model bits exactly, block by block and
//     field by field, so savings are measured against the real coding;
//   - round trip: every scheme encodes the positions with a real range
//     coder and decodes them from the decoder-available SpanInputs alone
//     (plus the values of spans already decoded);
//   - causality: changing everything a decoder has not seen when it reaches
//     span k (the patches of span k and later, the rest of the member, later
//     members) leaves every SpanInput up to span k unchanged;
//   - accounting identities of the hypothetical format option.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "arixv/arixv.h"
#include "arxp_patch_pos.h"
#include "arxp_trace.h"
#include "pack.h"
#include "test_util.h"

namespace {

namespace tr = arixv_trace;
namespace pos = arixv_trace::pos;
namespace pk = arixv::pack;
using Bytes = std::vector<uint8_t>;

Bytes ReadFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  CHECK(static_cast<bool>(f));
  return Bytes(std::istreambuf_iterator<char>(f),
               std::istreambuf_iterator<char>());
}

// ---- Synthetic variant families (as in arxp_trace_test) ----------------------
uint32_t Op(uint16_t opcode, uint16_t words) {
  return (static_cast<uint32_t>(words) << 16) | opcode;
}
struct Rng {
  uint64_t x;
  uint32_t Below(uint32_t n) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return static_cast<uint32_t>(x >> 32) % n;
  }
};
// Variants share instructions; they shift later IDs (remap runs), retarget
// operands (ID patches, some repeated per value) and change constants
// (patches outside ID positions).
Bytes Variant(uint32_t family, uint32_t variant) {
  Rng shape{0x9e3779b97f4a7c15ull + family * 7919ull};
  Rng var{0xc2b2ae3d27d4eb4full + family * 104729ull + variant * 31ull};
  std::vector<uint32_t> b;
  uint32_t next = 1;
  const uint32_t t_void = next++, t_fn = next++, t_f32 = next++, t_ptr = next++;
  b.insert(b.end(), {Op(17, 2), 1, Op(14, 3), 0, 1, Op(19, 2), t_void});
  b.insert(b.end(), {Op(33, 3), t_fn, t_void, Op(22, 3), t_f32, 32});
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
  next += variant % 3;
  const uint32_t fn = next++;
  b.insert(b.end(), {Op(54, 5), t_void, fn, 0, t_fn, Op(248, 2), next++});
  const uint32_t swapped = values[var.Below(8)];
  const uint32_t n = 60 + shape.Below(40);
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t kind = shape.Below(4);
    if (kind == 0) {
      values.push_back(next);
      b.insert(b.end(), {Op(61, 4), t_f32, next++, vars[shape.Below(4)]});
    } else {
      const uint32_t sz = static_cast<uint32_t>(values.size());
      uint32_t x = values[sz - 1 - shape.Below(std::min<uint32_t>(sz, 6))];
      uint32_t y = values[sz - 1 - shape.Below(std::min<uint32_t>(sz, 12))];
      if (var.Below(10) == 0) y = values[var.Below(sz)];
      if (x == values[shape.Below(8)] && var.Below(2)) x = swapped;
      values.push_back(next);
      b.insert(b.end(), {Op(kind == 1 ? 129 : 133, 5), t_f32, next++, x, y});
    }
  }
  b.insert(b.end(), {Op(253, 1), Op(56, 1)});
  Bytes out;
  for (uint32_t w : std::vector<uint32_t>{0x07230203u, 0x00010300u, 0, next, 0}) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(w >> (8 * i)));
  }
  for (uint32_t w : b) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(w >> (8 * i)));
  }
  return out;
}

Bytes EncodeFamilies(uint32_t families, uint32_t variants, uint32_t par) {
  std::vector<Bytes> mods;
  for (uint32_t f = 0; f < families; ++f) {
    for (uint32_t k = 0; k < variants; ++k) mods.push_back(Variant(f, k));
  }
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

const char* const kSchemes[] = {
    "base",
    "base+has",
    "idskip",
    "idskip+has",
    "flags",
    "flags:hm",
    "flags/k:hm,prev",
    "flags+has:hm,hb,role,prev,remap,gap,tgt",
    "flags/k+has:hm,hb,role,prev,remap,gap,tgt",
    "hybrid",
    "hybrid/3+has:hm,prev",
    "hybrid/3+has:hm,prev,remap",
    "hybrid+has:hm,hb,role,prev,tgt",
    "oracle-id",
};

struct Seen {
  uint64_t patches = 0, id_patches = 0, non_id_patches = 0, all_sites_spans = 0;
} g_seen;

// Every SpanInput as a flat log, with the log size after each span.
struct InputLog {
  std::vector<uint64_t> log;
  std::vector<size_t> end;
};
// With `leak`, each span also logs its member's last word, which a decoder
// has not decoded yet: the check must catch that.
InputLog LogInputs(const tr::Trace& t, bool leak = false) {
  InputLog l;
  pos::ForEachSpan(t, [&](const pos::SpanInput& in, const std::vector<uint32_t>&,
                          const std::vector<uint32_t>&) {
    l.log.insert(l.log.end(), {in.block, in.member, in.base_member, in.slot,
                               in.num_slots, in.len, in.base_max_id,
                               uint64_t{in.remap}, in.sites.size()});
    if (leak) {
      const tr::Member& m = t.members[in.member];
      const uint32_t* body = reinterpret_cast<const uint32_t*>(
                                 t.modules[m.module].data()) + 5;
      l.log.push_back(body[m.size / 4 - 6]);  // the member's last word
    }
    for (const pos::Site& s : in.sites) {
      l.log.insert(l.log.end(), {s.rel, s.base_value, s.mapped,
                                 uint64_t{s.role}, uint64_t{s.gap}});
    }
    l.end.push_back(l.log.size());
  });
  return l;
}

// Lookahead regression for the inputs: everything a decoder has not seen
// at span k (its patches and later ones, its member's words from the span
// on, every later member's bytes, the oracle) must not change any
// SpanInput up to and including span k.
void CheckCausal(const tr::Trace& t, const char* what) {
  const InputLog ref = LogInputs(t);
  const InputLog ref_leak = LogInputs(t, true);
  bool leak_caught = false;
  if (ref.end.size() < 4) return;
  // Copy spans in decode order.
  std::vector<uint32_t> copy_spans, span_member;
  for (uint32_t mi = 0; mi < t.members.size(); ++mi) {
    const tr::Member& m = t.members[mi];
    if (m.kind != tr::Kind::kDelta || t.blocks[m.block].stored) continue;
    for (uint32_t s = m.first_span; s < m.first_span + m.num_spans; ++s) {
      if (t.spans[s].copy) {
        copy_spans.push_back(s);
        span_member.push_back(mi);
      }
    }
  }
  CHECK(copy_spans.size() == ref.end.size());
  for (size_t k : {size_t{1}, copy_spans.size() / 2, copy_spans.size() - 2}) {
    tr::Trace u = t;
    const tr::Span& sk = u.spans[copy_spans[k]];
    const uint32_t mk = span_member[k];
    for (size_t p = sk.first_patch; p < u.patches.size(); ++p) {
      u.patches[p].off ^= 1;
      u.patches[p].actual ^= 0x5a5a5u;
    }
    uint32_t* body =
        reinterpret_cast<uint32_t*>(u.modules[u.members[mk].module].data()) + 5;
    const uint32_t words = static_cast<uint32_t>(u.members[mk].size / 4 - 5);
    for (uint32_t w = sk.at; w < words; ++w) body[w] ^= 0x3c3c3u;
    for (uint32_t mi = mk + 1; mi < u.members.size(); ++mi) {
      Bytes& b = u.modules[u.members[mi].module];
      std::fill(b.begin(), b.end(), uint8_t{0xa5});
    }
    u.oracle.have_standalone = true;
    u.oracle.standalone_bytes.assign(u.modules.size(), 12345);
    const InputLog mut = LogInputs(u);
    const size_t prefix = ref.end[k];
    if (!(mut.log.size() >= prefix &&
          std::equal(ref.log.begin(), ref.log.begin() + prefix, mut.log.begin()))) {
      std::fprintf(stderr, "%s: span inputs up to span %zu depend on later data\n",
                   what, k);
      CHECK(false);
    }
    const InputLog mut_leak = LogInputs(u, true);
    const size_t lp = ref_leak.end[k];
    leak_caught |= !(mut_leak.log.size() >= lp &&
                     std::equal(ref_leak.log.begin(), ref_leak.log.begin() + lp,
                                mut_leak.log.begin()));
  }
  // The check is sensitive: an input that reads the undecoded target fails.
  CHECK(leak_caught);
}

void CheckScheme(const tr::Trace& t, const char* spec, const char* what) {
  pos::Scheme s;
  std::string err;
  CHECK(pos::ParseScheme(spec, &s, &err));
  const pos::PosScore sc = pos::ScorePositions(t, s);
  // The reference coder always reproduces the pack.
  if (!sc.baseline_reproduced) {
    std::fprintf(stderr, "%s: %s: baseline not reproduced\n", what, spec);
    CHECK(false);
  }
  if (std::string(spec) == "base") {
    CHECK(sc.scheme_bits == sc.baseline_bits);
    CHECK(sc.coding_saving_bytes == 0);
    CHECK(sc.scheme_decisions == sc.baseline_decisions);
    CHECK(sc.blocks_selected == 0);
  }
  // Accounting identities.
  const double eps = 1e-6;
  CHECK(std::fabs(sc.always_net_bytes -
                  (sc.coding_saving_bytes - sc.mode_blocks / 8.0 -
                   static_cast<double>(sc.always_framing_bytes))) < eps);
  CHECK(std::fabs(sc.free_bound_bytes - sc.baseline_bits / 8) < eps);
  // Selecting per block never codes more than always-on (framing aside).
  CHECK(sc.select_net_bytes + static_cast<double>(sc.select_framing_bytes) >=
        sc.always_net_bytes + static_cast<double>(sc.always_framing_bytes) - eps);
  CHECK(sc.select_net_bytes + static_cast<double>(sc.select_framing_bytes) >=
        -static_cast<double>(sc.mode_blocks) / 8.0 - eps);
  double sum_base = 0, sum_mine = 0;
  for (const pos::BlockCost& b : sc.blocks) {
    sum_base += b.baseline_bits;
    sum_mine += b.scheme_bits;
  }
  CHECK(std::fabs(sum_base - sc.baseline_bits) < eps);
  CHECK(std::fabs(sum_mine - sc.scheme_bits) < eps);
  if (!pos::Decodable(s)) {
    CHECK(!pos::RoundTrip(t, s, &err));  // refused: an oracle bound
    // Free ID-site positions cost no more than ID-site skips.
    pos::Scheme idskip;
    CHECK(pos::ParseScheme("idskip", &idskip, &err));
    CHECK(sc.scheme_bits <= pos::ScorePositions(t, idskip).scheme_bits + eps);
  } else if (!pos::RoundTrip(t, s, &err)) {
    std::fprintf(stderr, "%s: %s\n", what, err.c_str());
    CHECK(false);
  }
}

void CheckTrace(const tr::Trace& t, const char* what) {
  pos::ForEachSpan(t, [&](const pos::SpanInput& in,
                          const std::vector<uint32_t>& offs,
                          const std::vector<uint32_t>& vals) {
    CHECK(offs.size() == vals.size());
    size_t k = 0;
    for (size_t i = 0; i < offs.size(); ++i) {
      CHECK(offs[i] < in.len);
      if (i) CHECK(offs[i] > offs[i - 1]);
      while (k < in.sites.size() && in.sites[k].rel < offs[i]) ++k;
      const bool at_site = k < in.sites.size() && in.sites[k].rel == offs[i];
      ++(at_site ? g_seen.id_patches : g_seen.non_id_patches);
      ++g_seen.patches;
    }
    if (!in.sites.empty() && in.sites.size() == in.len) ++g_seen.all_sites_spans;
    for (size_t i = 1; i < in.sites.size(); ++i) {
      CHECK(in.sites[i].rel > in.sites[i - 1].rel);
    }
  });
  for (const char* spec : kSchemes) CheckScheme(t, spec, what);
  CheckCausal(t, what);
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

void TestSpecs() {
  pos::Scheme s;
  std::string err;
  CHECK(pos::ParseScheme("flags/k+has:hm,hb,role", &s, &err));
  CHECK(s.kind == pos::Scheme::kFlags && s.count_first && s.ctx_has);
  CHECK(s.ctx == (pos::kHistMember | pos::kHistBlock | pos::kRole));
  CHECK(pos::NeedsFraming(s));
  CHECK(!pos::ParseScheme("idskip/k", &s, &err));
  CHECK(!pos::ParseScheme("flags/3", &s, &err));
  CHECK(!pos::ParseScheme("oracle-id:hm", &s, &err));
  CHECK(pos::ParseScheme("oracle-id", &s, &err) && !pos::Decodable(s));
  CHECK(!pos::ParseScheme("base:hm", &s, &err));
  CHECK(!pos::ParseScheme("flags:nope", &s, &err));
  CHECK(!pos::ParseScheme("other", &s, &err));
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
                   "usage: arxp_patch_pos_test --golden-dir DIR [--trace F]...\n");
      return 2;
    }
  }
  TestSpecs();
  if (!golden.empty()) {
    for (const char* name :
         {"09_bulk_solid.arxp", "10_bulk_two_stage.arxp", "11_bulk_mixed.arxp",
          "12_bulk_stored_noise.arxp", "13_bulk_stage1_chains.arxp"}) {
      const Bytes pack = ReadFile(golden + "/pack/" + name);
      CheckTrace(MustParse(pack, name), name);
    }
  }
  for (uint32_t par : {1u, 4u, 8u}) {
    char what[48];
    std::snprintf(what, sizeof what, "synthetic P=%u", par);
    CheckTrace(MustParse(EncodeFamilies(3, 10, par), what), what);
  }
  for (const std::string& p : traces) {
    const Bytes data = ReadFile(p);
    tr::Trace t;
    std::string err;
    CHECK(tr::Deserialize(data.data(), data.size(), &t, &err));
    CheckTrace(t, p.c_str());
  }
  CHECK(g_seen.id_patches > 0 && g_seen.non_id_patches > 0);
  std::printf("arxp_patch_pos_test: ok (%llu patches: %llu at ID sites, %llu "
              "elsewhere)\n",
              static_cast<unsigned long long>(g_seen.patches),
              static_cast<unsigned long long>(g_seen.id_patches),
              static_cast<unsigned long long>(g_seen.non_id_patches));
  return 0;
}
