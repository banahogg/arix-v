// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
#pragma once

// Trusted-input research prototype. Only the joint executable constructs
// these streams. No production decoder accepts the experimental tag.
#include "arxp_patch_pos.h"
#include "range_coder.h"

namespace arixv_trace {
namespace joint {

using Words = std::vector<uint32_t>;
using Bytes = std::vector<uint8_t>;

// One instance per coded block. Both subcoders share the command stream.
// The decoder receives the source and the already constructed base table,
// never the target member, patch count, offsets, values or encoder trace.
struct Copy {
  uint32_t member, slots, slot, base_member, len;
  const uint8_t* source;
  const uint32_t* ids;
  uint32_t max_id;
  const Words& map;
  uint32_t src, ib, ie;
};

struct Patches {
  Words offsets, values;
};

class PatchStream {
 public:
  virtual ~PatchStream() = default;
  virtual void Encode(arixv::RangeEncoder&, const Copy&, Patches&) = 0;
  virtual bool Decode(arixv::RangeDecoder&, const Copy&, Patches&) = 0;
};

using Factory = std::unique_ptr<PatchStream> (*)();
bool EncodePack(const Trace&, Factory, Bytes*);
bool DecodePack(const Bytes&, Factory, std::vector<Bytes>*, std::string*);

class Positions {
 public:
  Positions();
  ~Positions();
  void Encode(arixv::RangeEncoder&, const pos::SpanInput&, Words&);
  void Decode(arixv::RangeDecoder&, const pos::SpanInput&, Words&);
  void Finish(const pos::SpanInput&, const Patches&);

 private:
  struct State;
  std::unique_ptr<State> state_;
};

class Values {
 public:
  Values();
  ~Values();
  void Encode(arixv::RangeEncoder&, const Copy&, const pos::SpanInput&,
              Patches&);
  void Decode(arixv::RangeDecoder&, const Copy&, const pos::SpanInput&,
              Patches&);

 private:
  struct State;
  std::unique_ptr<State> state_;
};

// Tier 1 values one site at a time (span-local map experiment). One
// instance per coded block. `alt` adds a first candidate (kNone: none).
class SiteValues {
 public:
  SiteValues();
  ~SiteValues();
  void BeginMember(uint32_t slots);
  // Research statistics: hits[(at_id ? 8 : 0) + source], 7 = escape.
  void SetHitCounter(uint64_t* hits);
  // An inherited site that was not patched; `value` is its final word.
  void Observe(uint32_t slot, uint32_t base, uint32_t value);
  uint32_t Encode(arixv::RangeEncoder&, const Words& map, uint32_t slot,
                  uint32_t base, uint32_t mapped, bool at_id, uint32_t alt,
                  uint32_t actual, double* bits);
  uint32_t Decode(arixv::RangeDecoder&, const Words& map, uint32_t slot,
                  uint32_t base, uint32_t mapped, bool at_id, uint32_t alt);

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace joint
}  // namespace arixv_trace
