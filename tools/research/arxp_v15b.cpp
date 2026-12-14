// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
// Research only (docs/development/arxp-v15b.md): extended warm-model
// transfer in the ARXP v1 instruction-copy architecture, written as the
// private ARXQ container (arxp_v15b_codec.h).
//
//   arixv_arxp_v15b run [--out DIR] [--label NAME] [--det] [--best NAME]
//       --variant SPEC... P @LIST|FILES...
//   arixv_arxp_v15b time CAP RUNS < GROUPS
//
// SPEC is NAME[:key=value,...]. NAME "v1" with no keys is the locked
// encoder. Keys:
//   v1 layout/planner (arxp_v15a): warm, order, coding, hubs, lit, bias,
//     depth, pref, pmax, cost
//   ARXQ (any of them makes the variant an ARXQ pack): bf (within-block
//     families), sf (stage-1 snapshot families, 0 none), age (0 carry,
//     1 reset, 2 mid), sel (0 hub, 1 all, 2 hub-or-none, 3 first)
// Every variant is decoded (ARXP: arixv_pack_decode; ARXQ: DecodeQ) and
// compared with the inputs; --det encodes it again and compares. CSV row:
//   label,P,variant,bytes,encode_ms,s1,s2,stored,stage2_coded,selected,
//   snapshots,snapshot_bytes,block_encodes
// --best NAME adds a row with the smallest variant and the summed encode
// time of all variants.
//
// `time` reads lines "NAME P FILE..." (ARXP or ARXQ packs of the same
// modules), decodes each RUNS + 1 times interleaved on a pool of min(P, CAP)
// threads (stage 1 blocks in parallel, then stage 2) and prints
//   name,P,index,bytes,median_ms,q1_ms,q3_ms,peak_heap
// peak_heap is nonzero only in the ARIXV_V15B_MEMORY build.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <new>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "arixv/arixv.h"
#include "arxp_v15b_codec.h"
#include "pack.h"

#ifdef ARIXV_V15B_MEMORY
namespace {
std::atomic<long> g_live{0}, g_peak{0};
}
void* operator new(size_t n) {
  auto* p = static_cast<size_t*>(std::malloc(n + 16));
  if (!p) throw std::bad_alloc();
  *p = n;
  const long x = (g_live += static_cast<long>(n));
  long y = g_peak;
  while (y < x && !g_peak.compare_exchange_weak(y, x)) {
  }
  return p + 2;
}
void operator delete(void* v) noexcept {
  if (!v) return;
  auto* p = static_cast<size_t*>(v) - 2;
  g_live -= static_cast<long>(*p);
  std::free(p);
}
void operator delete(void* v, size_t) noexcept { ::operator delete(v); }
#else
namespace {
long g_live = 0, g_peak = 0;
}
#endif

namespace {
namespace pk = ::arixv::pack;
namespace q = ::arixv_v15b;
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
  bool arxq = false;
  uint8_t codec = pk::kCodecWarm;
  pk::V1Tuning tuning;
  q::QConfig qc;
};

