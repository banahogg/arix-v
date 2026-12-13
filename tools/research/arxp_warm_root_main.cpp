// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: CLI driver for ARXP warm-root oracle, family ablations, and
// round-tripping prototype benchmarks. Trusted local traces/packs only.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include "arxp_warm_root.h"

namespace {

using Bytes = std::vector<uint8_t>;
namespace wr = arixv_trace::warm_root;

bool LoadTrace(const char* path, arixv_trace::Trace* orig,
               arixv_trace::Trace* refit) {
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    std::fprintf(stderr, "cannot open %s\n", path);
    return false;
  }
  Bytes input((std::istreambuf_iterator<char>(f)), {});
  std::string err;
  if (input.size() <= 8 ||
      !(input[3] == 'T'
            ? arixv_trace::Deserialize(input.data(), input.size(), orig, &err)
            : arixv_trace::ParsePack(input.data(), input.size(), orig, &err))) {
    std::fprintf(stderr, "parse %s: %s\n", path, err.c_str());
    return false;
  }
  if (!arixv_trace::RefitOverrides(*orig, refit)) {
    std::fprintf(stderr, "refit %s failed\n", path);
    return false;
  }
  return true;
}

std::vector<std::string> SplitCsv(const std::string& s) {
  std::vector<std::string> out;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, ',')) {
    if (!item.empty()) out.push_back(item);
  }
  return out;
}

int CmdOracle(int argc, char** argv) {
  std::puts(
      "file,raw,v2_bytes,rich_local_bytes,num_roots,standalone_roots,"
      "oracle_warm_v1,oracle_warm_ext,oracle_v1,oracle_v1_ext,"
      "v1_plan_ms,v1_copied_insts,v1_total_insts");
  wr::Policy rich;
  wr::FindPolicy("rich-local", &rich);
  for (int i = 0; i < argc; ++i) {
    arixv_trace::Trace orig, refit;
    if (!LoadTrace(argv[i], &orig, &refit)) return 1;
    size_t raw = 0;
    for (const auto& m : orig.modules) raw += m.size();
    Bytes rich_bytes;
    wr::BakeReport rich_rep;
    if (!wr::BakeWarmPack(refit, rich, &rich_bytes, &rich_rep)) {
      std::fprintf(stderr, "bake rich-local failed on %s\n", argv[i]);
      return 1;
    }
    wr::OracleReport orep;
    if (!wr::EvaluateGlobalOracles(refit, &orep)) {
      std::fprintf(stderr, "oracle failed on %s\n", argv[i]);
      return 1;
    }
    std::printf(
        "%s,%zu,%zu,%zu,%u,%zu,%zu,%zu,%zu,%zu,%.3f,%llu,%llu\n", argv[i], raw,
        orig.pack.size(), rich_bytes.size(), orep.num_roots,
        orep.standalone_root_bytes, orep.global_warm_v1_bytes,
        orep.global_warm_ext_bytes, orep.global_v1_bytes,
        orep.global_v1_ext_bytes, orep.v1_plan_ms,
        static_cast<unsigned long long>(orep.v1_copied_insts),
        static_cast<unsigned long long>(orep.v1_total_insts));
    std::fflush(stdout);
  }
  return 0;
}

