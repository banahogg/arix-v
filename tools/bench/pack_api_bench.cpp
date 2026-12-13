// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause

// arixv_pack_api_bench: measurements of the two-stage shader-pack API
// (ARXP, include/arixv/arixv.h) through the public C entry points.
//
//   arixv_pack_api_bench [--parallelism 1,4,8,16] [--workers 1,4,8,16]
//                        [--runs N] [--budget PCT] [--fast-decode]
//                        [--profile-blocks | --initial-layout | --two-pass | --sweep]
//                        [--v1 | --bulk | --bulk-only] [--id ID] -- A.spv ... | @list
//
// With none of --v1 / --bulk / --bulk-only the library default applies (the
// smaller of v1 and v2); --v1 forces v1, --bulk-only forces v2.
//
// Per parallelism setting, one JSON line:
//  - size (pack bytes / original), stage-1/stage-2 block counts;
//  - scratch_size vs stage-1 decoded bytes;
//  - per-call full-header validation cost (arixv_pack_inspect_modules);
//  - per-job peak private heap (a counting global allocator, measured with
//    jobs run serially), worst job, and the worst job's block bytes and
//    stage-1 bytes, plus independent ARX2's peak for its largest module;
//  - full decode wall time per worker count, scheduled as a job system would
//    (reset on the caller, stage 1 jobs, join, stage 2 jobs; index order),
//    against independent ARX2 per module on the same pool, and the
//    single-call arixv_pack_decode on the calling thread. Outputs are
//    verified once outside timing (two-stage and single-call).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "arixv/arixv.h"
#include "pack.h"