bool ParseKnob(const std::string& kv, Variant* v) {
  const size_t eq = kv.find('=');
  if (eq == std::string::npos) return false;
  const std::string key = kv.substr(0, eq);
  const long long val = std::strtoll(kv.c_str() + eq + 1, nullptr, 0);
  pk::V1PlanKnobs* k = &v->tuning.plan;
  if (key == "lit") {
    k->lit_pm = static_cast<int32_t>(val);
  } else if (key == "bias") {
    k->bias_q16 = val * 65536 / 1000;
  } else if (key == "depth") {
    k->depth = static_cast<uint32_t>(val);
  } else if (key == "pref") {
    k->pref = static_cast<uint32_t>(val);
  } else if (key == "pmax") {
    k->pref_max = static_cast<uint32_t>(val);
  } else if (key == "cost") {
    k->cost = static_cast<uint8_t>(val);
  } else if (key == "pids") {
    k->ids = static_cast<uint8_t>(val);
  } else if (key == "warm") {
    v->codec = val ? pk::kCodecWarm : 0;
  } else if (key == "order") {
    v->tuning.order = static_cast<uint8_t>(val);
  } else if (key == "hubs") {
    v->tuning.hubs = static_cast<uint8_t>(val);
  } else if (key == "coding") {
    v->tuning.coding = static_cast<uint8_t>(val);
  } else if (key == "bf") {
    v->arxq = true;
    v->qc.block_fams = static_cast<uint8_t>(val);
  } else if (key == "sf") {
    v->arxq = true;
    v->qc.s1_fams = static_cast<uint8_t>(val);
  } else if (key == "age") {
    v->arxq = true;
    v->qc.age = static_cast<uint8_t>(val);
  } else if (key == "id") {
    v->arxq = true;
    v->qc.id_mode = static_cast<uint8_t>(val);
  } else if (key == "cap") {
    v->arxq = true;
    v->qc.str_cap = static_cast<uint8_t>(val);
  } else if (key == "sel") {
    v->arxq = true;
    v->qc.select = static_cast<uint8_t>(val);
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
  std::stringstream ks(spec.substr(colon + 1));
  std::string kv;
  while (std::getline(ks, kv, ',')) {
    if (!kv.empty() && !ParseKnob(kv, v)) return false;
  }
  return !(v->arxq && v->codec != pk::kCodecWarm);
}

struct Result {
  Bytes pack;
  q::QStats qs;
  q::IdStats ids;
  q::StrStats enc_str, dec_str;  // string-history transfers
};

// `stats`: collect ID accounting (only with --idstats; it costs encode time).
bool Encode(const std::vector<pk::ModuleView>& views, uint32_t par,
            const Variant& v, Result* r, bool stats) {
  r->qs = q::QStats{};
  r->ids = q::IdStats{};
  if (v.arxq) {
    q::QConfig qc = v.qc;
    qc.id_stats = stats ? &r->ids : nullptr;
    q::ResetStrStats();
    const bool ok = q::EncodeQ(views.data(), views.size(), par, v.tuning, qc,
                               &r->pack, &r->qs);
    r->enc_str = q::GetStrStats();
    return ok;
  }
  pk::EncodeParams p;
  p.parallelism = par;
  p.bulk = pk::kBulkOff;
  p.codec_flags = v.codec;
  pk::V1Tuning tu = v.tuning;
  if (!v.production) p.v1_tuning = &tu;
  pk::EncodeStats es;
  if (pk::Encode(views.data(), views.size(), p, &r->pack, &es) !=
      ARIXV_STATUS_OK) {
    return false;
  }
  r->qs.s1_blocks = es.stage1_blocks;
  r->qs.s2_blocks = es.stage2_blocks;
  r->qs.stored_blocks = es.stored_blocks;
  return true;
}

bool DecodeProd(const Bytes& pack, std::vector<Bytes>* out) {
  std::vector<void*> ptr;
  std::vector<size_t> cap;
  for (auto& m : *out) {
    ptr.push_back(m.empty() ? nullptr : m.data());
    cap.push_back(m.size());
  }
  arixv_pack_outputs o{sizeof(o), static_cast<uint32_t>(out->size()),
                       ptr.data(), cap.data()};
  return arixv_pack_decode(pack.data(), pack.size(), &o, nullptr) ==
         ARIXV_STATUS_OK;
}

bool Verify(const Bytes& pack, const std::vector<Bytes>& mods,
            size_t* snapshot_bytes, q::StrStats* dec_str) {
  q::ResetStrStats();
  std::vector<Bytes> out(mods.size());
  for (size_t k = 0; k < mods.size(); ++k) out[k].assign(mods[k].size(), 0xa5);
  *snapshot_bytes = 0;
  const bool ok =
      pack.size() > 4 && (pack[3] == 'Q' || pack[3] == 'C')
          ? q::DecodeQ(pack.data(), pack.size(), &out,
                       [](uint32_t n, const std::function<void(uint32_t)>& fn) {
                         for (uint32_t i = 0; i < n; ++i) fn(i);
                       },
                       snapshot_bytes)
          : DecodeProd(pack, &out);
  *dec_str = q::GetStrStats();
  return ok && out == mods;
}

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
  for (size_t k = 0; k < out.size(); ++k) {
    out[k].resize(static_cast<size_t>(mi[k].size));
  }
  if (!DecodeProd(pack, &out)) return false;
  for (auto& m : out) mods->push_back(std::move(m));
  return true;
}

