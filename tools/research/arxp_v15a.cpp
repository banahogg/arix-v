// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
// Research only (docs/development/arxp-v15a.md): encoder-only choices for the
// frozen ARXP v1 format. Every pack it writes is a plain v1 pack that the
// locked v1 decoder reads; nothing here changes the production encoder.
//
//   arixv_arxp_v15a run [--out DIR] [--label NAME] [--det] [--best NAME]
//       --variant SPEC... P @LIST|FILES...
//
// SPEC is NAME[:key=value,...][/key=value,...]... The first group holds the
// pack-level keys and the primary planner knobs; each further '/' group adds
// a per-block alternative (EncodeParams::v1_tuning). NAME "v1" with no keys
// is the locked encoder (null tuning).
//   pack level: warm=0|1 (codec WARM flag, default 1), order=0|1 (stage-2
//               grouping forest), coding=0|1|2 (coding order in a block),
//               hubs=0|1 (stage-1 choice)
//   planner:    lit (permille), bias (millibits), depth, pref, cost=0|1
// Each variant is timed (encode only), decoded with the current decoder and
// compared with the inputs; --det encodes it a second time and compares.
// The CSV row per variant is
//   label,P,variant,bytes,encode_ms,s1,s2,stored,largest_block,stage1_bytes,
//   crit_bytes,implicit,wins
// crit_bytes models decode latency by decoded bytes: the largest stage-1
// block plus a largest-first list schedule of the stage-2 blocks on
// min(P, blocks) workers. wins counts the winning alternative per coded
// block. --best NAME adds a row with the smallest variant and the summed
// encode time of all variants (a bounded whole-pack search).
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "arixv/arixv.h"
#include "pack.h"

