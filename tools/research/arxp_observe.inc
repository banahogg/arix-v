// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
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