void PrintRow(const std::string& label, uint32_t par, const std::string& name,
              const Result& r, double ms, size_t snap) {
  std::printf("%s,%u,%s,%zu,%.2f,%u,%u,%u,%u,%u,%u,%zu,%llu\n", label.c_str(),
              par, name.c_str(), r.pack.size(), ms, r.qs.s1_blocks,
              r.qs.s2_blocks, r.qs.stored_blocks, r.qs.stage2_coded,
              r.qs.selected, r.qs.snapshots, snap,
              static_cast<unsigned long long>(r.qs.block_encodes));
  std::fflush(stdout);
}

// One line of ID accounting (key=value pairs; bits in Q16 / 65536).
void WriteIdStats(const std::string& path, const std::string& label,
                  uint32_t par, const std::string& name, const Result& r) {
  FILE* f = std::fopen(path.c_str(), "a");
  if (!f) return;
  const q::IdStats& s = r.ids;
  std::fprintf(f, "%s,%u,%s,bytes=%zu,copies=%llu,insts=%llu,words=%llu",
               label.c_str(), par, name.c_str(), r.pack.size(),
               static_cast<unsigned long long>(s.copies),
               static_cast<unsigned long long>(s.copied_insts),
               static_cast<unsigned long long>(s.copied_words));
  const char* cb[] = {"start", "rep", "dist", "pos", "len"};
  for (int i = 0; i < 5; ++i) {
    std::fprintf(f, ",cb_%s=%.1f", cb[i], s.copy_bits[i] / 65536.0);
  }
  const char* oc[] = {"map", "delta", "fresh", "near", "expl"};
  const char* wn[] = {"fresh", "nbm", "nbp", "rdelta", "lastdef"};
  for (int r2 = 1; r2 <= 2; ++r2) {
    for (int i = 0; i < 5; ++i) {
      std::fprintf(f, ",r%d_n_%s=%llu,r%d_b_%s=%.1f", r2, oc[i],
                   static_cast<unsigned long long>(s.n[r2][i]), r2, oc[i],
                   s.bits[r2][i] / 65536.0);
    }
    for (int i = 0; i < 5; ++i) {
      std::fprintf(f, ",r%d_w_%s=%llu", r2, wn[i],
                   static_cast<unsigned long long>(s.would[r2][i]));
    }
    std::fprintf(f, ",r%d_wasted=%.1f,r%d_has=%llu,r%d_agree=%llu,"
                 "r%d_agreehit=%llu,r%d_small=%llu",
                 r2, s.wasted_delta[r2] / 65536.0, r2,
                 static_cast<unsigned long long>(s.has_entry[r2]), r2,
                 static_cast<unsigned long long>(s.agree[r2]), r2,
                 static_cast<unsigned long long>(s.agree_hit[r2]), r2,
                 static_cast<unsigned long long>(s.explicit_small[r2]));
  }
  std::fprintf(f, "\n");
  std::fclose(f);
}