// ---- counting allocator (per thread current / peak) -----------------------
namespace {
thread_local int64_t t_cur = 0;
thread_local int64_t t_peak = 0;
constexpr size_t kHdr = 16;
void* TryCountedAlloc(size_t n) noexcept {
  void* p = std::malloc(n + kHdr);
  if (!p) return nullptr;
  std::memcpy(p, &n, sizeof n);
  t_cur += static_cast<int64_t>(n);
  if (t_cur > t_peak) t_peak = t_cur;
  return static_cast<char*>(p) + kHdr;
}
void* CountedAlloc(size_t n) {
  void* p = TryCountedAlloc(n);
  if (!p) {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    throw std::bad_alloc();
#else
    std::abort();
#endif
  }
  return p;
}
void CountedFree(void* q) {
  if (!q) return;
  char* p = static_cast<char*>(q) - kHdr;
  size_t n;
  std::memcpy(&n, p, sizeof n);
  t_cur -= static_cast<int64_t>(n);
  std::free(p);
}
void ResetPeak() { t_peak = t_cur; }
int64_t PeakSince(int64_t base) { return t_peak - base; }
}  // namespace
void* operator new(size_t n) { return CountedAlloc(n); }
void* operator new[](size_t n) { return CountedAlloc(n); }
void operator delete(void* p) noexcept { CountedFree(p); }
void operator delete[](void* p) noexcept { CountedFree(p); }
void operator delete(void* p, size_t) noexcept { CountedFree(p); }
void operator delete[](void* p, size_t) noexcept { CountedFree(p); }
// Every allocation form must go through the counting header, including the
// nothrow forms (std::stable_sort's temporary buffer uses them).
void* operator new(size_t n, const std::nothrow_t&) noexcept {
  return TryCountedAlloc(n);
}
void* operator new[](size_t n, const std::nothrow_t&) noexcept {
  return TryCountedAlloc(n);
}
void operator delete(void* p, const std::nothrow_t&) noexcept { CountedFree(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept {
  CountedFree(p);
}

namespace {

namespace pk = arixv::pack;

void PrintBlock(const pk::bulk::BlockProfile& block, unsigned stage,
                size_t index, uint64_t raw, double ms) {
  const auto& stats = block.stats;
  using Count = unsigned long long;
  std::printf("{\"stage\":%u,\"index\":%zu,\"members\":%u,\"stored\":%s,"
              "\"raw_bytes\":%llu,\"payload_bytes\":%llu,\"serial_ms\":%.6f,"
              "\"roots\":%u,\"root_raw_bytes\":%llu,\"root_bytes\":%llu,"
              "\"deltas\":%u,\"duplicates\":%u,\"remap_bases\":%u,"
              "\"command_bytes\":%llu,\"residual_bytes\":%llu,"
              "\"residual_words\":%llu,\"copy_bytes\":%llu,\"patches\":%llu}",
              stage, index, block.members, stats.stored_blocks ? "true" : "false",
              Count(raw), Count(block.payload_bytes), ms, stats.bulk_arx2,
              Count(block.root_raw_bytes), Count(stats.bulk_arx2_bytes),
              stats.bulk_delta, stats.bulk_dup, stats.bulk_remap_bases,
              Count(stats.bulk_cmd_bytes), Count(stats.bulk_residual_bytes),
              Count(stats.bulk_residual_words), Count(4 * stats.bulk_copied_words),
              Count(stats.bulk_patches));
}

double NowMs() {
  using C = std::chrono::steady_clock;
  return std::chrono::duration<double, std::milli>(
             C::now().time_since_epoch())
      .count();
}

bool ReadFile(const std::string& path, std::vector<uint8_t>* out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  out->assign(std::istreambuf_iterator<char>(f),
              std::istreambuf_iterator<char>());
  return true;
}

std::vector<uint64_t> ParseList(const std::string& s) {
  std::vector<uint64_t> v;
  std::stringstream ss(s);
  std::string tok;
  while (std::getline(ss, tok, ',')) {
    if (!tok.empty()) v.push_back(std::strtoull(tok.c_str(), nullptr, 10));
  }
  return v;
}

// Job-system stand-in (as in arixv_struct_parallel): W-1 threads + caller.
class Pool {
 public:
  explicit Pool(unsigned workers) {
    for (unsigned i = 1; i < workers; ++i) {
      threads_.emplace_back([this] { Loop(); });
    }
  }
  ~Pool() {
    {
      std::lock_guard<std::mutex> l(mu_);
      stop_ = true;
      ++gen_;
    }
    cv_.notify_all();
    for (auto& t : threads_) t.join();
  }
  void Run(size_t n, const std::function<void(size_t)>& task) {
    if (n == 0) return;
    {
      std::lock_guard<std::mutex> l(mu_);
      task_ = &task;
      n_ = n;
      next_.store(0);
      active_ = threads_.size();
      ++gen_;
    }
    cv_.notify_all();
    Work();
    std::unique_lock<std::mutex> l(mu_);
    done_cv_.wait(l, [this] { return active_ == 0; });
    task_ = nullptr;
  }

 private:
  void Work() {
    for (;;) {
      const size_t i = next_.fetch_add(1);
      if (i >= n_) return;
      (*task_)(i);
    }
  }
  void Loop() {
    uint64_t seen = 0;
    for (;;) {
      {
        std::unique_lock<std::mutex> l(mu_);
        cv_.wait(l, [&] { return gen_ != seen; });
        seen = gen_;
        if (stop_) return;
      }
      Work();
      {
        std::lock_guard<std::mutex> l(mu_);
        if (--active_ == 0) done_cv_.notify_one();
      }
    }
  }
  std::vector<std::thread> threads_;
  std::mutex mu_;
  std::condition_variable cv_, done_cv_;
  uint64_t gen_ = 0;
  bool stop_ = false;
  const std::function<void(size_t)>* task_ = nullptr;
  size_t n_ = 0;
  size_t active_ = 0;
  std::atomic<size_t> next_{0};
};

struct Outputs {
  std::vector<std::vector<uint8_t>> data;
  std::vector<void*> ptrs;
  std::vector<size_t> caps;
  arixv_pack_outputs view{};
};
void MakeOutputs(const std::vector<arixv_pack_module_info>& mi, Outputs* o) {
  o->data.resize(mi.size());
  o->ptrs.resize(mi.size());
  o->caps.resize(mi.size());
  for (size_t i = 0; i < mi.size(); ++i) {
    o->data[i].resize(static_cast<size_t>(mi[i].size));
    o->ptrs[i] = o->data[i].data();
    o->caps[i] = o->data[i].size();
  }
  o->view = {sizeof(arixv_pack_outputs), static_cast<uint32_t>(mi.size()),
             o->ptrs.data(), o->caps.data()};
}

std::vector<uint8_t> Arx2Encode(const std::vector<uint8_t>& m) {
  size_t n = arixv_encode_bound(m.size(), nullptr);
  std::vector<uint8_t> out(n);
  if (arixv_encode(m.data(), m.size(), out.data(), &n, nullptr) !=
      ARIXV_STATUS_OK) {
    std::abort();
  }
  out.resize(n);
  return out;
}

arixv_status Arx2Decode(const std::vector<uint8_t>& blob,
                        std::vector<uint8_t>& out) {
  size_t n = 0;
  arixv_status s = arixv_decode(blob.data(), blob.size(), nullptr, &n, nullptr);
  if (s != ARIXV_STATUS_OK) return s;
  out.resize(n);
  return arixv_decode(blob.data(), blob.size(), out.data(), &n, nullptr);
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<uint64_t> pars = {1, 4, 8, 16}, workers = {1, 4, 8, 16};
  int runs = 5;
  uint32_t budget = 0;
  uint32_t flags = 0;
  bool profile = false;
  bool initial = false, two_pass = false, sweep = false;
  bool span_plan_set = false;
  uint8_t span_plan = pk::kSpanPlanAuto;
  std::string span_plan_name = "default";

  std::string id;
  int i = 1;
  for (; i < argc; ++i) {
    const std::string s = argv[i];
    if (s == "--") {
      ++i;
      break;
    }
    if (s == "--initial-layout") {
      initial = profile = true;
      continue;
    }
    if (s == "--sweep") {
      sweep = profile = true;
      continue;
    }
    if (s == "--two-pass") {
      two_pass = profile = true;
      continue;
    }
    if (s == "--profile-blocks") {
      profile = true;
      continue;
    }
    if (s == "--fast-decode") {
      flags |= ARIXV_PACK_ENCODE_FAST_DECODE;
      continue;
    }
    if (s == "--v1") {
      flags |= ARIXV_PACK_ENCODE_V1;
      continue;
    }
    if (s == "--bulk") {
      flags |= ARIXV_PACK_ENCODE_BULK;
      continue;
    }
    if (s == "--bulk-only") {
      flags |= ARIXV_PACK_ENCODE_BULK_ONLY;
      continue;
    }
    if (i + 1 >= argc) return 2;
    if (s == "--parallelism") pars = ParseList(argv[++i]);
    else if (s == "--workers") workers = ParseList(argv[++i]);
    else if (s == "--runs") runs = std::atoi(argv[++i]);
    else if (s == "--id") id = argv[++i];
    else if (s == "--budget") budget = static_cast<uint32_t>(std::atoi(argv[++i]));
    else if (s == "--span-plan") {
      span_plan_name = argv[++i];
      span_plan_set = true;
      profile = true;
      if (span_plan_name == "auto") span_plan = pk::kSpanPlanAuto;
      else if (span_plan_name == "legacy") span_plan = pk::kSpanPlanLegacy;
      else if (span_plan_name == "size") span_plan = pk::kSpanPlanSize;
      else if (span_plan_name == "tw4") span_plan = pk::kSpanPlanTw4;
      else if (span_plan_name == "fast") span_plan = pk::kSpanPlanFast;
      else if (span_plan_name == "fast-accept") span_plan = pk::kSpanPlanFastAccept;
      else return 2;
    }
    else return 2;
  }
  if (runs < 1 || initial + sweep + two_pass > 1) return 2;
  if (profile && !(flags & ARIXV_PACK_ENCODE_BULK_ONLY)) {
    std::fprintf(stderr, "profile modes require --bulk-only\n");
    return 2;
  }
  std::vector<std::vector<uint8_t>> mods;
  for (; i < argc; ++i) {
    if (argv[i][0] == '@') {
      std::ifstream list(argv[i] + 1);
      std::string line;
      while (std::getline(list, line)) {
        if (line.empty()) continue;
        mods.emplace_back();
        if (!ReadFile(line, &mods.back())) return 2;
      }
      continue;
    }
    mods.emplace_back();
    if (!ReadFile(argv[i], &mods.back())) return 2;
  }
  if (mods.empty()) return 2;
  size_t original = 0, largest = 0, largest_k = 0;
  std::vector<const void*> ptrs;
  std::vector<size_t> sizes;
  for (size_t k = 0; k < mods.size(); ++k) {
    ptrs.push_back(mods[k].empty() ? nullptr : mods[k].data());
    sizes.push_back(mods[k].size());
    original += mods[k].size();
    if (mods[k].size() > largest) {
      largest = mods[k].size();
      largest_k = k;
    }
  }
  // Independent ARX2 baseline: blobs, peak for the largest module, timing.
  std::vector<std::vector<uint8_t>> blobs;
  size_t arx2_bytes = 0;
  for (const auto& m : mods) {
    blobs.push_back(Arx2Encode(m));
    arx2_bytes += blobs.back().size();
  }
  int64_t arx2_peak = 0;
  {
    std::vector<uint8_t> o;
    o.reserve(largest);
    const int64_t base = t_cur;
    ResetPeak();
    (void)Arx2Decode(blobs[largest_k], o);
    arx2_peak = PeakSince(base);
  }
  std::vector<std::unique_ptr<Pool>> pools;
  for (uint64_t w : workers) {
    pools.push_back(std::make_unique<Pool>(static_cast<unsigned>(w)));
  }
  std::vector<double> arx2_ms(workers.size(), 1e300);
  for (int run = 0; run < runs; ++run) {
    for (size_t wi = 0; wi < workers.size(); ++wi) {
      std::vector<std::vector<uint8_t>> outs(mods.size());
      const double t = NowMs();
      pools[wi]->Run(mods.size(), [&](size_t k) {
        (void)Arx2Decode(blobs[k], outs[k]);
      });
      arx2_ms[wi] = std::min(arx2_ms[wi], NowMs() - t);
    }
  }

  struct Layout {
    uint32_t par, hubs, chains, target;
    bool balance;
  };
  std::vector<Layout> layouts;
  for (uint64_t width : pars) {
    if (width > UINT32_MAX || (sweep && (!width || width > UINT32_MAX / 2))) return 2;
    const auto p = static_cast<uint32_t>(width);
    layouts.push_back({p, UINT32_MAX, 0, 0, two_pass});
    if (!sweep || p == 1) continue;
    // Cross chain counts with cuts, then probe extra blocks on two layouts.
    layouts.push_back({p, UINT32_MAX, 0, 0, true});
    for (bool balance : {false, true}) {
      layouts.push_back({p, 0, 0, p, balance});
      for (uint32_t hubs : {p / 2, p, 2 * p}) {
        for (uint32_t chains : {0u, 1u, 2u, 4u, 8u}) {
          if ((chains == 0 && hubs == p / 2) || (chains && chains >= hubs)) continue;
          layouts.push_back({p, hubs, chains, p, balance});
        }
      }
      for (uint32_t target : {p + p / 2, 2 * p}) {
        layouts.push_back({p, p / 2, 0, target, balance});
        layouts.push_back({p, p, 4, target, balance});
      }
    }
  }
  for (const auto& layout : layouts) {
    const uint64_t par = layout.par;
    const bool single_layout = initial || sweep || layout.balance;
    const bool experimental = single_layout || span_plan_set;
    const arixv_pack_encode_options opt = {
        sizeof(arixv_pack_encode_options), flags, static_cast<uint32_t>(par),
        budget, 0};
    const uint32_t count = static_cast<uint32_t>(mods.size());
    std::vector<uint8_t> pack;
    double encode_total_ms = 0;
    if (!experimental) {
      size_t pack_size = arixv_pack_encode_bound(sizes.data(), count, &opt);
      pack.resize(pack_size);
      const double te = NowMs();
      const arixv_status est = arixv_pack_encode(
          ptrs.data(), sizes.data(), count, pack.data(), &pack_size, &opt);
      if (est != ARIXV_STATUS_OK) {
        std::fprintf(stderr, "encode failed: %s\n", arixv_status_string(est));
        return 1;
      }
      encode_total_ms = NowMs() - te;
      pack.resize(pack_size);
    }
    std::vector<pk::bulk::BlockProfile> blocks;
    pk::EncodeStats totals;
    if (profile) {
      std::vector<pk::ModuleView> views;
      for (const auto& mod : mods) views.push_back({mod.data(), mod.size()});
      pk::EncodeParams params;
      params.parallelism = opt.parallelism;
      params.latency_budget_pct = budget;
      params.single_layout = single_layout;
      params.balance_stage2_work = layout.balance;
      params.hub_target = layout.hubs;
      params.stage1_chains = layout.chains;
      params.stage2_target = layout.target;
      if (span_plan_set) params.span_plan = span_plan;
      std::vector<uint8_t> replay;
      const double start = NowMs();
      if (pk::bulk::Encode(views.data(), count, params, &replay, &totals,
                           &blocks) != ARIXV_STATUS_OK) return 1;
      if (experimental) {
        encode_total_ms = NowMs() - start;
        pack.swap(replay);
      } else if (replay != pack) {
        std::fprintf(stderr, "profile replay disagrees with public encode\n");
        return 1;
      }
    }
    arixv_pack_info info{};
    info.struct_size = sizeof(info);
    if (arixv_pack_inspect(pack.data(), pack.size(), &info) != ARIXV_STATUS_OK) {
      return 1;
    }
    std::vector<arixv_pack_module_info> mi(info.module_count);
    if (arixv_pack_inspect_modules(pack.data(), pack.size(), mi.data(),
                                   info.module_count) != ARIXV_STATUS_OK) return 1;
    if (profile) {
      if (blocks.size() != info.stage1_block_count + info.stage2_block_count) return 1;
      uint64_t bytes = totals.header_bytes;
      for (const auto& block : blocks) bytes += block.payload_bytes;
      if (bytes != pack.size()) return 1;
    }
    // Validation cost per call (whole-header parse).
    const int vreps = 200;
    double tv = NowMs();
    for (int k = 0; k < vreps; ++k) {
      arixv_pack_inspect_modules(pack.data(), pack.size(), mi.data(),
                                 info.module_count);
    }
    const double validate_us = (NowMs() - tv) * 1000.0 / vreps;
    // Block bytes per job.
    std::vector<uint64_t> s1_bytes(info.stage1_block_count, 0),
        s2_bytes(info.stage2_block_count, 0);
    for (const auto& m : mi) {
      (m.stage == ARIXV_PACK_STAGE_1 ? s1_bytes : s2_bytes)[m.block_index] +=
          m.size;
    }
    uint64_t stage1_bytes = 0, largest_block_bytes = 0;
    for (uint64_t b : s1_bytes) {
      stage1_bytes += b;
      largest_block_bytes = std::max(largest_block_bytes, b);
    }
    for (uint64_t b : s2_bytes) {
      largest_block_bytes = std::max(largest_block_bytes, b);
    }
    std::vector<uint8_t> scratch(static_cast<size_t>(info.scratch_size));
    const size_t ss = scratch.size();
    void* sp = ss ? scratch.data() : nullptr;
    // Serial pass: verification and per-job private peaks.
    Outputs out;
    MakeOutputs(mi, &out);
    bool ok = arixv_pack_reset_scratch(pack.data(), pack.size(), sp, ss) ==
              ARIXV_STATUS_OK;
    int64_t worst_peak = 0;
    uint64_t worst_block = 0;
    double worst_per_block = 0;
    auto measure = [&](arixv_status st, int64_t peak, uint64_t block_bytes) {
      ok = ok && st == ARIXV_STATUS_OK;
      if (peak > worst_peak) {
        worst_peak = peak;
        worst_block = block_bytes;
      }
      if (block_bytes) {
        worst_per_block =
            std::max(worst_per_block, static_cast<double>(peak) / block_bytes);
      }
    };
    std::vector<double> t1(info.stage1_block_count), t2(info.stage2_block_count);
    for (int run = 0; ok && run < (profile ? runs : 1); ++run) {
      if (run && arixv_pack_reset_scratch(pack.data(), pack.size(), sp, ss) !=
                     ARIXV_STATUS_OK) return 1;
      auto serial = [&](auto decode, const auto& sizes_by_block, auto& times) {
        for (uint32_t block = 0; block < times.size(); ++block) {
          const int64_t base = t_cur;
          ResetPeak();
          const double start = NowMs();
          const arixv_status status = decode(pack.data(), pack.size(), block,
                                             &out.view, sp, ss, nullptr);
          const double elapsed = NowMs() - start;
          times[block] = run ? std::min(times[block], elapsed) : elapsed;
          measure(status, PeakSince(base), sizes_by_block[block]);
        }
      };
      serial(arixv_pack_decode_stage1, s1_bytes, t1);
      serial(arixv_pack_decode_stage2, s2_bytes, t2);
    }
    // Critical-path model from serial job times: each stage is list-
    // scheduled in index order on W workers.
    auto makespan = [](const std::vector<double>& jobs, size_t w) {
      std::vector<double> load(std::max<size_t>(w, 1), 0);
      for (double j : jobs) {
        *std::min_element(load.begin(), load.end()) += j;
      }
      return jobs.empty() ? 0.0 : *std::max_element(load.begin(), load.end());
    };
    double max1 = 0, max2 = 0, sum = 0;
    for (double x : t1) { max1 = std::max(max1, x); sum += x; }
    for (double x : t2) { max2 = std::max(max2, x); sum += x; }
    for (size_t k = 0; ok && k < mods.size(); ++k) ok = out.data[k] == mods[k];
    // Single-call decode: verified, then timed on the calling thread.
    double single_ms = 1e300;
    {
      Outputs so;
      MakeOutputs(mi, &so);
      ok = ok && arixv_pack_decode(pack.data(), pack.size(), &so.view,
                                   nullptr) == ARIXV_STATUS_OK;
      for (size_t k = 0; ok && k < mods.size(); ++k) ok = so.data[k] == mods[k];
      for (int run = 0; ok && run < runs; ++run) {
        const double t = NowMs();
        arixv_pack_decode(pack.data(), pack.size(), &so.view, nullptr);
        single_ms = std::min(single_ms, NowMs() - t);
      }
    }
    // Measure both stage-2 dispatch orders on the same encoded bytes.
    std::vector<uint32_t> order(t2.size());
    for (uint32_t j = 0; j < order.size(); ++j) order[j] = j;
    if (sweep) {
      auto work = [&](uint32_t j) {
        const auto& b = blocks[t1.size() + j];
        return s2_bytes[j] + 15 * (b.root_raw_bytes + 4 * b.stats.bulk_residual_words);
      };
      std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        return work(a) > work(b);
      });
    }
    std::vector<double> work_ms(workers.size(), 1e300);
    std::vector<double> ms(workers.size(), 1e300);
    std::vector<double> reset_ms(workers.size()), stage1_ms(workers.size()),
        stage2_ms(workers.size());
    for (int run = 0; ok && run < runs; ++run) {
      for (int pass = 0; pass < (sweep ? 2 : 1); ++pass) {
        const bool by_work = sweep && (run + pass) % 2;
        for (size_t wi = 0; wi < workers.size(); ++wi) {
          Outputs o;
          MakeOutputs(mi, &o);
          const double t = NowMs();
          arixv_pack_reset_scratch(pack.data(), pack.size(), sp, ss);
          const double ready = profile ? NowMs() : 0;
          pools[wi]->Run(info.stage1_block_count, [&](size_t b) {
            arixv_pack_decode_stage1(pack.data(), pack.size(),
                                     static_cast<uint32_t>(b), &o.view, sp, ss,
                                     nullptr);
          });
          const double joined = profile ? NowMs() : 0;
          pools[wi]->Run(info.stage2_block_count, [&](size_t b) {
            const auto job = by_work ? order[b] : static_cast<uint32_t>(b);
            arixv_pack_decode_stage2(pack.data(), pack.size(), job,
                                     &o.view, sp, ss, nullptr);
          });
          const double done = NowMs();
          if (sweep && run == 0 && o.data != mods) return 1;
          if (by_work) {
            work_ms[wi] = std::min(work_ms[wi], done - t);
          } else if (done - t < ms[wi]) {
            ms[wi] = done - t;
            if (profile) {
              reset_ms[wi] = ready - t;
              stage1_ms[wi] = joined - ready;
              stage2_ms[wi] = done - joined;
            }
          }
        }
      }
    }
    std::printf(
        "{\"id\":\"%s\",\"flags\":%u,\"bulk\":%d,\"budget\":%u,\"parallelism\":%llu,\"members\":%zu,"
        "\"original_bytes\":%zu,\"arx2_bytes\":%zu,\"pack_bytes\":%zu,"
        "\"stage1_blocks\":%u,\"stage2_blocks\":%u,\"stage1_bytes\":%llu,"
        "\"scratch_size\":%llu,\"largest_block_bytes\":%llu,"
        "\"validate_us\":%.2f,\"worst_job_peak\":%lld,"
        "\"worst_job_block_bytes\":%llu,\"worst_peak_per_block_byte\":%.2f,"
        "\"arx2_largest_module\":%zu,\"arx2_peak\":%lld,"
        "\"encode_ms\":%.1f,\"verified\":%s,\"job_ms_sum\":%.3f,"
        "\"stage1_job_ms_max\":%.3f,\"stage2_job_ms_max\":%.3f,"
        "\"single_ms\":%.3f,\"workers\":[",
        id.c_str(), flags, (info.flags & ARIXV_PACK_INFO_BULK) ? 1 : 0, budget, static_cast<unsigned long long>(par), mods.size(),
        original, arx2_bytes, pack.size(), info.stage1_block_count,
        info.stage2_block_count,
        static_cast<unsigned long long>(stage1_bytes),
        static_cast<unsigned long long>(info.scratch_size),
        static_cast<unsigned long long>(largest_block_bytes), validate_us,
        static_cast<long long>(worst_peak),
        static_cast<unsigned long long>(worst_block), worst_per_block, largest,
        static_cast<long long>(arx2_peak), encode_total_ms,
        ok ? "true" : "false", sum, max1, max2, single_ms);
    for (size_t wi = 0; wi < workers.size(); ++wi) {
      std::printf("%s{\"w\":%llu,\"pack_ms\":%.3f,\"arx2_ms\":%.3f,"
                  "\"model_ms\":%.3f",
                  wi ? "," : "", static_cast<unsigned long long>(workers[wi]),
                  ms[wi], arx2_ms[wi],
                  makespan(t1, workers[wi]) + makespan(t2, workers[wi]));
      if (sweep) std::printf(",\"work_ms\":%.6f", work_ms[wi]);
      if (profile) {
        std::printf(",\"reset_ms\":%.6f,\"stage1_ms\":%.6f,\"stage2_ms\":%.6f",
                    reset_ms[wi], stage1_ms[wi], stage2_ms[wi]);
      }
      std::printf("}");
    }
    if (profile) {
      if (sweep) {
        std::printf("],\"hub_target\":%u,\"chains\":%u,\"target\":%u",
                    layout.hubs == UINT32_MAX ? layout.par / 2 : layout.hubs,
                    layout.chains, layout.target ? layout.target : layout.par);
      } else {
        std::printf("]");
      }
      std::printf(",\"pack_fnv64\":\"%016llx\",\"single_layout\":%s,\"span_plan\":\"%s\"",
                  static_cast<unsigned long long>(pk::Fnv1a(pack.data(), pack.size())),
                  single_layout ? "true" : "false", span_plan_name.c_str());
      std::printf(",\"two_pass\":%s,\"header_bytes\":%llu,\"blocks\":[",
                  layout.balance ? "true" : "false",
                  static_cast<unsigned long long>(totals.header_bytes));
      for (size_t job = 0; job < blocks.size(); ++job) {
        if (job) std::printf(",");
        const bool first = job < t1.size();
        const size_t index = first ? job : job - t1.size();
        PrintBlock(blocks[job], first ? 1 : 2, index,
                   (first ? s1_bytes : s2_bytes)[index], (first ? t1 : t2)[index]);
      }
    }
    std::printf("]}\n");
    if (!ok) return 1;
  }
  return 0;
}
