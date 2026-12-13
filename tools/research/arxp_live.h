// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
#pragma once
#include "arxp_joint.h"
#include "arxp_remap_exp.h"
#include "arxp_residual_ctx.h"
#include "arxp_stream.h"
#include "pack_bulk.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace arixv_trace::joint {
namespace rm = remap_exp;
namespace bulk = arixv::pack::bulk;

struct Mode {
  bool graph;
  unsigned window;
  const char* name;
};
constexpr Mode modes[] = {{false, 0, "local"},
                          {false, 4, "balanced"},
                          {true, 8, "max"},
                          {false, 8, "rich-local"}};

class Tables {
 public:
  Tables(bool graph, uint32_t block, uint8_t stage, const rm::Stage1Snapshot*);
  ~Tables();
  rm::Stage1SnapshotPtr Snapshot();
  void Encode(arixv::RangeEncoder&, const Trace&, uint32_t member);
  bool Decode(arixv::RangeDecoder&, const rctx::MemberView&, int32_t bound,
              std::vector<Words>&);
  void Finish(const rctx::MemberView&, uint32_t max_id);

 private:
  struct State;
  std::unique_ptr<State> state;
};

class Context : public rctx::ContextSink {
 public:
  explicit Context(unsigned window);
  bool MemberData(arixv::ResidualStream&, const rctx::MemberView&,
                  size_t& cursor);
  void Add(uint32_t before, const uint32_t* words, uint32_t n) override;
  void Walked(uint64_t) override {}

 private:
  std::unique_ptr<rctx::ContextPolicy> policy;
  struct Entry {
    uint32_t before;
    const uint32_t* words;
    uint32_t n;
  };
  std::vector<Entry> entries;
};
struct Directory {
  uint32_t s1;
  std::vector<uint64_t> sizes, lengths;
  std::vector<uint8_t> stored;
  std::vector<std::vector<uint32_t>> order;
  size_t offset;
};
bool Inspect(const Bytes&, Directory&);
// With `alt`, each coded block also tries that patch stream and keeps the
// shorter command stream (block mode bit 4 marks `alt`).
bool Bake(const Trace&, Factory, Mode, Bytes&, unsigned& fallbacks,
          Factory alt = nullptr, unsigned* alt_blocks = nullptr);
std::unique_ptr<PatchStream> MakeStream();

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

// Decodes a pack baked by Bake with the same patch-stream factory.
bool Decode(const Bytes&, Pool&, std::vector<Bytes>& out, Factory factory,
            Factory alt = nullptr);
}  // namespace arixv_trace::joint
