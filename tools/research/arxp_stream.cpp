// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
// Compile the model in this research TU to reach its instruction-level
// primitives. This replaces model.cpp only in the benchmark executable.
#include "arxp_stream.h"

#include "model.cpp"

namespace arixv {
inline namespace v1 {
namespace {
// Teach the normal probability models without writing range or rANS bits.
struct ObserveBits {
  static constexpr bool kEncoding = true, kRawResidual = false, kObserving = true;
  ARIXV_FORCE_INLINE bool CodeBit(Prob& p, bool b) {
    p.UpdateFromRawBranchless(p.raw(), b ? 1 : 0);
    return b;
  }
  uint32_t CodeBitsDirect(uint32_t v, int) { return v; }
  template <int N, int Rate>
  ARIXV_FORCE_INLINE uint32_t CodeSymbol(SymbolCdf& table, uint32_t v) {
    SymbolCdfUpdate<N, Rate>(table, static_cast<int>(v));
    return v;
  }
  ARIXV_FORCE_INLINE ObserveBits& BeginSymbols() { return *this; }
  template <int N, int Rate>
  ARIXV_FORCE_INLINE uint32_t First(SymbolCdf& t, uint32_t v) {
    return CodeSymbol<N, Rate>(t, v);
  }
  template <int N, int Rate>
  ARIXV_FORCE_INLINE uint32_t Next(SymbolCdf& t, uint32_t v) {
    return CodeSymbol<N, Rate>(t, v);
  }
  bool exhausted() const { return false; }
};
struct ObserveIO {
  const uint32_t* data;
  uint32_t BodyWord(size_t i) const { return data[i]; }
  const uint32_t* BodyWordPtr(size_t i) const { return data + i; }
  void EmitBodyWord(uint32_t) {}
  void PatchBodyWord(size_t, uint32_t) {}
};
}  // namespace

struct ResidualStream::Impl {
  ModelState model;
  InstructionCarry carry;
  NoModuleHook hook;
  size_t pos = 0, size;
  struct Writer {
    RangeEncoder range;
    BitEncoder bits;
    EncodeIO io;
    Writer(std::vector<uint32_t>& w, std::vector<uint8_t>& data)
        : range(data),
          bits(range),
          io(reinterpret_cast<const uint8_t*>(w.data()), w.size() * 4) {}
  };
  struct Reader {
    RangeDecoder range;
    BitDecoder bits;
    DecodeIO io;
    Reader(std::vector<uint32_t>& w, const uint8_t* data, size_t n)
        : range(data, n),
          bits(range),
          io(reinterpret_cast<uint8_t*>(w.data()), w.size() * 4) {}
  };
  std::unique_ptr<Writer> writer;
  std::unique_ptr<Reader> reader;
  explicit Impl(size_t words) : size(words - 5) {
    model.tracker.Reserve(words);
  }
  template <class Stream>
  bool Advance(Stream& s, size_t end) {
    if (end > size) return false;
    while (pos < end) {
      if (s.bits.exhausted()) return false;
      CodeInstruction(model, s.bits, s.io, size, pos, carry, hook);
    }
    return true;
  }
};
ResidualStream::ResidualStream(std::vector<uint32_t>& w,
                               std::vector<uint8_t>& data)
    : impl_(new Impl(w.size())) {
  auto& s = *impl_;
  s.writer = std::make_unique<Impl::Writer>(w, data);
  CodeModuleHeader(s.model, s.writer->bits, s.writer->io);
}
ResidualStream::ResidualStream(std::vector<uint32_t>& w, const uint8_t* data,
                               size_t len)
    : impl_(new Impl(w.size())) {
  auto& s = *impl_;
  s.reader = std::make_unique<Impl::Reader>(w, data, len);
  CodeModuleHeader(s.model, s.reader->bits, s.reader->io);
}
ResidualStream::~ResidualStream() = default;
void ResidualStream::ObserveBatch(const ObserveSpan* spans, size_t count) {
  auto& s = *impl_;
  ObserveBits bits;
  for (size_t i = 0; i < count; ++i) {
    ObserveIO io{spans[i].words};
    size_t p = 0;
    CodeInstruction(s.model, bits, io, spans[i].count, p, s.carry, s.hook);
  }
}
void ResidualStream::Observe(const uint32_t* data, uint32_t n) {
  const ObserveSpan span{data, n};
  ObserveBatch(&span, 1);
}
bool ResidualStream::Through(size_t end) {
  auto& s = *impl_;
  return s.writer ? s.Advance(*s.writer, end) : s.Advance(*s.reader, end);
}
bool ResidualStream::Finish() {
  auto& s = *impl_;
  if (s.pos != s.size) return false;
  if (s.writer) {
    if (CodeModuleTail(s.model, s.writer->bits, s.writer->io) !=
        ARIXV_STATUS_OK)
      return false;
    s.writer->bits.Flush();
    return true;
  }
  return CodeModuleTail(s.model, s.reader->bits, s.reader->io) ==
             ARIXV_STATUS_OK &&
         s.reader->io.Complete() && s.reader->bits.ConsumedExactly();
}
}  // namespace v1
}  // namespace arixv
