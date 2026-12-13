// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
// Research only. Trusted local traces.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#include "arxp_live.h"
#include "arxp_span_map.h"

using namespace arixv_trace;
namespace sm = arixv_trace::span_map;
namespace jt = arixv_trace::joint;

enum : unsigned { kR = 1, kN = 2, kNP = 4, kRM = 8, kHD = 16, kRD = 32, kLC = 64 };
template <unsigned F>
std::unique_ptr<jt::PatchStream> Make() {
  sm::Options o;
  o.repeat = F & kR;
  o.near = F & (kN | kNP);
  o.near_pos = F & kNP;
  o.r_merge = F & kRM;
  o.hot_dev = F & kHD;
  o.r_dev_only = F & kRD;
  o.lazy_ctx = F & kLC;
  return sm::MakeCoder(o);
}
struct Variant {
  const char* name;
  jt::Factory factory;
  jt::Factory alt = nullptr;  // per-block choice, mode bit 4
};
static const Variant kVariants[] = {
    {"rich-local", jt::MakeStream},
    {"seq", Make<0>},
    {"repeat", Make<kR>},
    {"near", Make<kN>},
    {"repeat+near", Make<kR | kN>},
    {"repeat1", Make<kR | kRM>},
    {"repeat1+near", Make<kR | kRM | kN>},
    {"repeat1+nearpos", Make<kR | kRM | kNP>},
    {"repeat1+near+hotdev", Make<kR | kRM | kN | kHD>},
    {"repeat1+hotdev", Make<kR | kRM | kHD>},
    {"rdev", Make<kR | kRD>},
    {"rdev+near", Make<kR | kRD | kN>},
    {"rdev+nearpos", Make<kR | kRD | kNP>},
    {"repeat+near+lc", Make<kR | kN | kLC>},
    {"sel:repeat+near+lc", jt::MakeStream, Make<kR | kN | kLC>},
    {"sel:repeat", jt::MakeStream, Make<kR>},
    {"sel:repeat+near", jt::MakeStream, Make<kR | kN>},
    {"sel:repeat+nearpos", jt::MakeStream, Make<kR | kNP>},
};