int CmdAblateFams(int argc, char** argv) {
  using ::arixv::warm_root::AgePolicy;
  using namespace ::arixv::warm_root;
  struct FamCase {
    const char* name;
    uint8_t wire_mode;
    uint32_t fams;
    AgePolicy age;
    bool s1_model;
    bool s1_bases;
  };
  const std::vector<FamCase> cases = {
      {"pb-cont-cold", 1, kFamNone, AgePolicy::kCarry, false, false},
      {"pb-f-v1-carry", 2, kFamV1, AgePolicy::kCarry, false, false},
      {"pb-f-v1-reset", 2, kFamV1, AgePolicy::kReset, false, false},
      {"pb-f-v1-mid", 2, kFamV1, AgePolicy::kMid, false, false},
      {"pb-f-v1+hdr", 3, kFamV1 | kFamHeader, AgePolicy::kCarry, false, false},
      {"pb-f-v1+id", 3, kFamV1 | kFamIdProbs, AgePolicy::kCarry, false, false},
      {"pb-f-v1+lit", 3, kFamV1 | kFamLiterals, AgePolicy::kCarry, false, false},
      {"pb-f-v1+str", 3, kFamV1 | kFamStrings, AgePolicy::kCarry, false, false},
      {"pb-f-v1+strh", 3, kFamV1 | kFamStrings | kFamStringHist,
       AgePolicy::kCarry, false, false},
      {"pb-f-extprobs", 3, kFamExtProbs, AgePolicy::kCarry, false, false},
      {"pb-f-extall-carry", 3, kFamExtAll, AgePolicy::kCarry, false, false},
      {"pb-f-extall-reset", 3, kFamExtAll, AgePolicy::kReset, false, false},
      {"pb-f-extall-mid", 3, kFamExtAll, AgePolicy::kMid, false, false},
      {"s1s2-f-v1-carry", 2, kFamV1, AgePolicy::kCarry, true, false},
      {"s1s2-f-extprobs", 3, kFamExtProbs, AgePolicy::kCarry, true, false},
      {"s1s2-f-extall-carry", 3, kFamExtAll, AgePolicy::kCarry, true, false},
      {"s1s2-f-extall-mid", 3, kFamExtAll, AgePolicy::kMid, true, false},
  };
  std::puts("file,case,rich_local_bytes,bytes,saved_vs_rich,warm_blocks");
  wr::Policy rich;
  wr::FindPolicy("rich-local", &rich);
  for (int i = 0; i < argc; ++i) {
    arixv_trace::Trace orig, refit;
    if (!LoadTrace(argv[i], &orig, &refit)) return 1;
    Bytes rich_bytes;
    if (!wr::BakeWarmPack(refit, rich, &rich_bytes, nullptr)) return 1;
    std::vector<Bytes> out(orig.modules.size());
    for (size_t k = 0; k < orig.modules.size(); ++k) {
      out[k].resize(orig.modules[k].size());
    }
    for (const auto& fc : cases) {
      wr::Policy p;
      p.name = fc.name;
      p.try_root_modes = {fc.wire_mode};
      p.allow_s1_model = fc.s1_model;
      p.pick_best_s1_model = fc.s1_model;
      p.allow_s1_bases = fc.s1_bases;
      p.override_families = fc.fams;
      p.override_age = fc.age;
      p.use_override = true;
      Bytes baked;
      wr::BakeReport rep;
      if (!wr::BakeWarmPack(refit, p, &baked, &rep)) {
        std::fprintf(stderr, "bake failed %s %s\n", argv[i], fc.name);
        return 1;
      }
      if (!wr::DecodeWarmPack(baked, 2, out, &p) || out != orig.modules) {
        std::fprintf(stderr, "verify failed %s %s\n", argv[i], fc.name);
        return 1;
      }
      const int64_t saved =
          static_cast<int64_t>(rich_bytes.size()) - static_cast<int64_t>(baked.size());
      std::printf("%s,%s,%zu,%zu,%lld,%u\n", argv[i], fc.name,
                  rich_bytes.size(), baked.size(),
                  static_cast<long long>(saved), rep.warm_root_blocks);
    }
    std::fflush(stdout);
  }
  return 0;
}