namespace {
namespace pk = ::arixv::pack;
using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;

bool ReadAll(const std::string& path, Bytes* out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  out->assign(std::istreambuf_iterator<char>(f), {});
  return true;
}
bool WriteAll(const std::string& path, const Bytes& b) {
  std::ofstream f(path, std::ios::binary);
  f.write(reinterpret_cast<const char*>(b.data()),
          static_cast<std::streamsize>(b.size()));
  return bool(f);
}

struct Variant {
  std::string name;
  bool production = false;
  uint8_t codec = pk::kCodecWarm;
  pk::V1Tuning tuning;
};

bool ParseKnob(const std::string& kv, Variant* v, pk::V1PlanKnobs* k,
               bool pack_level) {
  const size_t eq = kv.find('=');
  if (eq == std::string::npos) return false;
  const std::string key = kv.substr(0, eq);
  const long long val = std::strtoll(kv.c_str() + eq + 1, nullptr, 10);
  if (key == "lit") {
    k->lit_pm = static_cast<int32_t>(val);
  } else if (key == "bias") {
    k->bias_q16 = val * 65536 / 1000;  // millibits -> Q16 bits
  } else if (key == "depth") {
    k->depth = static_cast<uint32_t>(val);
  } else if (key == "pref") {
    k->pref = static_cast<uint32_t>(val);
  } else if (key == "pmax") {
    k->pref_max = static_cast<uint32_t>(val);
  } else if (key == "cost") {
    k->cost = static_cast<uint8_t>(val);
  } else if (pack_level && key == "warm") {
    v->codec = val ? pk::kCodecWarm : 0;
  } else if (pack_level && key == "order") {
    v->tuning.order = static_cast<uint8_t>(val);
  } else if (pack_level && key == "hubs") {
    v->tuning.hubs = static_cast<uint8_t>(val);
  } else if (pack_level && key == "coding") {
    v->tuning.coding = static_cast<uint8_t>(val);
  } else {
    return false;
  }
  return true;
}

bool ParseVariant(const std::string& spec, Variant* v) {
  const size_t colon = spec.find(':');
  v->name = spec.substr(0, colon);
  if (colon == std::string::npos) {
    v->production = v->name == "v1";
    return true;
  }
  std::string rest = spec.substr(colon + 1);
  size_t group = 0;
  std::stringstream gs(rest);
  std::string g;
  while (std::getline(gs, g, '/')) {
    pk::V1PlanKnobs* k = &v->tuning.plan;
    if (group > 0) {
      v->tuning.alternatives.emplace_back();
      k = &v->tuning.alternatives.back();
    }
    std::stringstream ks(g);
    std::string kv;
    while (std::getline(ks, kv, ',')) {
      if (kv.empty()) continue;
      if (!ParseKnob(kv, v, k, group == 0)) return false;
    }
    ++group;
  }
  return true;
}

bool Encode(const std::vector<pk::ModuleView>& views, uint32_t par,
            const Variant& v, Bytes* out, std::vector<uint32_t>* wins) {
  pk::EncodeParams p;
  p.parallelism = par;
  p.bulk = pk::kBulkOff;
  p.codec_flags = v.codec;
  pk::V1Tuning tu = v.tuning;
  tu.wins = wins;
  if (!v.production) p.v1_tuning = &tu;
  return pk::Encode(views.data(), views.size(), p, out, nullptr) ==
         ARIXV_STATUS_OK;
}

bool Verify(const Bytes& pack, const std::vector<Bytes>& mods) {
  std::vector<Bytes> out(mods.size());
  std::vector<void*> ptr;
  std::vector<size_t> cap;
  for (size_t k = 0; k < mods.size(); ++k) {
    out[k].assign(mods[k].size() + 1, 0xa5);
    ptr.push_back(out[k].data());
    cap.push_back(out[k].size());
  }
  arixv_pack_outputs o{sizeof(o), static_cast<uint32_t>(mods.size()),
                       ptr.data(), cap.data()};
  if (arixv_pack_decode(pack.data(), pack.size(), &o, nullptr) !=
      ARIXV_STATUS_OK) {
    return false;
  }
  for (size_t k = 0; k < mods.size(); ++k) {
    if (!std::equal(mods[k].begin(), mods[k].end(), out[k].begin())) {
      return false;
    }
  }
  return pack.size() > 4 && pack[4] == pk::kVersion;
}

// The modules of a (trusted, locally built) pack, in original order.
bool AppendPackModules(const Bytes& pack, std::vector<Bytes>* mods) {
  arixv_pack_info info{};
  info.struct_size = sizeof(info);
  if (arixv_pack_inspect(pack.data(), pack.size(), &info) != ARIXV_STATUS_OK) {
    return false;
  }
  std::vector<arixv_pack_module_info> mi(info.module_count);
  if (arixv_pack_inspect_modules(pack.data(), pack.size(), mi.data(),
                                 info.module_count) != ARIXV_STATUS_OK) {
    return false;
  }
  std::vector<Bytes> out(info.module_count);
  std::vector<void*> ptr;
  std::vector<size_t> cap;
  for (size_t k = 0; k < out.size(); ++k) {
    out[k].resize(static_cast<size_t>(mi[k].size));
    ptr.push_back(out[k].empty() ? nullptr : out[k].data());
    cap.push_back(out[k].size());
  }
  arixv_pack_outputs o{sizeof(o), info.module_count, ptr.data(), cap.data()};
  if (arixv_pack_decode(pack.data(), pack.size(), &o, nullptr) !=
      ARIXV_STATUS_OK) {
    return false;
  }
  for (auto& m : out) mods->push_back(std::move(m));
  return true;
}

bool SameKnobs(const pk::V1PlanKnobs& a, const pk::V1PlanKnobs& b) {
  return a.lit_pm == b.lit_pm && a.bias_q16 == b.bias_q16 &&
         a.depth == b.depth && a.pref == b.pref && a.pref_max == b.pref_max &&
         a.cost == b.cost;
}
bool SameIgnoringHubs(const Variant& a, const Variant& b) {
  if (a.production || b.production) return a.production == b.production;
  if (a.codec != b.codec || a.tuning.order != b.tuning.order ||
      a.tuning.coding != b.tuning.coding ||
      !SameKnobs(a.tuning.plan, b.tuning.plan) ||
      a.tuning.alternatives.size() != b.tuning.alternatives.size()) {
    return false;
  }
  for (size_t i = 0; i < a.tuning.alternatives.size(); ++i) {
    if (!SameKnobs(a.tuning.alternatives[i], b.tuning.alternatives[i])) {
      return false;
    }
  }
  return true;
}
// The production stage-1 count rule (EncodeV1): none at P = 1 or for fewer
// than four modules.
bool NoStage1(uint32_t par, size_t count) {
  const uint64_t p = std::min<uint64_t>(par ? par : 8, count);
  return p <= 1 || count / 4 == 0;
}

struct Shape {
  uint32_t s1 = 0, s2 = 0, stored = 0;
  uint64_t largest = 0, stage1 = 0, crit = 0;
  bool implicit = false;
};

Shape ShapeOf(const Bytes& pack, uint32_t par) {
  Shape s;
  arixv_pack_info info{};
  info.struct_size = sizeof(info);
  if (arixv_pack_inspect(pack.data(), pack.size(), &info) != ARIXV_STATUS_OK) {
    return s;
  }
  std::vector<arixv_pack_module_info> mi(info.module_count);
  arixv_pack_inspect_modules(pack.data(), pack.size(), mi.data(),
                             info.module_count);
  s.s1 = info.stage1_block_count;
  s.s2 = info.stage2_block_count;
  s.implicit = (pack[5] & pk::kPackImplicitOrder) != 0;
  std::vector<uint64_t> b1(s.s1, 0), b2(s.s2, 0);
  for (const auto& m : mi) {
    (m.stage == ARIXV_PACK_STAGE_1 ? b1 : b2)[m.block_index] += m.size;
  }
  for (uint64_t b : b1) {
    s.largest = std::max(s.largest, b);
    s.stage1 += b;
  }
  uint64_t s1_max = 0;
  for (uint64_t b : b1) s1_max = std::max(s1_max, b);
  for (uint64_t b : b2) s.largest = std::max(s.largest, b);
  // Stored flags from the block-length varints after the module table.
  size_t at = 8;
  auto var = [&]() {
    uint64_t v = 0;
    for (int sh = 0; at < pack.size(); sh += 7) {
      const uint8_t c = pack[at++];
      v |= uint64_t{c & 0x7fu} << sh;
      if (!(c & 0x80)) break;
    }
    return v;
  };
  const uint64_t m = var();
  var();
  var();
  for (uint64_t k = 0; k < m; ++k) {
    var();
    var();
  }
  if (!s.implicit) {
    for (uint64_t k = 0; k < m; ++k) var();
  }
  for (uint32_t b = 0; b < s.s1 + s.s2; ++b) s.stored += var() & 1;
  std::vector<uint64_t> sorted = b2;
  std::sort(sorted.rbegin(), sorted.rend());
  const size_t w = std::max<size_t>(1, std::min<size_t>(par, sorted.size()));
  std::vector<uint64_t> load(w, 0);
  for (uint64_t b : sorted) *std::min_element(load.begin(), load.end()) += b;
  s.crit = s1_max + *std::max_element(load.begin(), load.end());
  return s;
}

int Run(int argc, char** argv) {
  std::string out_dir, label = "pack", best_name;
  bool det = false;
  std::vector<Variant> variants;
  int i = 2;
  for (; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--out" && i + 1 < argc) {
      out_dir = argv[++i];
    } else if (a == "--label" && i + 1 < argc) {
      label = argv[++i];
    } else if (a == "--best" && i + 1 < argc) {
      best_name = argv[++i];
    } else if (a == "--det") {
      det = true;
    } else if (a == "--variant" && i + 1 < argc) {
      Variant v;
      if (!ParseVariant(argv[++i], &v)) {
        std::fprintf(stderr, "bad variant %s\n", argv[i]);
        return 2;
      }
      variants.push_back(std::move(v));
    } else {
      break;
    }
  }
  if (i >= argc || variants.empty()) return 2;
  const uint32_t par = static_cast<uint32_t>(std::atoi(argv[i++]));
  std::vector<std::string> files;
  for (; i < argc; ++i) {
    const std::string a = argv[i];
    if (!a.empty() && a[0] == '@') {
      std::ifstream l(a.substr(1));
      std::string line;
      while (std::getline(l, line)) {
        if (!line.empty()) files.push_back(line);
      }
    } else {
      files.push_back(a);
    }
  }
  std::vector<Bytes> mods;
  for (const std::string& f : files) {
    Bytes b;
    if (!ReadAll(f, &b)) {
      std::fprintf(stderr, "cannot read %s\n", f.c_str());
      return 2;
    }
    const bool is_pack = f.size() > 5 && f.compare(f.size() - 5, 5, ".arxp") == 0;
    if (!is_pack || !AppendPackModules(b, &mods)) mods.push_back(std::move(b));
  }
  std::vector<pk::ModuleView> views(mods.size());
  for (size_t k = 0; k < mods.size(); ++k) {
    views[k] = {mods[k].data(), mods[k].size()};
  }
  if (views.empty()) return 2;
  size_t best = 0;
  double total_ms = 0;
  std::vector<Bytes> packs(variants.size());
  for (size_t vi = 0; vi < variants.size(); ++vi) {
    const Variant& v = variants[vi];
    std::vector<uint32_t> wins;
    // Without stage 1 the hub choice is moot: a search would not encode a
    // variant that differs from an earlier one only in `hubs`.
    size_t reuse = vi;
    if (NoStage1(par, views.size())) {
      for (size_t j = 0; j < vi && reuse == vi; ++j) {
        if (SameIgnoringHubs(variants[j], v)) reuse = j;
      }
    }
    const auto t0 = Clock::now();
    if (reuse != vi) {
      packs[vi] = packs[reuse];
    } else if (!Encode(views, par, v, &packs[vi], &wins)) {
      std::fprintf(stderr, "%s %s: encode failed\n", label.c_str(),
                   v.name.c_str());
      return 1;
    }
    const double ms =
        reuse != vi ? 0.0
                    : std::chrono::duration<double, std::milli>(Clock::now() -
                                                                t0)
                          .count();
    total_ms += ms;
    if (!Verify(packs[vi], mods)) {
      std::fprintf(stderr, "%s %s: decode mismatch\n", label.c_str(),
                   v.name.c_str());
      return 1;
    }
    if (det) {
      Bytes again;
      std::vector<uint32_t> w2;
      if (!Encode(views, par, v, &again, &w2) || again != packs[vi]) {
        std::fprintf(stderr, "%s %s: not deterministic\n", label.c_str(),
                     v.name.c_str());
        return 1;
      }
    }
    if (!out_dir.empty() &&
        !WriteAll(out_dir + "/" + label + "-p" + std::to_string(par) + "." +
                      v.name + ".arxp",
                  packs[vi])) {
      return 1;
    }
    std::vector<uint32_t> hist(1 + v.tuning.alternatives.size(), 0);
    for (uint32_t w : wins) ++hist[w];
    std::string hs;
    for (size_t h = 0; h < hist.size(); ++h) {
      hs += (h ? ":" : "") + std::to_string(hist[h]);
    }
    const Shape s = ShapeOf(packs[vi], par);
    std::printf("%s,%u,%s,%zu,%.2f,%u,%u,%u,%llu,%llu,%llu,%d,%s\n",
                label.c_str(), par, v.name.c_str(), packs[vi].size(), ms, s.s1,
                s.s2, s.stored, static_cast<unsigned long long>(s.largest),
                static_cast<unsigned long long>(s.stage1),
                static_cast<unsigned long long>(s.crit), s.implicit ? 1 : 0,
                hs.c_str());
    std::fflush(stdout);
    if (packs[vi].size() < packs[best].size()) best = vi;
  }
  if (!best_name.empty()) {
    const Shape s = ShapeOf(packs[best], par);
    std::printf("%s,%u,%s,%zu,%.2f,%u,%u,%u,%llu,%llu,%llu,%d,%s\n",
                label.c_str(), par, best_name.c_str(), packs[best].size(),
                total_ms, s.s1, s.s2, s.stored,
                static_cast<unsigned long long>(s.largest),
                static_cast<unsigned long long>(s.stage1),
                static_cast<unsigned long long>(s.crit), s.implicit ? 1 : 0,
                variants[best].name.c_str());
    if (!out_dir.empty() &&
        !WriteAll(out_dir + "/" + label + "-p" + std::to_string(par) + "." +
                      best_name + ".arxp",
                  packs[best])) {
      return 1;
    }
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && std::strcmp(argv[1], "run") == 0) return Run(argc, argv);
  std::fprintf(stderr,
               "usage: %s run [--out DIR] [--label NAME] [--det] [--best NAME]"
               " --variant SPEC... P @LIST|FILES...\n",
               argv[0]);
  return 2;
}