static bool Load(const char* path, bool refit, Trace* out) {
  std::ifstream f(path, std::ios::binary);
  std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), {});
  Trace t;
  std::string err;
  if (b.size() < 8 ||
      !(b[3] == 'T' ? Deserialize(b.data(), b.size(), &t, &err)
                    : ParsePack(b.data(), b.size(), &t, &err))) {
    std::fprintf(stderr, "%s: %s\n", path, err.c_str());
    return false;
  }
  if (!refit) {
    *out = std::move(t);
    return true;
  }
  return RefitOverrides(t, out);
}

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s analyze [--original] TRACE...\n", argv[0]);
    return 2;
  }
  std::string cmd = argv[1];
  int i = 2;
  bool refit = true;
  if (i < argc && !std::strcmp(argv[i], "--original")) refit = false, ++i;
  if (cmd == "analyze") {
    std::puts(
        "file,pack,members,spans,spans_idp,sites,patches,id_patches,"
        "free_span,free_groups,free_group_sites,modal_member,"
        "c1_miss,c1_fix,c1_break,c2_miss,c2_fix,c2_break,c3_miss,c3_fix,"
        "c3_break,first,contested,f_table,f_other,fc_table,fc_last,fc_other,"
        "o_tdelta,o_rdelta,o_interp");
    for (; i < argc; ++i) {
      Trace t;
      if (!Load(argv[i], refit, &t)) return 1;
      span_map::Counts c;
      std::vector<uint64_t> hist;
      span_map::Analyze(t, &c, &hist);
      std::fprintf(stderr, "%s", argv[i]);
      for (auto v : hist) std::fprintf(stderr, " %llu", (unsigned long long)v);
      std::fprintf(stderr, "\n");
      std::printf(
          "%s,%zu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,"
          "%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,"
          "%llu,%llu,%llu,%llu\n",
          argv[i], t.pack.size(), (unsigned long long)c.members,
          (unsigned long long)c.spans,
          (unsigned long long)c.spans_with_id_patches,
          (unsigned long long)c.sites, (unsigned long long)c.patches,
          (unsigned long long)c.id_patches,
          (unsigned long long)c.free_span_misses,
          (unsigned long long)c.free_span_groups_changed,
          (unsigned long long)c.free_span_groups_changed_sites,
          (unsigned long long)c.modal_member_misses,
          (unsigned long long)c.c1_misses, (unsigned long long)c.c1_fixed,
          (unsigned long long)c.c1_broken, (unsigned long long)c.c2_misses,
          (unsigned long long)c.c2_fixed, (unsigned long long)c.c2_broken,
          (unsigned long long)c.c3_misses, (unsigned long long)c.c3_fixed,
          (unsigned long long)c.c3_broken, (unsigned long long)c.first_sites,
          (unsigned long long)c.first_contested,
          (unsigned long long)c.first_table, (unsigned long long)c.first_other,
          (unsigned long long)c.first_contested_table,
          (unsigned long long)c.first_contested_last,
          (unsigned long long)c.first_contested_other,
          (unsigned long long)c.first_other_tdelta,
          (unsigned long long)c.first_other_rdelta,
          (unsigned long long)c.first_other_interp);
      std::fflush(stdout);
    }
    return 0;
  }
  if (cmd == "runs") {
    std::puts("file,dev_values,runs_tdelta,runs_contig,runs_rdelta,dev_spans,in_long_runs");
    for (; i < argc; ++i) {
      Trace t;
      if (!Load(argv[i], refit, &t)) return 1;
      uint64_t o[6] = {};
      span_map::AnalyzeRuns(t, o);
      std::printf("%s,%llu,%llu,%llu,%llu,%llu,%llu\n", argv[i],
                  (unsigned long long)o[0], (unsigned long long)o[1],
                  (unsigned long long)o[2], (unsigned long long)o[3],
                  (unsigned long long)o[4], (unsigned long long)o[5]);
    }
    return 0;
  }
  if (cmd == "carry") {
    uint64_t tot[4][3] = {};
    for (; i < argc; ++i) {
      Trace t;
      if (!Load(argv[i], refit, &t)) return 1;
      uint64_t r[4][3] = {};
      span_map::AnalyzeCarry(t, r);
      std::printf("%s", argv[i]);
      for (int k = 0; k < 4; ++k) {
        std::printf(" | ctx%d prev %llu table %llu other %llu", k,
                    (unsigned long long)r[k][0], (unsigned long long)r[k][1],
                    (unsigned long long)r[k][2]);
        for (int j = 0; j < 3; ++j) tot[k][j] += r[k][j];
      }
      std::printf("\n");
    }
    for (int k = 0; k < 4; ++k)
      std::printf("TOTAL ctx%d prev %llu table %llu other %llu\n", k,
                  (unsigned long long)tot[k][0], (unsigned long long)tot[k][1],
                  (unsigned long long)tot[k][2]);
    return 0;
  }
  if (cmd == "nonsite") {
    for (; i < argc; ++i) {
      Trace t;
      if (!Load(argv[i], refit, &t)) return 1;
      uint64_t w[5] = {}, p[5] = {}, h[5] = {};
      span_map::AnalyzeNonSite(t, w, p, h);
      std::printf("%s", argv[i]);
      for (int k = 0; k < 5; ++k)
        std::printf(" | c%d words %llu patched %llu hit %llu", k,
                    (unsigned long long)w[k], (unsigned long long)p[k],
                    (unsigned long long)h[k]);
      std::printf("\n");
    }
    return 0;
  }
  if (cmd == "time") {
    // time WORKERS RUNS VARIANTS TRACE...: median warm decode times of each
    // variant's baked pack, alternating which variant goes first.
    if (argc - i < 4) return 2;
    const unsigned workers = std::atoi(argv[i]);
    const int runs = std::atoi(argv[i + 1]);
    const std::string want = argv[i + 2];
    i += 3;
    std::puts("file,workers,variant,raw,bytes,fnv64,median_ms,q1_ms,q3_ms");
    jt::Pool pool(workers);
    for (; i < argc; ++i) {
      Trace orig, t;
      if (!Load(argv[i], false, &orig) || !RefitOverrides(orig, &t)) return 1;
      struct R {
        const Variant* v;
        std::vector<uint8_t> bytes;
        std::vector<double> ms;
      };
      std::vector<R> rs;
      size_t raw = 0;
      std::vector<std::vector<uint8_t>> out;
      for (auto& m : orig.modules) {
        raw += m.size();
        out.emplace_back(m.size());
      }
      for (const auto& v : kVariants) {
        if (("," + want + ",").find("," + std::string(v.name) + ",") ==
            std::string::npos)
          continue;
        R r{&v, {}, {}};
        unsigned fb = 0;
        if (!jt::Bake(t, v.factory, jt::modes[3], r.bytes, fb, v.alt))
          return 1;
        rs.push_back(std::move(r));
      }
      sm::g_collect = false;
      for (int k = 0; k <= runs; ++k)
        for (size_t j = 0; j < rs.size(); ++j) {
          auto& r = rs[(k + j) % rs.size()];
          if (!k)
            for (auto& m : out) std::fill(m.begin(), m.end(), 0xa5);
          const auto t0 = std::chrono::steady_clock::now();
          const bool ok = jt::Decode(r.bytes, pool, out, r.v->factory, r.v->alt);
          const double ms = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
          if (!ok || out != orig.modules) {
            std::fprintf(stderr, "%s %s: decode failed\n", argv[i], r.v->name);
            return 1;
          }
          if (k) r.ms.push_back(ms);
        }
      sm::g_collect = true;
      for (auto& r : rs) {
        std::sort(r.ms.begin(), r.ms.end());
        uint64_t hash = 14695981039346656037ull;
        for (auto b : r.bytes) hash = (hash ^ b) * 1099511628211ull;
        std::printf("%s,%u,%s,%zu,%zu,%016llx,%.6f,%.6f,%.6f\n", argv[i],
                    workers, r.v->name, raw, r.bytes.size(),
                    (unsigned long long)hash, r.ms[runs / 2], r.ms[runs / 4],
                    r.ms[runs * 3 / 4]);
      }
      std::fflush(stdout);
    }
    return 0;
  }
  if (cmd == "bake") {
    // bake [--variants a,b] TRACE...: real bytes and exact round trips.
    std::string want = "rich-local,seq,repeat,near,repeat+near";
    if (i + 1 < argc && !std::strcmp(argv[i], "--variants")) {
      want = argv[i + 1];
      i += 2;
    }
    std::puts(
        "file,variant,raw,v2,bytes,fallback,fnv64,spans,sites,devs,pos_bits,"
        "hot_bits,near_bits,value_bits,alt_blocks,temp_entries,site_pos_bits,"
        "has_bits,non_pos_bits,value_non_bits,escapes,roundtrip");
    jt::Pool pool(1);
    for (; i < argc; ++i) {
      Trace orig, t;
      if (!Load(argv[i], false, &orig) || !RefitOverrides(orig, &t)) return 1;
      size_t raw = 0;
      std::vector<std::vector<uint8_t>> out;
      for (auto& m : orig.modules) {
        raw += m.size();
        out.emplace_back(m.size());
      }
      for (const auto& v : kVariants) {
        if (("," + want + ",").find("," + std::string(v.name) + ",") ==
            std::string::npos)
          continue;
        sm::g_stats = {};
        sm::DebugLog dbg;
        sm::g_debug = std::getenv("ARIXV_SM_DEBUG") ? &dbg : nullptr;
        sm::g_debug_pos = 0;
        std::vector<uint8_t> bytes;
        unsigned fallbacks = 0;
        unsigned alt_blocks = 0;
        if (!jt::Bake(t, v.factory, jt::modes[3], bytes, fallbacks, v.alt,
                      &alt_blocks)) {
          std::fprintf(stderr, "%s %s: bake failed\n", argv[i], v.name);
          return 1;
        }
        const auto st = sm::g_stats;
        {
          // Deterministic encoder: a second bake gives the same bytes.
          std::vector<uint8_t> again;
          unsigned fb2 = 0;
          auto* keep = sm::g_debug;
          sm::g_debug = nullptr;
          const bool same =
              jt::Bake(t, v.factory, jt::modes[3], again, fb2, v.alt) &&
              again == bytes;
          sm::g_debug = keep;
          if (!same) {
            std::fprintf(stderr, "%s %s: nondeterministic bake\n", argv[i],
                         v.name);
            return 1;
          }
        }
        for (auto& m : out) std::fill(m.begin(), m.end(), 0xa5);
        sm::g_debug_failed = false;
        const bool ok = jt::Decode(bytes, pool, out, v.factory, v.alt) &&
                        out == orig.modules && !sm::g_debug_failed;
        uint64_t hash = 14695981039346656037ull;
        for (auto b : bytes) hash = (hash ^ b) * 1099511628211ull;
        std::printf("%s,%s,%zu,%zu,%zu,%u,%016llx,%llu,%llu,%llu,%.1f,%.1f,"
                    "%.1f,%.1f,%u,%llu,%.1f,%.1f,%.1f,%.1f,%llu,%d\n",
                    argv[i], v.name, raw, orig.pack.size(), bytes.size(),
                    fallbacks, (unsigned long long)hash,
                    (unsigned long long)st.spans,
                    (unsigned long long)st.sites,
                    (unsigned long long)st.devs, st.PosBits(), st.hot_bits,
                    st.near_bits, st.value_bits, alt_blocks,
                    (unsigned long long)st.temp_entries,
                    st.PosBits() - st.has_bits - st.non_pos_bits, st.has_bits,
                    st.non_pos_bits, st.value_non_bits,
                    (unsigned long long)st.hits[15], ok ? 1 : 0);
        if (std::getenv("ARIXV_SM_DETAIL")) {
          std::fprintf(stderr, "  has %.0f non_pos %.0f val_site %.0f val_non %.0f hot %.0f near %.0f\n", st.has_bits, st.non_pos_bits, st.value_bits, st.value_non_bits, st.hot_bits, st.near_bits);
          std::fprintf(stderr, "  esc total %llu =max+1 %llu near(max+1) %llu =lastdev+1 %llu near(lastdev+1) %llu >max %llu =maxdev+1 %llu near(maxdev+1) %llu\n", (unsigned long long)st.esc[0], (unsigned long long)st.esc[1], (unsigned long long)st.esc[2], (unsigned long long)st.esc[3], (unsigned long long)st.esc[4], (unsigned long long)st.esc[5], (unsigned long long)st.esc[6], (unsigned long long)st.esc[7]);
          std::fprintf(stderr, "  esc mean log2: pred %.2f pred+spandelta %.2f pred+prevspandelta %.2f max+1 %.2f base+raw %.2f min3 %.2f\n", st.esc_log[0]/st.esc[0], st.esc_log[1]/st.esc[0], st.esc_log[2]/st.esc[0], st.esc_log[3]/st.esc[0], st.esc_log[4]/st.esc[0], st.esc_log[5]/st.esc[0]);
          std::fprintf(stderr, "  hits nonid/id by src(nonid-remap,agree,learned,same,interp1,interpN,alt,escape):");
          for (int k = 0; k < 16; ++k) std::fprintf(stderr, " %llu", (unsigned long long)st.hits[k]);
          std::fprintf(stderr, "\n");
          for (int k = 0; k < 8; ++k) std::fprintf(stderr, "  cls %d devs %llu count %.0f skip %.0f\n", k, (unsigned long long)st.devs_by_cls[k], k < 6 ? st.lazy_count_bits[k] : 0., k < 6 ? st.lazy_skip_bits[k] : 0.);
        }
        std::fflush(stdout);
        if (!ok) {
          std::fprintf(stderr, "%s %s: round trip FAILED\n", argv[i], v.name);
          return 1;
        }
      }
    }
    return 0;
  }
  return 2;
}
