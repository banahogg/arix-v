// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
// Trusted-input benchmark. The only experimental inputs are baked in this
// process.
#include "arxp_live.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <thread>

#include "arixv/arixv.h"
#include "pack_features.h"

namespace arixv_trace::joint {
namespace ft = arixv::pack::features;
// Same caller-participating worker pool as pack_api_bench.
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

struct Job {
  uint32_t bi, first;
  bool stage1;
  const uint8_t* data;
  size_t len;
  std::vector<uint64_t> sizes;
  std::vector<uint8_t*> outs;
  std::vector<bulk::Member> own;
  std::vector<bulk::OwnScan> scans;
  bool Run(uint8_t mode, const std::vector<bulk::Member>& shared,
           const rm::Stage1Snapshot* snapshot, rm::Stage1SnapshotPtr& part) {
    if (!mode)
      return bulk::DecodeBlock(data, len, sizes.data(), outs.data(),
                               sizes.size(), shared.data(), shared.size(), &own,
                               &scans) == ARIXV_STATUS_OK;
    using namespace bulk;
    size_t n = 0, shift = 0;
    auto end = data + len;
    while (data < end) {
      auto c = *data++;
      n |= size_t(c & 127) << shift;
      if (!(c & 128)) break;
      shift += 7;
    }
    if (n > size_t(end - data)) return false;
    arixv::RangeDecoder rc(data, n);
    data += n;
    bulk::Models md{};
    Tables tables(mode & 4, bi, stage1 ? 1 : 2, snapshot);
    auto patches = MakeStream();
    Words residual;
    std::unique_ptr<arixv::ResidualStream> stream;
    std::unique_ptr<Context> ctx;
    size_t cursor = 0;
    if (rc.DecodeBit(md.has_residual)) {
      auto words = DecGamma(rc, md.residual_words);
      auto bytes = DecGamma(rc, md.residual_len);
      residual.resize(words + 5);
      size_t got = residual.size() * 4;
      if (bytes > size_t(end - data)) return false;
      if (mode & 2) {
        stream = std::make_unique<arixv::ResidualStream>(residual, data, bytes);
        ctx = std::make_unique<Context>((mode & 8) ? 8 : 4);
      } else if (arixv_decode(data, bytes, residual.data(), &got, nullptr) !=
                     ARIXV_STATUS_OK ||
                 got != residual.size() * 4)
        return false;
      data += bytes;
    }
    own.resize(sizes.size());
    scans.resize(own.size());
    uint32_t ns = shared.size();
    auto at = [&](uint32_t g) -> const bulk::Member& {
      return g < ns ? shared[g] : own[g - ns];
    };
    Patches p;
    for (uint32_t j = 0; j < own.size(); ++j) {
      uint32_t g = ns + j;
      auto& m = own[j];
      auto out = outs[j];
      m.bytes = out;
      m.size = sizes[j];
      if (!m.size) continue;
      if (g && rc.DecodeBit(md.dup)) {
        auto d = DecGamma(rc, md.dup_dist);
        if (d > g || at(g - d).size != m.size) return false;
        std::memcpy(out, at(g - d).bytes, m.size);
        m.kind = ft::kDup;
        continue;
      }
      if (m.size < 20 || m.size % 4 || !rc.DecodeBit(md.delta)) {
        size_t got = m.size;
        auto bytes = DecGamma(rc, md.arx2_len);
        if (bytes > size_t(end - data) ||
            arixv_decode(data, bytes, out, &got, nullptr) != ARIXV_STATUS_OK ||
            got != m.size)
          return false;
        data += bytes;
        m.kind = ft::kArx2;
        continue;
      }
      m.kind = ft::kDelta;
      auto nb = DecGamma(rc, md.num_bases);
      if (!nb || nb > kMaxBases) return false;
      rctx::MemberView v;
      v.order = rctx::Order::kMember;
      v.block = bi;
      v.member = first + j;
      v.body_words = m.size / 4 - 5;
      rctx::BaseView bases[kMaxBases];
      v.bases = bases;
      v.num_bases = nb;
      for (uint32_t i = 0; i < nb; ++i) {
        auto d = DecGamma(rc, md.base_dist);
        if (!d || d > g) return false;
        auto key = g - d;
        if (key >= ns) EnsureScanned(&own[key - ns], &scans[key - ns]);
        auto& b = at(key);
        if (!b.indexed) return false;
        bases[i] = {key < ns ? key : first + key - ns,
                    key < ns,
                    true,
                    reinterpret_cast<const uint32_t*>(b.bytes) + 5,
                    uint32_t(b.size / 4 - 5),
                    b.ids,
                    b.nids,
                    nullptr,
                    b.max_id + 1};
      }
      const auto h = bases[0].body - 5;
      std::memcpy(v.header, h, 20);
      if (!rc.DecodeBit(md.same_hdr))
        for (int i : {1, 2, 4}) v.header[i] = DecFull(rc, md.hdr_word);
      int32_t delta = UnZigZag(DecFull(rc, md.bound_delta));
      v.header[3] += uint32_t(delta);
      std::memcpy(out, v.header, 20);
      auto body = reinterpret_cast<uint32_t*>(out) + 5;
      std::vector<Words> maps;
      if (!tables.Decode(rc, v, delta, maps)) return false;
      uint32_t expected[kMaxBases] = {};
      uint32_t slot = 0, prev = 0, literals = 0;
      std::vector<rctx::SpanView> spans;
      std::vector<std::pair<uint32_t, uint32_t>> ranges;
      for (uint32_t pos = 0; pos < v.body_words;) {
        prev = rc.DecodeBit(md.span_is_copy[prev]);
        if (prev && nb > 1 && rc.DecodeBit(md.switch_base))
          slot = DecU32(rc, md.base_slot);
        auto count = DecGamma(rc, md.span_len[prev]);
        if (slot >= nb || !count || count > v.body_words - pos) return false;
        if (!prev) {
          spans.push_back({false, false, pos, count});
          literals += count;
        } else {
          auto src = expected[slot];
          if (!rc.DecodeBit(md.src_is_expected))
            src += uint32_t(UnZigZag(DecFull(rc, md.src_delta)));
          auto& b = bases[slot];
          if (uint64_t(src) + count > b.body_words) return false;
          expected[slot] = src + count;
          auto dst = body + pos;
          std::memcpy(dst, b.body + src, 4ull * count);
          auto& map = maps[slot];
          uint32_t ib = 0, ie = 0;
          if (b.num_ids) {
            ib = std::lower_bound(b.ids, b.ids + b.num_ids, src) - b.ids;
            ie = ib;
            while (ie < b.num_ids && b.ids[ie] < src + count) {
              auto& word = dst[b.ids[ie++] - src];
              if (!map.empty()) word = map[word];
            }
          }
          Copy c{v.member, nb,
                 slot,     b.key,
                 count,    reinterpret_cast<const uint8_t*>(b.body + src),
                 b.ids,    b.map_size - 1,
                 map,      src,
                 ib,       ie};
          p.offsets.clear();
          p.values.clear();
          if (!patches->Decode(rc, c, p)) return false;
          for (size_t i = 0; i < p.offsets.size(); ++i)
            dst[p.offsets[i]] = p.values[i];
          spans.push_back({true, true, pos, count, slot, src, dst});
          ranges.emplace_back(ib, ie);
        }
        pos += count;
      }
      v.spans = spans.data();
      v.num_spans = spans.size();
      size_t read = cursor + 5;
      if (literals && stream) {
        if (!ctx->MemberData(*stream, v, cursor)) return false;
      } else
        cursor += literals;
      size_t k = 0;
      auto& ids = scans[j].ids;
      for (auto& sp : spans) {
        if (sp.copy) {
          auto r = ranges[k++];
          InheritIds(bases[sp.slot].ids, r.first, r.second, sp.src, sp.at,
                     reinterpret_cast<const uint8_t*>(sp.words), &ids,
                     &m.max_id);
        } else {
          if (read + sp.len > residual.size()) return false;
          std::memcpy(body + sp.at, residual.data() + read, 4ull * sp.len);
          read += sp.len;
          ScanRange(out + 20, sp.at, sp.len, &ids, &m.max_id);
        }
      }
      m.scanned = m.indexed = true;
      m.ids = ids.data();
      m.nids = ids.size();
      tables.Finish(v, m.max_id);
    }
    if (stage1 && (mode & 4)) part = tables.Snapshot();
    return data == end && !rc.exhausted() && rc.consumed_size() == n &&
           cursor == (residual.empty() ? 0 : residual.size() - 5) &&
           (!stream || stream->Finish());
  }
};

bool Decode(const Bytes& bytes, Pool& pool, std::vector<Bytes>& out) {
  Directory d;
  if (!Inspect(bytes, d)) return false;
  std::vector<Job> jobs(d.order.size());
  uint32_t first = 0;
  size_t off = d.offset;
  for (uint32_t i = 0; i < jobs.size(); ++i) {
    auto& j = jobs[i];
    j.bi = i;
    j.first = first;
    j.stage1 = i < d.s1;
    j.data = bytes.data() + off;
    j.len = d.lengths[i];
    off += j.len;
    for (auto module : d.order[i]) {
      ++first;
      j.sizes.push_back(d.sizes[module]);
      j.outs.push_back(out[module].data());
    }
  }
  if (off != bytes.size()) return false;
  std::vector<bulk::Member> shared;
  std::vector<rm::Stage1SnapshotPtr> parts(jobs.size());
  rm::Stage1SnapshotPtr snapshot;
  std::atomic<bool> ok{true};
  auto run = [&](size_t i) {
    auto& j = jobs[i];
    if (d.stored[i]) {
      j.scans.resize(j.sizes.size());
      for (size_t k = 0; k < j.sizes.size(); ++k) {
        auto n = j.sizes[k];
        if (n) std::memcpy(j.outs[k], j.data, n);
        j.data += n;
        j.own.push_back({j.outs[k], n});
        j.own.back().kind = ft::kStored;
      }
    } else {
      uint8_t mode = 0;
      if (bytes[3] == 'K') {
        mode = *j.data++;
        --j.len;
      }
      if (!j.Run(mode, shared, snapshot.get(), parts[i])) {
        ok = false;
        return;
      }
    }
    if (j.stage1)
      for (size_t k = 0; k < j.own.size(); ++k)
        bulk::PublishStage1(&j.own[k], &j.scans[k]);
  };
  pool.Run(d.s1, run);
  if (!ok) return false;
  for (size_t i = 0; i < d.s1; ++i)
    shared.insert(shared.end(), jobs[i].own.begin(), jobs[i].own.end());
  if (std::any_of(parts.begin(), parts.end(), [](auto& p) { return bool(p); }))
    snapshot = rm::MergeStage1Snapshots(parts);
  pool.Run(jobs.size() - d.s1, [&](size_t i) { run(i + d.s1); });
  return ok;
}
struct Result {
  const char* name;
  Bytes bytes;
  unsigned fallback = 0;
  std::vector<double> times;
};
bool Bench(const char* path, unsigned workers, int runs) {
  std::ifstream f(path, std::ios::binary);
  Bytes input((std::istreambuf_iterator<char>(f)), {});
  Trace t, refit;
  std::string err;
  if (!(input.size() > 8 &&
        (input[3] == 'T' ? Deserialize(input.data(), input.size(), &t, &err)
                         : ParsePack(input.data(), input.size(), &t, &err))) ||
      !RefitOverrides(t, &refit)) {
    std::fprintf(stderr, "read/refit %s %s\n", path, err.c_str());
    return false;
  }
  size_t raw = 0;
  std::vector<Bytes> out;
  for (auto& m : t.modules) {
    raw += m.size();
    out.emplace_back(m.size());
  }
  std::vector<Result> results = {{"v2", t.pack, 0, {}}};
  for (auto mode : modes) {
    Result r{mode.name, {}, 0, {}};
    if (!Bake(refit, MakeStream, mode, r.bytes, r.fallback)) return false;
    if (r.bytes.size() > t.pack.size()) return false;
    results.push_back(std::move(r));
  }
  Pool pool(workers);
  for (int i = 0; i <= runs; ++i)
    for (size_t j = 0; j < results.size(); ++j) {
      auto& r = results[(i + j) % results.size()];
      if (!i)
        for (auto& m : out) std::fill(m.begin(), m.end(), 0xa5);
      auto start = std::chrono::steady_clock::now();
      bool ok = Decode(r.bytes, pool, out);
      double ms = std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - start)
                      .count();
      if (!ok || out != t.modules) {
        std::fprintf(stderr, "decode %s %s ok=%d\n", path, r.name, ok);
        return false;
      }
      if (i) r.times.push_back(ms);
    }
  for (auto& r : results) {
    std::sort(r.times.begin(), r.times.end());
    uint64_t hash = 14695981039346656037ull;
    for (auto b : r.bytes) hash = (hash ^ b) * 1099511628211ull;
    std::printf("%s,%u,%s,%zu,%zu,%u,%016llx,%.6f,%.6f,%.6f\n", path, workers,
                r.name, raw, r.bytes.size(), r.fallback,
                (unsigned long long)hash, r.times[runs / 2], r.times[runs / 4],
                r.times[runs * 3 / 4]);
  }
  std::fflush(stdout);
  return true;
}
}  // namespace arixv_trace::joint
#ifndef ARIXV_LIVE_NO_MAIN
int main(int argc, char** argv) {
  if (argc < 4) return 2;
  unsigned workers = std::atoi(argv[1]);
  int runs = std::atoi(argv[2]);
  if (!workers || workers > 64 || runs < 1) return 2;
  std::puts("file,workers,mode,raw,bytes,fallback,fnv64,median_ms,q1_ms,q3_ms");
  for (int i = 3; i < argc; ++i)
    if (!arixv_trace::joint::Bench(argv[i], workers, runs)) return 1;
}
#endif