// One line of encode and string-history accounting (key=value pairs).
void WriteStats(const std::string& path, const std::string& label,
                uint32_t par, const std::string& name, const Result& r,
                double ms, size_t snap) {
  FILE* f = std::fopen(path.c_str(), "a");
  if (!f) return;
  std::fprintf(f, "%s,%u,%s,bytes=%zu,enc_ms=%.2f,code_ms=%.2f,"
               "s1dec_ms=%.2f,block_encodes=%llu,snap=%zu",
               label.c_str(), par, name.c_str(), r.pack.size(), ms,
               r.qs.code_ms, r.qs.s1_decode_ms,
               static_cast<unsigned long long>(r.qs.block_encodes), snap);
  const q::StrStats* ss[] = {&r.enc_str, &r.dec_str};
  const char* who[] = {"enc", "dec"};
  for (int i = 0; i < 2; ++i) {
    const q::StrStats& s = *ss[i];
    std::fprintf(f, ",%s_transfers=%llu,%s_hist_copied=%llu,"
                 "%s_hist_moved=%llu,%s_pool_copied=%llu,%s_trims=%llu,"
                 "%s_pool_drops=%llu,%s_max_hist=%llu,%s_max_pool=%llu",
                 who[i], (unsigned long long)s.transfers, who[i],
                 (unsigned long long)s.hist_copied, who[i],
                 (unsigned long long)s.hist_moved, who[i],
                 (unsigned long long)s.pool_copied, who[i],
                 (unsigned long long)s.trims, who[i],
                 (unsigned long long)s.pool_drops, who[i],
                 (unsigned long long)s.max_hist, who[i],
                 (unsigned long long)s.max_pool);
  }
  std::fprintf(f, "\n");
  std::fclose(f);
}

int Run(int argc, char** argv) {
  std::string out_dir, label = "pack", best_name, idstats_path, stats_path;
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
    } else if (a == "--stats" && i + 1 < argc) {
      stats_path = argv[++i];
    } else if (a == "--idstats" && i + 1 < argc) {
      idstats_path = argv[++i];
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
    const bool is_pack =
        f.size() > 5 && f.compare(f.size() - 5, 5, ".arxp") == 0;
    if (!is_pack || !AppendPackModules(b, &mods)) mods.push_back(std::move(b));
  }
  std::vector<pk::ModuleView> views(mods.size());
  for (size_t k = 0; k < mods.size(); ++k) {
    views[k] = {mods[k].data(), mods[k].size()};
  }
  if (views.empty()) return 2;
  size_t best = 0;
  double total_ms = 0;
  std::vector<Result> res(variants.size());
  std::vector<size_t> snaps(variants.size(), 0);
  for (size_t vi = 0; vi < variants.size(); ++vi) {
    const Variant& v = variants[vi];
    const auto t0 = Clock::now();
    if (!Encode(views, par, v, &res[vi], !idstats_path.empty())) {
      std::fprintf(stderr, "%s %s: encode failed\n", label.c_str(),
                   v.name.c_str());
      return 1;
    }
    const double ms =
        std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    total_ms += ms;
    if (!Verify(res[vi].pack, mods, &snaps[vi], &res[vi].dec_str)) {
      std::fprintf(stderr, "%s %s: decode mismatch\n", label.c_str(),
                   v.name.c_str());
      return 1;
    }
    if (det) {
      Result again;
      // The repeat flips accounting, so --det also checks that it does not
      // change the bytes.
      if (!Encode(views, par, v, &again, idstats_path.empty()) ||
          again.pack != res[vi].pack) {
        std::fprintf(stderr, "%s %s: not deterministic\n", label.c_str(),
                     v.name.c_str());
        return 1;
      }
    }
    const char* ext = !v.arxq ? ".arxp" : v.qc.id_mode ? ".arxc" : ".arxq";
    if (!out_dir.empty() &&
        !WriteAll(out_dir + "/" + label + "-p" + std::to_string(par) + "." +
                      v.name + ext,
                  res[vi].pack)) {
      return 1;
    }
    PrintRow(label, par, v.name, res[vi], ms, snaps[vi]);
    if (!idstats_path.empty() && v.arxq) WriteIdStats(idstats_path, label,
                                                      par, v.name, res[vi]);
    if (!stats_path.empty() && v.arxq) {
      WriteStats(stats_path, label, par, v.name, res[vi], ms, snaps[vi]);
    }
    if (res[vi].pack.size() < res[best].pack.size()) best = vi;
  }
  if (!best_name.empty()) {
    Result r = res[best];
    r.qs.block_encodes = 0;
    for (const Result& x : res) r.qs.block_encodes += x.qs.block_encodes;
    PrintRow(label, par, best_name + "=" + variants[best].name, r, total_ms,
             snaps[best]);
    if (!out_dir.empty() &&
        !WriteAll(out_dir + "/" + label + "-p" + std::to_string(par) + "." +
                      best_name + (!variants[best].arxq ? ".arxp" : variants[best].qc.id_mode ? ".arxc" : ".arxq"),
                  r.pack)) {
      return 1;
    }
  }
  return 0;
}

