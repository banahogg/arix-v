// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// ARXP v2 "bulk" block codec (docs/format-arxp.md §6): exact-input
// copy-and-patch of SPIR-V modules against earlier members, with ID remap
// tables, sparse word patches and ARX2-coded standalone members and literal
// residuals. Shared by the decoder (src/pack_bulk.cpp) and the encoder
// (src/pack_bulk_encode.cpp); the container is src/arixv_pack.cpp.

#ifndef ARIXV_PACK_BULK_H_
#define ARIXV_PACK_BULK_H_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "arixv/arixv.h"
#include "platform.h"
#include "range_coder.h"

namespace arixv {
inline namespace v1 {
namespace pack {
namespace bulk {

inline constexpr uint32_t kSpirvMagic = 0x07230203u;
// ID words with values at or above this are not ID positions (they are
// copied verbatim and patched if needed), which bounds every remap table.
inline constexpr uint32_t kMaxMapId = 1u << 18;
// Bases a delta member may name (bounds decoder remap-table memory).
inline constexpr uint32_t kMaxBases = 16;
// Blocks above this many raw bytes are stored: every stream length and
// word count in a bulk payload then fits the 32-bit gamma codes.
inline constexpr uint64_t kMaxBulkBlockBytes = uint64_t{1} << 31;

inline uint32_t LoadWord(const uint8_t* p) {
  uint32_t w;
  std::memcpy(&w, p, 4);
  return w;
}
inline void StoreWord(uint8_t* p, uint32_t w) { std::memcpy(p, &w, 4); }

// ID scan (normative, §6.2): frames the module and lists the body-word
// positions of its ID operands. Returns false unless `bytes` is a framed
// SPIR-V module: size >= 20, a multiple of 4, native magic, and every
// instruction with a word count >= 1 that ends within the module. Positions
// are ascending body-word indices (word 5 is body word 0); only IDs below
// kMaxMapId are listed, and `*max_id` is the largest listed value (0 if
// none). `frames`, when non-null, receives each instruction's (begin,
// nwords) in body words.
struct Frame {
  uint32_t begin;
  uint32_t nwords;
};
bool ScanIds(const uint8_t* bytes, size_t size, std::vector<uint32_t>* ids,
             uint32_t* max_id, std::vector<Frame>* frames = nullptr);
// Test hook: ScanIds without the fixed-word-count fast path (operand walk
// only); must list the same positions.
bool ScanIdsImpl(const uint8_t* bytes, size_t size, std::vector<uint32_t>* ids,
                 uint32_t* max_id, std::vector<Frame>* frames, bool use_fast);

// Range scan (§6.2) of a delta member's literal span: walks body words
// [begin, begin + len) like ScanIds, appending positions and raising
// *max_id, but stops quietly at an instruction that does not fit the span.
void ScanRange(const uint8_t* body, uint32_t begin, uint32_t len,
               std::vector<uint32_t>* ids, uint32_t* max_id);

// Inherited positions (§6.2) of a delta member's copy span: base body words
// [src, src + len) copied to body word `at`, where `base_ids[ib, ie)` are
// the base's ID positions in that range. `span` is the span's final words
// (after remap and patches). Appends each position whose final word is
// still below kMaxMapId, shifted to the target, and raises *max_id. With
// ScanRange for literal spans, the only derivation of a delta member's
// positions: the decoder and the encoder's in-block planning both call it.
ARIXV_FORCE_INLINE void InheritIds(const uint32_t* base_ids, uint32_t ib,
                                   uint32_t ie, uint32_t src, uint32_t at,
                                   const uint8_t* span,
                                   std::vector<uint32_t>* ids,
                                   uint32_t* max_id) {
  const uint32_t n = ie - ib;
  if (n == 0) return;
  const size_t old_size = ids->size();
  const size_t need = old_size + n;
  if (ids->capacity() < need) {
    const size_t grown = ids->capacity() * 2;
    ids->reserve(grown > need ? grown : need);
  }
  ids->resize(need);
  uint32_t* const beg = ids->data() + old_size;
  uint32_t* out = beg;
  uint32_t m = *max_id;
  const uint32_t delta = at - src;
  for (uint32_t i = ib; i < ie; ++i) {
    const uint32_t bp = base_ids[i];
    const uint32_t v = LoadWord(span + 4 * size_t{bp - src});
    if (v < kMaxMapId) {
      *out++ = bp + delta;
      if (v > m) m = v;
    }
  }
  ids->resize(old_size + static_cast<size_t>(out - beg));
  *max_id = m;
}

// ---- Command-stream primitives (§6.4) --------------------------------------
inline uint32_t BitWidth(uint32_t v) {
  return v == 0 ? 0u : static_cast<uint32_t>(32 - Clz32(v));
}

// Elias-gamma for v >= 1: unary bit length (one model per length), then the
// bits below the leading one, the first two with (length, depth) models and
// the rest direct.
struct GammaModel {
  Prob len[33];
  Prob mant[33][2];
};

inline void EncGamma(RangeEncoder& rc, GammaModel& g, uint32_t v) {
  const uint32_t n = BitWidth(v);
  uint32_t len = 1;
  while (len < 32) {
    const int gt = n > len ? 1 : 0;
    rc.EncodeBit(g.len[len], gt);
    if (!gt) break;
    ++len;
  }
  for (int j = static_cast<int>(len) - 2; j >= 0; --j) {
    const int depth = static_cast<int>(len) - 2 - j;
    const int bit = static_cast<int>((v >> j) & 1u);
    if (depth < 2) {
      rc.EncodeBit(g.mant[len][depth], bit);
    } else {
      rc.EncodeBitDirect(bit);
    }
  }
}

inline uint32_t DecGamma(RangeDecoder& rc, GammaModel& g) {
  uint32_t len = 1;
  while (len < 32 && rc.DecodeBit(g.len[len])) ++len;
  uint32_t out = 1;
  for (int j = static_cast<int>(len) - 2; j >= 0; --j) {
    const int depth = static_cast<int>(len) - 2 - j;
    const uint32_t bit =
        depth < 2 ? static_cast<uint32_t>(rc.DecodeBit(g.mant[len][depth]))
                  : static_cast<uint32_t>(rc.DecodeBitDirect());
    out = (out << 1) | bit;
  }
  return out;
}

// v >= 0 as gamma(v + 1); v <= 2^32 - 2.
inline void EncU32(RangeEncoder& rc, GammaModel& g, uint32_t v) {
  EncGamma(rc, g, v + 1u);
}
inline uint32_t DecU32(RangeDecoder& rc, GammaModel& g) {
  return DecGamma(rc, g) - 1u;
}

// Any 32-bit value: a zero flag; else a high-bit flag, then gamma(v) for
// v < 2^31 or the 31 low bits direct.
struct FullU32Model {
  Prob is_zero;
  GammaModel lo;
  Prob is_high;
};

inline void EncFull(RangeEncoder& rc, FullU32Model& m, uint32_t v) {
  if (v == 0) {
    rc.EncodeBit(m.is_zero, 1);
    return;
  }
  rc.EncodeBit(m.is_zero, 0);
  if ((v & 0x80000000u) == 0) {
    rc.EncodeBit(m.is_high, 0);
    EncGamma(rc, m.lo, v);
  } else {
    rc.EncodeBit(m.is_high, 1);
    for (int b = 30; b >= 0; --b) rc.EncodeBitDirect((v >> b) & 1u);
  }
}

inline uint32_t DecFull(RangeDecoder& rc, FullU32Model& m) {
  if (rc.DecodeBit(m.is_zero)) return 0u;
  if (!rc.DecodeBit(m.is_high)) return DecGamma(rc, m.lo);
  uint32_t v = 0x80000000u;
  for (int b = 30; b >= 0; --b) {
    v |= static_cast<uint32_t>(rc.DecodeBitDirect()) << b;
  }
  return v;
}

inline uint32_t ZigZag(int32_t s) {
  return (static_cast<uint32_t>(s) << 1) ^ static_cast<uint32_t>(s >> 31);
}
inline int32_t UnZigZag(uint32_t z) {
  return static_cast<int32_t>((z >> 1) ^ (0u - (z & 1u)));
}

// Adaptive models of one block's command stream, all starting at the default
// state (§6.4).
struct Models {
  Prob has_residual;
  GammaModel residual_words, residual_len;
  Prob dup;
  GammaModel dup_dist;
  Prob delta;
  GammaModel arx2_len;
  GammaModel num_bases, base_dist;
  Prob same_hdr;
  FullU32Model hdr_word, bound_delta;
  Prob uses_remap;
  GammaModel num_runs, run_skip, run_count;
  FullU32Model run_ddelta;
  GammaModel num_overrides, ov_skip;
  FullU32Model ov_delta;
  Prob span_is_copy[2];
  Prob switch_base;
  GammaModel base_slot;
  GammaModel span_len[2];
  Prob src_is_expected;
  FullU32Model src_delta;
  Prob has_patches;
  GammaModel num_patches, patch_skip;
  Prob patch_same_delta;
  FullU32Model patch_delta;
};

// ---- Block decode ----------------------------------------------------------
// A member visible to a block: a shared (stage-1) member or an earlier
// member of the same block. `ids` (ascending ID positions, §6.2) and
// `max_id` are valid when `indexed`; `scanned` says they were computed
// (delta members while decoding, others by a lazy ScanIds).
struct Member {
  const uint8_t* bytes = nullptr;
  uint64_t size = 0;
  bool scanned = false;
  bool indexed = false;  // has ID positions: usable as a copy base
  uint8_t kind = 0;      // features::Kind, for feature coverage
  const uint32_t* ids = nullptr;
  uint32_t nids = 0;
  uint32_t max_id = 0;
};

// Per own member: storage of its ID positions.
struct OwnScan {
  std::vector<uint32_t> ids;
};

// Decodes one bulk-coded payload: `count` members in coding order with the
// given sizes, written to outs[j] (capacity already checked; unaligned is
// fine), after `ns` shared members. On OK, own[j] holds member j's view
// (scanned only if some member used it as a base) and scans[j] its storage.
// On error the outputs are unspecified.
arixv_status DecodeBlock(const uint8_t* payload, size_t payload_size,
                         const uint64_t* sizes, uint8_t* const* outs,
                         uint32_t count, const Member* shared, size_t ns,
                         std::vector<Member>* own, std::vector<OwnScan>* scans);

// Scans `m` once (bytes and size must be set) into `storage`.
void EnsureScanned(Member* m, OwnScan* storage);

// Sets the ID positions a decoded stage-1 member publishes to stage 2
// (§6.2): the ones it was decoded with if it is a delta member, else the
// scan of its bytes. The only definition of that rule: both decode paths
// and the encoder's stage-2 planning call it.
void PublishStage1(Member* m, OwnScan* storage);

// ---- Reference checks of ID positions (§6.2) -------------------------------
// Independent recomputations of the ID positions and max_id that members
// derive, cache and publish, compared with what the codec computed. They
// run where ARIXV_PACK_CHECKS_ON is 1: by default when NDEBUG is not
// defined (like assert), and always in the libFuzzer library and
// pack_feature_gate, which set ARIXV_PACK_CHECKS=1. A failure prints the
// check and aborts. ARIXV_PACK_CHECKS=0 turns them off. Release builds
// compile the hooks to nothing; the verify functions below are plain
// functions that tests call directly in every build.
#if defined(ARIXV_PACK_CHECKS)
#if ARIXV_PACK_CHECKS
#define ARIXV_PACK_CHECKS_ON 1
#else
#define ARIXV_PACK_CHECKS_ON 0
#endif
#elif !defined(NDEBUG)
#define ARIXV_PACK_CHECKS_ON 1
#else
#define ARIXV_PACK_CHECKS_ON 0
#endif

namespace check {

inline constexpr bool kOn = ARIXV_PACK_CHECKS_ON != 0;

// One span of a delta member's coding history (§6.3), in coding order.
inline constexpr uint32_t kLiteral = 0xffffffffu;
struct Span {
  uint32_t len;
  uint32_t slot;  // base slot of a copy span, or kLiteral
  uint32_t src;   // first base body word of a copy span
};

// A copy base as a check sees it: its ID positions and body size.
struct Base {
  const uint32_t* ids;
  uint32_t nids;
  uint32_t body_words;
};

enum class Result {
  kOk,
  // The inputs cannot be trusted, so nothing was compared: a base whose ID
  // positions are not ascending within its body (only from caller scratch
  // that stage 1 did not write), or one whose positions share memory with
  // the member's output.
  kSkipped,
  kMismatch,
};

// A delta member's positions and max_id against a recomputation from its
// coding history and final body words (body word 0 at `body`): each
// literal span's range scan by the operand walk (no fixed-word-count fast
// path), each copy span's base positions within the copied range, shifted
// to the member and kept when the final word (after remap and patches) is
// below kMaxMapId. Never a full scan of the member. Reads only the body,
// within `body_words`, and the base positions, within `nids`.
Result VerifyDerived(const uint8_t* body, uint32_t body_words,
                     const Span* spans, size_t nspans, const Base* bases,
                     uint32_t nbases, const uint32_t* ids, uint32_t nids,
                     uint32_t max_id);

// Any other member's cached positions against the operand-walk scan of its
// bytes: `indexed` must match the scan's success and, if set, the
// positions and max_id its result.
Result VerifyScanned(const uint8_t* bytes, uint64_t size, bool indexed,
                     const uint32_t* ids, uint32_t nids, uint32_t max_id);

// Prints "ARXP check failed" with `what` and the location, then aborts.
[[noreturn]] void Fail(const char* what, const char* file, int line);

}  // namespace check

#define ARIXV_PACK_REQUIRE(cond, what)                                    \
  do {                                                                    \
    if (!(cond)) {                                                        \
      ::arixv::pack::bulk::check::Fail(what, __FILE__, __LINE__);         \
    }                                                                     \
  } while (0)

}  // namespace bulk
}  // namespace pack
}  // namespace v1
}  // namespace arixv

#endif  // ARIXV_PACK_BULK_H_