int CmdBench(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr,
                 "usage: bench <workers> <runs> [--modes=...] [--check-det] "
                 "<files...>\n");
    return 2;
  }
  const unsigned workers = static_cast<unsigned>(std::atoi(argv[0]));
  const int runs = std::atoi(argv[1]);
  if (!workers || workers > 64 || runs < 0) return 2;

  std::vector<std::string> mode_names;
  bool check_det = false;
  int idx = 2;
  while (idx < argc && argv[idx][0] == '-') {
    if (std::strncmp(argv[idx], "--modes=", 8) == 0) {
      mode_names = SplitCsv(argv[idx] + 8);
    } else if (std::strcmp(argv[idx], "--check-det") == 0) {
      check_det = true;
    } else {
      std::fprintf(stderr, "unknown option %s\n", argv[idx]);
      return 2;
    }
    ++idx;
  }

  std::vector<wr::Policy> policies;
  bool include_v2 = false;
  if (mode_names.empty()) {
    include_v2 = true;
    policies = wr::AllPolicies();
  } else {
    for (const auto& name : mode_names) {
      if (name == "v2") {
        include_v2 = true;
        continue;
      }
      wr::Policy p;
      if (!wr::FindPolicy(name, &p)) {
        std::fprintf(stderr, "unknown mode: %s\n", name.c_str());
        return 2;
      }
      policies.push_back(std::move(p));
    }
  }

  std::puts(
      "file,workers,mode,raw,bytes,fallback,warm_blocks,s1_meta_bytes,"
      "s1_model_mem,s1_base_mem,bake_ms,root_plan_ms,root_enc_ms,"
      "copied_insts,total_insts,fnv64,median_ms,q1_ms,q3_ms,"
      "s1_med_ms,pub_med_ms,s2_med_ms");

  auto pool = wr::CreateWorkerPool(workers);
  for (int f = idx; f < argc; ++f) {
    arixv_trace::Trace orig, refit;
    if (!LoadTrace(argv[f], &orig, &refit)) return 1;
    size_t raw = 0;
    std::vector<Bytes> out;
    out.reserve(orig.modules.size());
    for (const auto& m : orig.modules) {
      raw += m.size();
      out.emplace_back(m.size());
    }

    struct Entry {
      std::string name;
      Bytes bytes;
      wr::BakeReport rep;
      std::vector<double> tot, s1, pub, s2;
    };
    std::vector<Entry> entries;
    if (include_v2) {
      entries.push_back({"v2", orig.pack, {}, {}, {}, {}, {}});
    }
    for (const auto& p : policies) {
      Entry e;
      e.name = p.name;
      if (!wr::BakeWarmPack(refit, p, &e.bytes, &e.rep)) {
        std::fprintf(stderr, "bake failed %s %s\n", argv[f], p.name);
        return 1;
      }
      if (e.bytes.size() > orig.pack.size()) {
        std::fprintf(stderr, "size regression vs v2 %s %s\n", argv[f], p.name);
        return 1;
      }
      if (check_det) {
        Bytes again;
        if (!wr::BakeWarmPack(refit, p, &again, nullptr) || again != e.bytes) {
          std::fprintf(stderr, "nondeterministic %s %s\n", argv[f], p.name);
          return 1;
        }
      }
      entries.push_back(std::move(e));
    }

    // 1 warmup + `runs` timed runs, rotating which mode goes first (same
    // protocol as arxp_live.cpp).
    for (int r = 0; r <= runs; ++r) {
      for (size_t j = 0; j < entries.size(); ++j) {
        auto& e = entries[(static_cast<size_t>(r) + j) % entries.size()];
        if (r == 0) {
          for (auto& m : out) std::fill(m.begin(), m.end(), 0xa5);
        }
        wr::DecodeTimings dt{};
        const bool ok =
            wr::DecodeWarmPackWithPool(e.bytes, *pool, out, nullptr, &dt);
        if (!ok || out != orig.modules) {
          std::fprintf(stderr, "decode mismatch %s %s ok=%d\n", argv[f],
                       e.name.c_str(), ok ? 1 : 0);
          return 1;
        }
        if (r > 0) {
          e.tot.push_back(dt.total_ms);
          e.s1.push_back(dt.stage1_ms);
          e.pub.push_back(dt.publish_ms);
          e.s2.push_back(dt.stage2_ms);
        }
      }
    }

    for (auto& e : entries) {
      double med = 0, q1 = 0, q3 = 0, s1m = 0, pubm = 0, s2m = 0;
      if (runs > 0) {
        std::sort(e.tot.begin(), e.tot.end());
        std::sort(e.s1.begin(), e.s1.end());
        std::sort(e.pub.begin(), e.pub.end());
        std::sort(e.s2.begin(), e.s2.end());
        med = e.tot[runs / 2];
        q1 = e.tot[runs / 4];
        q3 = e.tot[runs * 3 / 4];
        s1m = e.s1[runs / 2];
        pubm = e.pub[runs / 2];
        s2m = e.s2[runs / 2];
      }
      std::printf(
          "%s,%u,%s,%zu,%zu,%u,%u,%u,%zu,%zu,%.3f,%.3f,%.3f,%llu,%llu,"
          "%016llx,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f\n",
          argv[f], workers, e.name.c_str(), raw, e.bytes.size(),
          e.rep.block_fallbacks_to_v2, e.rep.warm_root_blocks,
          e.rep.s1_meta_bytes, e.rep.s1_model_mem_bytes,
          e.rep.s1_base_mem_bytes, e.rep.bake_ms, e.rep.root_plan_ms,
          e.rep.root_encode_ms,
          static_cast<unsigned long long>(e.rep.root_copied_insts),
          static_cast<unsigned long long>(e.rep.root_total_insts),
          static_cast<unsigned long long>(wr::Fnv1a64(e.bytes)), med, q1, q3,
          s1m, pubm, s2m);
    }
    std::fflush(stdout);
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr,
                 "usage:\n"
                 "  %s oracle <files...>\n"
                 "  %s ablate-fams <files...>\n"
                 "  %s bench <workers> <runs> [--modes=...] [--check-det] "
                 "<files...>\n",
                 argv[0], argv[0], argv[0]);
    return 2;
  }
  if (std::strcmp(argv[1], "oracle") == 0) return CmdOracle(argc - 2, argv + 2);
  if (std::strcmp(argv[1], "ablate-fams") == 0) {
    return CmdAblateFams(argc - 2, argv + 2);
  }
  if (std::strcmp(argv[1], "bench") == 0) return CmdBench(argc - 2, argv + 2);
  std::fprintf(stderr, "unknown subcommand %s\n", argv[1]);
  return 2;
}