// A fixed pool: Run(n, fn) calls fn(0..n-1) on the workers and the caller.
class Pool {
 public:
  explicit Pool(unsigned n) {
    for (unsigned t = 1; t < n; ++t) threads_.emplace_back([this] { Work(); });
  }
  ~Pool() {
    {
      std::lock_guard<std::mutex> l(mu_);
      stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : threads_) t.join();
  }
  void Run(uint32_t n, const std::function<void(uint32_t)>& fn) {
    {
      std::lock_guard<std::mutex> l(mu_);
      fn_ = &fn;
      n_ = n;
      next_ = 0;
      done_ = 0;
      ++gen_;
    }
    cv_.notify_all();
    Drain();
    std::unique_lock<std::mutex> l(mu_);
    done_cv_.wait(l, [&] { return done_ == n_; });
    fn_ = nullptr;
  }

 private:
  void Drain() {
    for (;;) {
      uint32_t i;
      const std::function<void(uint32_t)>* fn;
      {
        std::lock_guard<std::mutex> l(mu_);
        if (!fn_ || next_ >= n_) return;
        i = next_++;
        fn = fn_;
      }
      (*fn)(i);
      std::lock_guard<std::mutex> l(mu_);
      if (++done_ == n_) done_cv_.notify_all();
    }
  }
  void Work() {
    uint64_t seen = 0;
    for (;;) {
      {
        std::unique_lock<std::mutex> l(mu_);
        cv_.wait(l, [&] { return stop_ || gen_ != seen; });
        if (stop_) return;
        seen = gen_;
      }
      Drain();
    }
  }
  std::vector<std::thread> threads_;
  std::mutex mu_;
  std::condition_variable cv_, done_cv_;
  const std::function<void(uint32_t)>* fn_ = nullptr;
  uint32_t n_ = 0, next_ = 0, done_ = 0;
  uint64_t gen_ = 0;
  bool stop_ = false;
};

// Production ARXP through the staged public API on the pool.
bool DecodeProdPool(const Bytes& b, Pool& pool, std::vector<Bytes>& out) {
  arixv_pack_info info{};
  info.struct_size = sizeof(info);
  if (arixv_pack_inspect(b.data(), b.size(), &info) != ARIXV_STATUS_OK ||
      out.size() != info.module_count) {
    return false;
  }
  Bytes scratch(static_cast<size_t>(info.scratch_size));
  std::vector<void*> ptr;
  std::vector<size_t> cap;
  for (auto& m : out) {
    ptr.push_back(m.data());
    cap.push_back(m.size());
  }
  arixv_pack_outputs o{sizeof(o), info.module_count, ptr.data(), cap.data()};
  if (arixv_pack_reset_scratch(b.data(), b.size(), scratch.data(),
                               scratch.size()) != ARIXV_STATUS_OK) {
    return false;
  }
  std::atomic<bool> ok{true};
  pool.Run(info.stage1_block_count, [&](uint32_t j) {
    if (arixv_pack_decode_stage1(b.data(), b.size(), j, &o, scratch.data(),
                                 scratch.size(), nullptr) != ARIXV_STATUS_OK) {
      ok = false;
    }
  });
  if (!ok) return false;
  pool.Run(info.stage2_block_count, [&](uint32_t j) {
    if (arixv_pack_decode_stage2(b.data(), b.size(), j, &o, scratch.data(),
                                 scratch.size(), nullptr) != ARIXV_STATUS_OK) {
      ok = false;
    }
  });
  return ok;
}

