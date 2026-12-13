// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
// Research only (docs/development/arxp-replan.md): replans ARXP v2 decisions
// for the rich-local codec of arxp-joint.md and measures complete packs.
// Trusted local inputs only; it decodes only packs it baked itself.
//
//   arixv_arxp_replan calibrate ORIGINAL.arxt|PACK.arxp...
//   arixv_arxp_replan run [--out DIR] [--label NAME] [--variant SPEC]... P
//       @LIST|FILES...    (a FILE ending in .arxp adds the modules of that
//                          v2 pack)
//   arixv_arxp_replan time WORKERS RUNS A.arxk B.arxk [A2 B2 ...]
//
// SPEC is NAME[:key=value,...] with keys lit (slit, mlit and klit: span
// refinement, match gain and member kind separately), ppos, pval, remap, cmd,
// frame (permille scales of the production planner estimates, see
// PlanTuning) and score=1, which ranks the bounded layout search by
// complete rich-local bytes. NAME "v2" with no keys is the production plan.
#define ARIXV_LIVE_NO_MAIN 1
#include "arxp_live.cpp"

#include <map>
#include <sstream>
#include <string>

#include "pack.h"
#ifdef ARIXV_REPLAN_WARM
#include "arxp_warm_root.h"
#endif

namespace arixv_trace::joint {
namespace {
namespace pk = ::arixv::pack;
using Clock = std::chrono::steady_clock;

double Ms(Clock::time_point a) {
  return std::chrono::duration<double, std::milli>(Clock::now() - a).count();
}
uint64_t Fnv(const Bytes& b) {
  uint64_t h = 14695981039346656037ull;
  for (auto c : b) h = (h ^ c) * 1099511628211ull;
  return h;
}
bool ReadAll(const std::string& path, Bytes* out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  out->assign(std::istreambuf_iterator<char>(f), {});
  return true;
}
bool WriteAll(const std::string& path, const Bytes& b) {
  std::ofstream f(path, std::ios::binary);
  f.write(reinterpret_cast<const char*>(b.data()), b.size());
  return bool(f);
}
const Mode& RichLocal() {
  for (auto& m : modes)
    if (!std::strcmp(m.name, "rich-local")) return m;
  std::abort();
}

// v2 pack -> refit -> rich-local container (the arxp-joint.md pipeline).
bool BakeRich(const Bytes& v2, Bytes* out, Trace* refit_out = nullptr) {
  Trace t, refit;
  std::string err;
  if (!ParsePack(v2.data(), v2.size(), &t, &err) ||
      !RefitOverrides(t, &refit)) {
    std::fprintf(stderr, "parse/refit: %s\n", err.c_str());
    return false;
  }
  unsigned fb = 0;
  if (!Bake(refit, MakeStream, RichLocal(), *out, fb)) return false;
  if (refit_out) *refit_out = std::move(refit);
  return true;
}

// ---- calibrate ---------------------------------------------------------------
// Per coded block of the refitted frozen pack: what v2 spends on each part
// and what rich-local spends on the same decisions. Differences of probe
// bakes price the remap tables, the patch stream and the residual.
class NullStream final : public PatchStream {
 public:
  void Encode(arixv::RangeEncoder&, const Copy&, Patches&) override {}
  bool Decode(arixv::RangeDecoder&, const Copy&, Patches&) override {
    return false;
  }
};
std::unique_ptr<PatchStream> MakeNull() {
  return std::make_unique<NullStream>();
}

bool BlockSizes(const Bytes& pack, std::vector<uint64_t>* lens) {
  Directory d;
  if (!Inspect(pack, d)) return false;
  *lens = d.lengths;
  return true;
}

int Calibrate(int argc, char** argv) {
  std::puts(
      "trace,block,stage,members,delta,arx2,lit_words,copy_words,patches,"
      "id_patches,same_patches,overrides,remap_bases,plan_lit_mb,"
      "v2_payload,v2_res,v2_remap_bits,v2_patch_bits,v2_patch_pos_bits,"
      "rich_payload,rich_no_tables,rich_no_patches,rich_v2_res");
  for (int i = 0; i < argc; ++i) {
    Bytes in;
    Trace orig, refit;
    std::string err;
    // An .arxt (frozen trace with oracle) or a plain v2 pack.
    if (!ReadAll(argv[i], &in) || in.size() < 8 ||
        !(in[3] == 'T' ? Deserialize(in.data(), in.size(), &orig, &err)
                       : ParsePack(in.data(), in.size(), &orig, &err)) ||
        !RefitOverrides(orig, &refit)) {
      std::fprintf(stderr, "%s: %s\n", argv[i], err.c_str());
      return 1;
    }
    const bool have_sa = orig.oracle.have_standalone;
    const Mode& m = RichLocal();
    Bytes full, nt, np, vr;
    unsigned fb = 0;
    BakeProbe probe;
    probe.no_fallback = true;
    if (!Bake(refit, MakeStream, m, full, fb, &probe)) return 1;
    probe.skip_tables = true;
    if (!Bake(refit, MakeStream, m, nt, fb, &probe)) return 1;
    probe.skip_tables = false;
    if (!Bake(refit, MakeNull, m, np, fb, &probe)) return 1;
    probe.keep_v2_residual = true;
    if (!Bake(refit, MakeStream, m, vr, fb, &probe)) return 1;
    std::vector<uint64_t> lf, lt, lp, lv;
    if (!BlockSizes(full, &lf) || !BlockSizes(nt, &lt) || !BlockSizes(np, &lp) ||
        !BlockSizes(vr, &lv))
      return 1;
    for (const Block& b : refit.blocks) {
      if (b.stored) continue;
      uint32_t delta = 0, arx2 = 0, ovs = 0, rb = 0;
      uint64_t lit = 0, copy = 0, patches = 0, idp = 0, same = 0;
      double plan_lit = 0, ppos = 0;
      for (uint32_t mi = b.first_member; mi < b.first_member + b.num_members;
           ++mi) {
        const Member& mm = refit.members[mi];
        if (mm.kind == Kind::kArx2) ++arx2;
        if (mm.kind != Kind::kDelta) continue;
        ++delta;
        lit += mm.literal_words;
        copy += mm.copied_words;
        const uint64_t body = mm.size / 4 - 5;
        int64_t bpw = 550;
        if (have_sa && body)
          bpw = int64_t(orig.oracle.standalone_bytes[mm.module]) * 1000 /
                int64_t(body);
        // The planner's span price per residual word (MakeSpanPricing).
        bpw = std::min<int64_t>(1100, std::max<int64_t>(300, bpw));
        plan_lit += double(mm.literal_words) *
                    double(std::max<int64_t>(600, bpw * 125 / 100));
        for (uint32_t k = 0; k < mm.num_bases; ++k) {
          const Base& bs = refit.bases[mm.first_base + k];
          rb += bs.remap;
          ovs += bs.num_ovs;
        }
        for (uint32_t s = 0; s < mm.num_spans; ++s) {
          const Span& sp = refit.spans[mm.first_span + s];
          for (uint32_t p = 0; p < sp.num_patches; ++p) {
            const Patch& pt = refit.patches[sp.first_patch + p];
            ++patches;
            idp += pt.at_id;
            same += pt.same_delta;
            ppos += pt.pos_bits;
          }
        }
      }
      double remap_bits = 0, patch_bits = 0;
      for (int f = kUsesRemap; f <= kOvDelta; ++f) remap_bits += b.field_bits[f];
      for (int f = kHasPatches; f <= kPatchDelta; ++f)
        patch_bits += b.field_bits[f];
      // Rich blocks carry one mode byte.
      std::printf(
          "%s,%u,%u,%u,%u,%u,%llu,%llu,%llu,%llu,%llu,%u,%u,%.0f,%llu,%llu,"
          "%.1f,%.1f,%.1f,%llu,%llu,%llu,%llu\n",
          argv[i], b.index, b.stage, b.num_members, delta, arx2,
          (unsigned long long)lit, (unsigned long long)copy,
          (unsigned long long)patches, (unsigned long long)idp,
          (unsigned long long)same, ovs, rb, plan_lit,
          (unsigned long long)b.payload_bytes,
          (unsigned long long)b.residual_bytes, remap_bits, patch_bits, ppos,
          (unsigned long long)lf[b.index], (unsigned long long)lt[b.index],
          (unsigned long long)lp[b.index], (unsigned long long)lv[b.index]);
    }
  }
  return 0;
}

// ---- run ---------------------------------------------------------------------
struct Variant {
  std::string name;
  pk::PlanTuning tuning;
  bool tuned = false, score = false;
};

bool ParsePrices(const std::string& part, pk::PlanPrices* t, Variant* v) {
  std::stringstream ss(part);
  std::string kv;
  while (std::getline(ss, kv, ',')) {
    if (kv.empty()) continue;
    const auto eq = kv.find('=');
    if (eq == std::string::npos) return false;
    const std::string k = kv.substr(0, eq);
    const int32_t x = std::atoi(kv.c_str() + eq + 1);
    if (k == "lit") t->literal_pm = t->match_pm = t->kind_pm = x;
    else if (k == "slit") t->literal_pm = x;
    else if (k == "mlit") t->match_pm = x;
    else if (k == "klit") t->kind_pm = x;
    else if (k == "ppos") t->patch_pos_pm = x;
    else if (k == "pval") t->patch_val_pm = x;
    else if (k == "pat") t->patch_pos_pm = t->patch_val_pm = x;
    else if (k == "remap") t->remap_pm = x;
    else if (k == "cmd") t->command_pm = x;
    else if (k == "frame") t->frame_pm = x;
    else if (k == "score") v->score = x != 0;
    else return false;
  }
  return true;
}

// NAME[:PRICES[/PRICES...]]: the first price set applies to every block;
// further sets make each coded block keep the set whose rich-local payload
// is smallest.
bool ParseVariant(const std::string& spec, Variant* v) {
  const auto colon = spec.find(':');
  v->name = spec.substr(0, colon);
  if (colon == std::string::npos) return true;
  v->tuned = true;
  std::stringstream ss(spec.substr(colon + 1));
  std::string part;
  bool first = true;
  while (std::getline(ss, part, '/')) {
    pk::PlanPrices p;
    if (!ParsePrices(part, &p, v)) return false;
    if (first) v->tuning.prices = p;
    else v->tuning.alternatives.push_back(p);
    first = false;
  }
  return true;
}

// Rich-local bytes of the trial block: a container of the stage-1 blocks
// and the trial block, baked like a full pack.
uint64_t ScoreBlock(const pk::BlockTrial& trial, unsigned* calls,
                    double* ms) {
  const auto t0 = Clock::now();
  ++*calls;
  std::vector<pk::ModuleView> views;
  std::vector<std::vector<uint32_t>> layout;
  std::vector<Bytes> payloads;
  for (size_t b = 0; b < trial.layout.size(); ++b) {
    layout.emplace_back();
    for (uint32_t m : trial.layout[b]) {
      layout.back().push_back(static_cast<uint32_t>(views.size()));
      views.push_back(trial.modules[m]);
    }
    payloads.push_back(*trial.payloads[b]);
  }
  Bytes v2, rich;
  pk::WriteContainer(pk::kVersionBulk, 0, views.data(), views.size(), layout,
                     trial.s1, payloads, trial.stored, &v2);
  uint64_t r = UINT64_MAX;
  Directory d;
  if (BakeRich(v2, &rich) && Inspect(rich, d))
    r = d.lengths.back() + (rich[3] == 'K' ? 0 : 1);
  *ms += Ms(t0);
  return r;
}

bool LoadModules(int argc, char** argv, std::vector<Bytes>* mods) {
  std::vector<std::string> paths;
  for (int i = 0; i < argc; ++i) {
    std::string a = argv[i];
    if (a[0] == '@') {
      std::ifstream f(a.substr(1));
      std::string line;
      while (std::getline(f, line))
        if (!line.empty()) paths.push_back(line);
    } else {
      paths.push_back(a);
    }
  }
  for (auto& p : paths) {
    if (p.size() > 5 && p.compare(p.size() - 5, 5, ".arxp") == 0) {
      // The modules of a v2 pack (tests use the golden packs).
      Bytes pack;
      Trace t;
      std::string err;
      if (!ReadAll(p, &pack) || !ParsePack(pack.data(), pack.size(), &t, &err)) {
        std::fprintf(stderr, "cannot read %s %s\n", p.c_str(), err.c_str());
        return false;
      }
      for (auto& m : t.modules) mods->push_back(std::move(m));
      continue;
    }
    mods->emplace_back();
    if (!ReadAll(p, &mods->back())) {
      std::fprintf(stderr, "cannot read %s\n", p.c_str());
      return false;
    }
  }
  return !mods->empty();
}

int Run(int argc, char** argv) {
  std::string out_dir, label = "pack";
  std::vector<Variant> variants;
  std::vector<std::string> warm;  // warm-root policies (ARIXV_REPLAN_WARM)
  int i = 0;
  for (; i < argc && argv[i][0] == '-'; i += 2) {
    const std::string a = argv[i];
    if (i + 1 >= argc) return 2;
    if (a == "--out") out_dir = argv[i + 1];
    else if (a == "--label") label = argv[i + 1];
    else if (a == "--warm") {
      std::stringstream ss(argv[i + 1]);
      std::string w;
      while (std::getline(ss, w, ',')) warm.push_back(w);
    }
    else if (a == "--variant") {
      Variant v;
      if (!ParseVariant(argv[i + 1], &v)) return 2;
      variants.push_back(std::move(v));
    } else return 2;
  }
  if (i + 1 >= argc) return 2;
  const uint32_t par = std::atoi(argv[i++]);
  std::vector<Bytes> mods;
  if (!LoadModules(argc - i, argv + i, &mods)) return 1;
  std::vector<pk::ModuleView> views;
  size_t raw = 0;
  for (auto& m : mods) {
    views.push_back({m.data(), m.size()});
    raw += m.size();
  }
  if (variants.empty()) variants.push_back({"v2", {}, false, false});
  std::vector<Bytes> expected = mods;
  std::vector<Bytes> scratch;
  for (auto& m : mods) scratch.emplace_back(m.size());
  Pool pool(1);
  for (auto& v : variants) {
    pk::EncodeParams params;
    params.parallelism = par;
    params.bulk = pk::kBulkOnly;
    unsigned scored = 0;
    double score_ms = 0;
    if (!v.tuning.alternatives.empty())
      v.tuning.block_score = [&](const pk::BlockTrial& t) {
        return ScoreBlock(t, &scored, &score_ms);
      };
    if (v.score)
      v.tuning.score = [&](const Bytes& v2) -> uint64_t {
        const auto t0 = Clock::now();
        Bytes rich;
        ++scored;
        const uint64_t r = BakeRich(v2, &rich) ? rich.size() : UINT64_MAX;
        score_ms += Ms(t0);
        return r;
      };
    if (v.tuned || v.score) params.tuning = &v.tuning;
    Bytes v2;
    auto t0 = Clock::now();
    if (pk::Encode(views.data(), views.size(), params, &v2, nullptr) !=
        ARIXV_STATUS_OK) {
      std::fprintf(stderr, "%s: encode failed\n", v.name.c_str());
      return 1;
    }
    const double enc_ms = Ms(t0);
    // The determinism check below encodes again; report the first encode.
    const unsigned first_scored = scored;
    const double first_score_ms = score_ms;
    t0 = Clock::now();
    Bytes rich, again;
    Trace refit;
    if (!BakeRich(v2, &rich, &refit)) return 1;
    const double bake_ms = Ms(t0);
    // Determinism and an independent decode of exactly these bytes.
    Bytes v2b;
    if (pk::Encode(views.data(), views.size(), params, &v2b, nullptr) !=
            ARIXV_STATUS_OK ||
        v2b != v2 || !BakeRich(v2b, &again) || again != rich) {
      std::fprintf(stderr, "%s: nondeterministic\n", v.name.c_str());
      return 1;
    }
    for (auto& s : scratch) std::fill(s.begin(), s.end(), 0xa5);
    if (!Decode(rich, pool, scratch) || scratch != expected) {
      std::fprintf(stderr, "%s: decode mismatch\n", v.name.c_str());
      return 1;
    }
    // Remaining standalone ARX2 roots of the plan.
    unsigned roots = 0;
    uint64_t root_bytes = 0;
    for (const Member& m : refit.members)
      if (m.kind == Kind::kArx2) {
        ++roots;
        root_bytes += m.arx2_bytes;
      }
    std::printf("%s,%u,%s,%zu,%zu,%zu,%zu,%016llx,%.1f,%.1f,%u,%.1f,%u,%llu\n",
                label.c_str(), par, v.name.c_str(), raw, v2.size(),
                refit.pack.size(), rich.size(), (unsigned long long)Fnv(rich),
                enc_ms, bake_ms, first_scored, first_score_ms, roots,
                (unsigned long long)root_bytes);
    std::fflush(stdout);
#ifdef ARIXV_REPLAN_WARM
    // Warm roots on this plan: the same refitted decisions, baked by the
    // warm-root prototype (arxp-warm-root.md). Twice for determinism, then
    // decoded with two workers and compared with the input modules.
    for (const auto& wname : warm) {
      namespace wrt = ::arixv_trace::warm_root;
      wrt::Policy pol;
      if (!wrt::FindPolicy(wname, &pol)) {
        std::fprintf(stderr, "unknown warm policy %s\n", wname.c_str());
        return 2;
      }
      // Bake time counts the parse and refit like the rich-local bake.
      const auto w0 = Clock::now();
      Trace wt, wrefit;
      std::string err;
      wrt::BakeReport rep;
      Bytes wbytes, wagain;
      if (!ParsePack(v2.data(), v2.size(), &wt, &err) ||
          !RefitOverrides(wt, &wrefit) ||
          !wrt::BakeWarmPack(wrefit, pol, &wbytes, &rep))
        return 1;
      const double wms = Ms(w0);
      std::vector<Bytes> wout;
      for (auto& m : mods) wout.emplace_back(m.size());
      if (!wrt::BakeWarmPack(wrefit, pol, &wagain, nullptr) ||
          wagain != wbytes) {
        std::fprintf(stderr, "%s+%s: nondeterministic\n", v.name.c_str(),
                     wname.c_str());
        return 1;
      }
      if (!wrt::DecodeWarmPack(wbytes, 2, wout) || wout != expected) {
        std::fprintf(stderr, "%s+%s: decode mismatch\n", v.name.c_str(),
                     wname.c_str());
        return 1;
      }
      const std::string name = v.name + "+" + wname;
      std::printf("%s,%u,%s,%zu,%zu,%zu,%zu,%016llx,%.1f,%.1f,%u,%.1f,%u,%llu,"
                  "%u,%u,%zu\n",
                  label.c_str(), par, name.c_str(), raw, v2.size(),
                  refit.pack.size(), wbytes.size(),
                  (unsigned long long)Fnv(wbytes), enc_ms, wms, first_scored,
                  first_score_ms, roots, (unsigned long long)root_bytes,
                  rep.warm_root_blocks, rep.warm_res_blocks,
                  rep.s1_model_mem_bytes);
      std::fflush(stdout);
      if (!out_dir.empty() &&
          !WriteAll(out_dir + "/" + label + "-p" + std::to_string(par) + "." +
                        name + ".arxw",
                    wbytes))
        return 1;
    }
#else
    if (!warm.empty()) {
      std::fprintf(stderr, "--warm needs arixv_arxp_replan_warm\n");
      return 2;
    }
#endif
    if (!out_dir.empty() &&
        !WriteAll(out_dir + "/" + label + "-p" + std::to_string(par) + "." +
                      v.name + ".arxk",
                  rich))
      return 1;
    if (!out_dir.empty() &&
        !WriteAll(out_dir + "/" + label + "-p" + std::to_string(par) + "." +
                      v.name + ".arxp",
                  v2))
      return 1;
  }
  return 0;
}

// ---- time --------------------------------------------------------------------
// Alternating warm decode timing of baked packs that decode to the same
// modules (pairs A_i, B_i). Each pack is first decoded and compared with
// the first pack's output.
int Time(int argc, char** argv) {
  if (argc < 4) return 2;
  const unsigned workers = std::atoi(argv[0]);
  const int runs = std::atoi(argv[1]);
  std::puts("file,workers,bytes,median_ms,q1_ms,q3_ms");
  for (int i = 2; i + 1 < argc; i += 2) {
    Bytes p[2];
    if (!ReadAll(argv[i], &p[0]) || !ReadAll(argv[i + 1], &p[1])) return 1;
    Directory d;
    if (!Inspect(p[0], d)) return 1;
    std::vector<Bytes> out, ref;
    for (auto s : d.sizes) out.emplace_back(s);
    Pool pool(workers);
    std::vector<double> t[2];
    for (int r = 0; r <= runs; ++r)
      for (int k = 0; k < 2; ++k) {
        const int j = (r + k) & 1;
        const auto t0 = Clock::now();
        const bool ok = Decode(p[j], pool, out);
        const double ms = Ms(t0);
        if (!ok) return 1;
        if (r == 0) {
          if (ref.empty()) ref = out;
          else if (out != ref) return 1;
        } else {
          t[j].push_back(ms);
        }
      }
    for (int k = 0; k < 2; ++k) {
      std::sort(t[k].begin(), t[k].end());
      std::printf("%s,%u,%zu,%.6f,%.6f,%.6f\n", argv[i + k], workers,
                  p[k].size(), t[k][runs / 2], t[k][runs / 4],
                  t[k][runs * 3 / 4]);
    }
    std::fflush(stdout);
  }
  return 0;
}
#ifdef ARIXV_REPLAN_WARM
// Decode timing with the warm-root decoder, which also decodes ARXP, ARXK
// and ARXW: each argument line of GROUPS lists packs of the same modules.
// One warm-up, then RUNS timed runs rotating which pack goes first. The
// first decode of every pack is compared with the first pack's output.
int WarmTime(int argc, char** argv) {
  if (argc < 3) return 2;
  namespace wrt = ::arixv_trace::warm_root;
  const unsigned workers = std::atoi(argv[0]);
  const int runs = std::atoi(argv[1]);
  std::ifstream groups(argv[2]);
  auto pool = wrt::CreateWorkerPool(workers);
  std::puts("file,workers,bytes,median_ms,q1_ms,q3_ms,s1_ms,s2_ms");
  std::string line;
  while (std::getline(groups, line)) {
    std::stringstream ss(line);
    std::vector<std::string> files;
    std::string f;
    while (ss >> f) files.push_back(f);
    if (files.empty()) continue;
    std::vector<Bytes> packs(files.size());
    for (size_t k = 0; k < files.size(); ++k)
      if (!ReadAll(files[k], &packs[k])) return 1;
    Directory d;
    Bytes probe = packs[0];
    if (probe[3] == 'W') probe[3] = 'K';
    if (!Inspect(probe, d)) return 1;
    std::vector<Bytes> out, ref;
    for (auto s : d.sizes) out.emplace_back(s);
    std::vector<std::vector<double>> tot(files.size()), s1(files.size()),
        s2(files.size());
    for (int r = 0; r <= runs; ++r)
      for (size_t k = 0; k < files.size(); ++k) {
        const size_t j = (r + k) % files.size();
        if (r == 0)
          for (auto& m : out) std::fill(m.begin(), m.end(), 0xa5);
        wrt::DecodeTimings dt{};
        if (!wrt::DecodeWarmPackWithPool(packs[j], *pool, out, nullptr, &dt))
          return 1;
        if (r == 0) {
          if (ref.empty()) ref = out;
          else if (out != ref) return 1;
        } else {
          tot[j].push_back(dt.total_ms);
          s1[j].push_back(dt.stage1_ms);
          s2[j].push_back(dt.stage2_ms);
        }
      }
    for (size_t k = 0; k < files.size(); ++k) {
      for (auto* v : {&tot[k], &s1[k], &s2[k]}) std::sort(v->begin(), v->end());
      std::printf("%s,%u,%zu,%.6f,%.6f,%.6f,%.6f,%.6f\n", files[k].c_str(),
                  workers, packs[k].size(), tot[k][runs / 2], tot[k][runs / 4],
                  tot[k][runs * 3 / 4], s1[k][runs / 2], s2[k][runs / 2]);
    }
    std::fflush(stdout);
  }
  return 0;
}
#endif
}  // namespace
}  // namespace arixv_trace::joint

int main(int argc, char** argv) {
  using namespace arixv_trace::joint;
  if (argc < 3) {
    std::fprintf(stderr,
                 "usage: arixv_arxp_replan calibrate|run|time ...\n");
    return 2;
  }
  const std::string cmd = argv[1];
  if (cmd == "calibrate") return Calibrate(argc - 2, argv + 2);
  if (cmd == "run") return Run(argc - 2, argv + 2);
  if (cmd == "time") return Time(argc - 2, argv + 2);
#ifdef ARIXV_REPLAN_WARM
  if (cmd == "wtime") return WarmTime(argc - 2, argv + 2);
#endif
  return 2;
}
