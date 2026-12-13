// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
#pragma once
#include "arxp_joint.h"
#include "arxp_remap_exp.h"
#include "arxp_residual_ctx.h"
#include "arxp_stream.h"
#include "pack_bulk.h"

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
  Tables(bool graph, uint32_t block, uint8_t stage, const rm::Stage1Snapshot*,
         const std::vector<Words>* shared_distinct = nullptr);
  ~Tables();
  rm::Stage1SnapshotPtr Snapshot();
  void Encode(arixv::RangeEncoder&, const Trace&, uint32_t member);
  bool Decode(arixv::RangeDecoder&, const rctx::MemberView&, int32_t bound,
              std::vector<Words>&);
  bool DecodeLocal(arixv::RangeDecoder&, const rctx::MemberView&, int32_t bound,
                   const uint32_t** map_ptrs, uint32_t* map_sizes);
  void Finish(const rctx::MemberView&, uint32_t max_id);

 private:
  struct State;
  std::unique_ptr<State> state;
};

void BuildDistinctIds(const bulk::Member& m, Words& out,
                      std::vector<uint64_t>& seen, Words& scratch);

class Context : public rctx::ContextSink {
 public:
  explicit Context(unsigned window);
  bool MemberData(arixv::ResidualStream&, const rctx::MemberView&,
                  size_t& cursor);
  void Add(uint32_t before, const uint32_t* words, uint32_t n) override;
  void Walked(uint64_t) override {}

 private:
  std::unique_ptr<rctx::ContextPolicy> policy;
  std::vector<uint32_t> entry_before;
  std::vector<arixv::ResidualStream::ObserveSpan> entry_spans;
};
struct Directory {
  uint32_t s1;
  std::vector<uint64_t> sizes, lengths;
  std::vector<uint8_t> stored;
  std::vector<std::vector<uint32_t>> order;
  size_t offset;
};
bool Inspect(const Bytes&, Directory&);
// Calibration probe (arxp_replan.cpp): `skip_tables` drops the remap
// table symbols and `keep_v2_residual` the context residual, so differences
// between bakes price each part. The bytes are not decodable then.
struct BakeProbe {
  bool skip_tables = false, keep_v2_residual = false, no_fallback = false;
};
bool Bake(const Trace&, Factory, Mode, Bytes&, unsigned& fallbacks,
          const BakeProbe* probe = nullptr);
std::unique_ptr<PatchStream> MakeStream();
}  // namespace arixv_trace::joint