int Time(int argc, char** argv) {
  if (argc < 4) return 2;
  const int cap = std::atoi(argv[2]), runs = std::max(1, std::atoi(argv[3]));
  std::string line;
  while (std::getline(std::cin, line)) {
    std::istringstream ss(line);
    std::string name, file;
    int p = 0;
    ss >> name >> p;
    if (name.empty()) continue;
    Pool pool(static_cast<unsigned>(std::max(1, std::min(p, cap))));
    std::vector<Bytes> b;
    while (ss >> file) {
      b.emplace_back();
      if (!ReadAll(file, &b.back())) {
        std::fprintf(stderr, "cannot read %s\n", file.c_str());
        return 2;
      }
    }
    if (b.empty()) continue;
    std::vector<Bytes> ref, out;
    // Module sizes from the first ARXP file, else a serial ARXQ decode.
    if (b[0][3] == 'P') {
      if (!AppendPackModules(b[0], &ref)) return 3;
    } else if (!q::DecodeQ(b[0].data(), b[0].size(), &ref)) {
      return 3;
    }
    out = ref;
    q::ParallelFor pf = [&](uint32_t n,
                            const std::function<void(uint32_t)>& fn) {
      pool.Run(n, fn);
    };
    std::vector<std::vector<double>> t(b.size());
    std::vector<long> mem(b.size(), 0);
    for (int r = 0; r <= runs; ++r) {
      for (size_t k = 0; k < b.size(); ++k) {
        const size_t j = (r + k) % b.size();
        for (auto& m : out) std::fill(m.begin(), m.end(), uint8_t(0xa5 + r));
        const long base = g_live;
        g_peak = base;
        const auto a = Clock::now();
        const bool ok = b[j][3] == 'P'
                            ? DecodeProdPool(b[j], pool, out)
                            : q::DecodeQ(b[j].data(), b[j].size(), &out, pf);
        const double dt =
            std::chrono::duration<double, std::milli>(Clock::now() - a)
                .count();
        mem[j] = std::max(mem[j], static_cast<long>(g_peak) - base);
        if (!ok || out != ref) {
          std::fprintf(stderr, "%s %d %zu mismatch\n", name.c_str(), p, j);
          return 5;
        }
        if (r) t[j].push_back(dt);
      }
    }
    for (size_t j = 0; j < b.size(); ++j) {
      auto& m = t[j];
      std::sort(m.begin(), m.end());
      std::printf("%s,%d,%zu,%zu,%.5f,%.5f,%.5f,%ld\n", name.c_str(), p, j,
                  b[j].size(), m[m.size() / 2], m[m.size() / 4],
                  m[3 * m.size() / 4], mem[j]);
    }
    std::fflush(stdout);
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && std::strcmp(argv[1], "run") == 0) return Run(argc, argv);
  if (argc >= 2 && std::strcmp(argv[1], "time") == 0) return Time(argc, argv);
  std::fprintf(stderr,
               "usage: %s run [--out DIR] [--label NAME] [--det] [--best NAME]"
               " --variant SPEC... P @LIST|FILES...\n"
               "       %s time CAP RUNS < GROUPS\n",
               argv[0], argv[0]);
  return 2;
}
