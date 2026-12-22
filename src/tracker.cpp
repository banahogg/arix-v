// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause

#include "tracker.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <string>

#if ARIXV_RECENCY_SSE2
#include <emmintrin.h>
#elif ARIXV_RECENCY_NEON
#if defined(_MSC_VER)
#include <arm64_neon.h>
#else
#include <arm_neon.h>
#endif
#endif

#include "operand_cursor.h"

namespace arixv {
inline namespace v1 {
namespace {

static_assert(static_cast<uint8_t>(InstructionTypeClass::kOther) ==
                  static_cast<uint8_t>(Tracker::TypeClass::kOther),
              "generated type class values must match Tracker::TypeClass");
static_assert(static_cast<uint8_t>(InstructionTypeClass::kFunction) ==
                  static_cast<uint8_t>(Tracker::TypeClass::kFunction),
              "generated type class values must match Tracker::TypeClass");

Tracker::TypeClass ToTrackerTypeClass(InstructionTypeClass type_class) {
  return static_cast<Tracker::TypeClass>(static_cast<uint8_t>(type_class));
}

uint32_t StringSpanWords(const uint32_t* words, uint32_t word_index,
                         uint32_t remaining) {
  for (uint32_t i = 0; i < remaining; ++i) {
    const uint32_t word = words[word_index + i];
    for (uint32_t byte = 0; byte < 4; ++byte) {
      if (((word >> (byte * 8)) & 0xffu) == 0) {
        return i + 1;
      }
    }
  }
  return remaining + 1;
}

std::string ReadString(const uint32_t* words, uint32_t word_index,
                       uint32_t span) {
  std::string out;
  for (uint32_t i = 0; i < span; ++i) {
    const uint32_t word = words[word_index + i];
    for (uint32_t byte = 0; byte < 4; ++byte) {
      const char ch = static_cast<char>((word >> (byte * 8)) & 0xffu);
      if (ch == '\0') {
        return out;
      }
      out.push_back(ch);
    }
  }
  return out;
}

constexpr size_t kIdMapMinSlots = 256;
// Reserve() allocation cap: 1M slots keep a hostile header's up-front cost in
// the same ballpark as the bucket array the old unordered_map reserved.
constexpr size_t kIdMapMaxReserveSlots = size_t{1} << 20;

uint32_t HashStructMembers(const uint32_t* types, uint32_t count) {
  uint32_t h = 2166136261u ^ count;
  for (uint32_t i = 0; i < count; ++i) {
    h = (h ^ types[i]) * 16777619u;
  }
  return h;
}

}  // namespace

void Tracker::IdMap::MarkSeenSlow(uint32_t id) {
  const size_t word = id >> 6;
  size_t next_size = std::max<size_t>(seen_bits_.size(), 16);
  while (next_size <= word) {
    next_size *= 2;
  }
  if (next_size > kSeenBitsetCap / 64) {
    next_size = kSeenBitsetCap / 64;
  }
  seen_bits_.resize(next_size, 0ull);
  seen_bits_[word] |= uint64_t{1} << (id & 63u);
}

Tracker::IdInfo& Tracker::IdMap::Ensure(uint32_t id, bool* is_new) {
  if (id == 0) {
    if (!has_zero_) {
      has_zero_ = true;
      zero_info_ = IdInfo{};
      if (is_new) *is_new = true;
    } else if (is_new) {
      *is_new = false;
    }
    return zero_info_;
  }
  if (capacity_ == 0) {
    Rehash(kIdMapMinSlots);
  }
  size_t i = HashSlot(id);
  for (;;) {
    const uint32_t k = keys_[i];
    if (k == id) {
      if (is_new) *is_new = false;
      return values_[i];
    }
    if (k == 0) {
      break;
    }
    i = (i + 1) & mask_;
  }
  if ((size_ + 1) * 10 >= capacity_ * 7) {
    Rehash(capacity_ * 2);
    i = HashSlot(id);
    while (keys_[i] != 0) {
      i = (i + 1) & mask_;
    }
  }
  keys_[i] = id;
  values_[i] = IdInfo{};
  ++size_;
  if (id < kSeenBitsetCap) {
    const size_t word = id >> 6;
    if (word < seen_bits_.size()) {
      seen_bits_[word] |= uint64_t{1} << (id & 63u);
    } else {
      MarkSeenSlow(id);
    }
  }
  if (is_new) *is_new = true;
  return values_[i];
}

void Tracker::IdMap::Clear() {
  if (size_ > 0 && capacity_ > 0) {
    std::fill(keys_.get(), keys_.get() + capacity_, 0u);
  }
  if (!seen_bits_.empty()) {
    std::fill(seen_bits_.begin(), seen_bits_.end(), 0ull);
  }
  size_ = 0;
  has_zero_ = false;
}

size_t Tracker::IdMap::SlotsFor(size_t expected_ids) {
  size_t slots = kIdMapMinSlots;
  while (slots < expected_ids && slots < kIdMapMaxReserveSlots) {
    slots *= 2;
  }
  return slots;
}

void Tracker::IdMap::Reserve(size_t expected_ids) {
  const size_t slots = SlotsFor(expected_ids);
  if (slots > capacity_) {
    Rehash(slots);
  }
}

void Tracker::IdMap::DropMisfit(size_t expected_ids) {
  const size_t slots = SlotsFor(expected_ids);
  if (capacity_ < slots || capacity_ / 4 > slots) {
    keys_.reset();
    values_.reset();
    capacity_ = 0;
    mask_ = 0;
    shift_ = 32;
  }
}

void Tracker::IdMap::Rehash(size_t slot_count) {
  // Only keys_ is zero-initialized (0 => empty); values_ stays uninitialized
  // until a slot is claimed. Allocate both before committing state.
  std::unique_ptr<uint32_t[]> new_keys(new uint32_t[slot_count]());
  std::unique_ptr<IdInfo[]> new_values(new IdInfo[slot_count]);
  unsigned log2_slots = 0;
  for (size_t s = slot_count; s > 1; s >>= 1) {
    ++log2_slots;
  }
  const unsigned new_shift = log2_slots < 32 ? (32u - log2_slots) : 0u;
  const size_t new_mask = slot_count - 1;
  for (size_t from = 0; from < capacity_; ++from) {
    const uint32_t id = keys_[from];
    if (id == 0) {
      continue;
    }
    size_t i = static_cast<size_t>((id * kIdHashMul) >> new_shift);
    while (new_keys[i] != 0) {
      i = (i + 1) & new_mask;
    }
    new_keys[i] = id;
    new_values[i] = values_[from];
  }
  keys_ = std::move(new_keys);
  values_ = std::move(new_values);
  capacity_ = slot_count;
  mask_ = new_mask;
  shift_ = new_shift;
}

uint32_t RecencyList::MatchMask(uint32_t id) const {
  // Fixed-width compare over the whole storage (no early-exit branch);
  // entries past size_ are stale and masked off.
  uint32_t mask = 0;
#if ARIXV_RECENCY_SSE2
  const __m128i key = _mm_set1_epi32(static_cast<int>(id));
  const __m128i* v = reinterpret_cast<const __m128i*>(items_.data());
  const __m128i e0 = _mm_cmpeq_epi32(_mm_load_si128(v + 0), key);
  const __m128i e1 = _mm_cmpeq_epi32(_mm_load_si128(v + 1), key);
  const __m128i e2 = _mm_cmpeq_epi32(_mm_load_si128(v + 2), key);
  const __m128i e3 = _mm_cmpeq_epi32(_mm_load_si128(v + 3), key);
  const __m128i lo = _mm_packs_epi32(e0, e1);
  const __m128i hi = _mm_packs_epi32(e2, e3);
  mask = static_cast<uint32_t>(_mm_movemask_epi8(_mm_packs_epi16(lo, hi)));
#elif ARIXV_RECENCY_NEON
  const uint32_t* v = items_.data();
  if (size_ <= 4) {
    const uint32_t m = static_cast<uint32_t>(v[0] == id) |
                       (static_cast<uint32_t>(v[1] == id) << 1) |
                       (static_cast<uint32_t>(v[2] == id) << 2) |
                       (static_cast<uint32_t>(v[3] == id) << 3);
    return m & ((1u << size_) - 1u);
  }
  const uint32x4_t key = vdupq_n_u32(id);
  const uint32x4_t e0 = vceqq_u32(vld1q_u32(v + 0), key);
  const uint32x4_t e1 = vceqq_u32(vld1q_u32(v + 4), key);
  const uint8x8_t b0 = vmovn_u16(vcombine_u16(vmovn_u32(e0), vmovn_u32(e1)));
  if (size_ <= 8) {
    const uint8x8_t w8 = {1, 2, 4, 8, 16, 32, 64, 128};
    mask = static_cast<uint32_t>(vaddv_u8(vand_u8(b0, w8)));
  } else {
    const uint32x4_t e2 = vceqq_u32(vld1q_u32(v + 8), key);
    const uint32x4_t e3 = vceqq_u32(vld1q_u32(v + 12), key);
    const uint8x8_t b1 = vmovn_u16(vcombine_u16(vmovn_u32(e2), vmovn_u32(e3)));
    const uint8x16_t w16 = {1, 2, 4, 8, 16, 32, 64, 128,
                            1, 2, 4, 8, 16, 32, 64, 128};
    const uint8x16_t p0 = vandq_u8(vcombine_u8(b0, b1), w16);
    const uint8x16_t p1 = vpaddq_u8(p0, p0);
    const uint8x16_t p2 = vpaddq_u8(p1, p1);
    const uint8x16_t p3 = vpaddq_u8(p2, p2);
    mask = static_cast<uint32_t>(vgetq_lane_u8(p3, 0)) |
           (static_cast<uint32_t>(vgetq_lane_u8(p3, 1)) << 8);
  }
#else
  for (int i = 0; i < kRecencyListStorageCap; ++i) {
    mask |= static_cast<uint32_t>(items_[static_cast<size_t>(i)] == id) << i;
  }
#endif
  return mask & ((1u << size_) - 1u);
}

int RecencyList::FindSlow(uint32_t id) const {
  if (size_ <= 1) {
    return -1;
  }
  if (items_[1] == id) {
    return 1;
  }
  if (size_ == 2) {
    return -1;
  }
  const uint32_t mask = MatchMask(id);
  return mask != 0 ? Ctz32(mask) : -1;
}

void RecencyList::TouchSlow(uint32_t id) {
  if (cap_ <= 0) {
    return;
  }
  if (size_ == 0) {
    items_[0] = id;
    size_ = 1;
    return;
  }
  if (size_ == 1) {
    if (cap_ > 1) {
      items_[1] = items_[0];
      size_ = 2;
    }
    items_[0] = id;
    return;
  }
  if (items_[1] == id) {
    items_[1] = items_[0];
    items_[0] = id;
    return;
  }
  const uint32_t mask = MatchMask(id);
  if (mask != 0) {
    ShiftIn(Ctz32(mask), id);
  } else {
    InsertFront(id);
  }
}

void RecencyList::ReplaceSlow(uint32_t old_id, uint32_t id) {
  if (cap_ <= 0) {
    return;
  }
  if (size_ == 0) {
    items_[0] = id;
    size_ = 1;
    return;
  }
  if (size_ > 1 && items_[1] == old_id) {
    items_[1] = items_[0];
    items_[0] = id;
    return;
  }
  const uint32_t mask = MatchMask(old_id);
  if (mask == 0) {
    // Insert as a new entry (callers never list id itself already).
    InsertFront(id);
    return;
  }
  ShiftIn(Ctz32(mask), id);
}

void RecencyList::ShiftIn(int last, uint32_t id) {
  // Shift [0, last) up by one with a fixed-width select instead of a
  // variable-length memmove call; slots past `last` keep their value.
#if ARIXV_RECENCY_SSE2
  __m128i* v = reinterpret_cast<__m128i*>(items_.data());
  if (last < 4) {
    const __m128i v0 = _mm_load_si128(v + 0);
    const __m128i s0 = _mm_or_si128(_mm_slli_si128(v0, 4),
                                    _mm_cvtsi32_si128(static_cast<int>(id)));
    const __m128i limit = _mm_set1_epi32(last + 1);
    const __m128i take = _mm_cmpgt_epi32(limit, _mm_setr_epi32(0, 1, 2, 3));
    _mm_store_si128(v + 0, _mm_or_si128(_mm_and_si128(take, s0),
                                        _mm_andnot_si128(take, v0)));
    return;
  }
  const __m128i v0 = _mm_load_si128(v + 0);
  const __m128i v1 = _mm_load_si128(v + 1);
  const __m128i v2 = _mm_load_si128(v + 2);
  const __m128i v3 = _mm_load_si128(v + 3);
  // Whole list moved up one lane, id entering at lane 0.
  const __m128i s0 = _mm_or_si128(_mm_slli_si128(v0, 4),
                                  _mm_cvtsi32_si128(static_cast<int>(id)));
  const __m128i s1 = _mm_or_si128(_mm_slli_si128(v1, 4), _mm_srli_si128(v0, 12));
  const __m128i s2 = _mm_or_si128(_mm_slli_si128(v2, 4), _mm_srli_si128(v1, 12));
  const __m128i s3 = _mm_or_si128(_mm_slli_si128(v3, 4), _mm_srli_si128(v2, 12));
  // Lane i takes the shifted value iff i <= last.
  const __m128i limit = _mm_set1_epi32(last + 1);
  const auto blend = [&limit](__m128i shifted, __m128i orig, int base) {
    const __m128i lane = _mm_setr_epi32(base, base + 1, base + 2, base + 3);
    const __m128i take = _mm_cmpgt_epi32(limit, lane);
    return _mm_or_si128(_mm_and_si128(take, shifted),
                        _mm_andnot_si128(take, orig));
  };
  _mm_store_si128(v + 0, s0);
  _mm_store_si128(v + 1, blend(s1, v1, 4));
  _mm_store_si128(v + 2, blend(s2, v2, 8));
  _mm_store_si128(v + 3, blend(s3, v3, 12));
#elif ARIXV_RECENCY_NEON
  uint32_t* v = items_.data();
  if (last < 4) {
    const uint32x4_t v0 = vld1q_u32(v);
    const uint32x4_t s0 = vextq_u32(vdupq_n_u32(id), v0, 3);
    const uint32x4_t limit = vdupq_n_u32(static_cast<uint32_t>(last));
    const uint32x4_t lanes = {0, 1, 2, 3};
    vst1q_u32(v, vbslq_u32(vcleq_u32(lanes, limit), s0, v0));
    return;
  }
  const uint32x4_t v0 = vld1q_u32(v);
  const uint32x4_t v1 = vld1q_u32(v + 4);
  const uint32x4_t v2 = vld1q_u32(v + 8);
  const uint32x4_t v3 = vld1q_u32(v + 12);
  const uint32x4_t limit = vdupq_n_u32(static_cast<uint32_t>(last));
  const auto blend = [limit](uint32x4_t shifted, uint32x4_t orig,
                             uint32x4_t lanes) {
    return vbslq_u32(vcleq_u32(lanes, limit), shifted, orig);
  };
  const uint32x4_t s0 = vextq_u32(vdupq_n_u32(id), v0, 3);
  const uint32x4_t s1 = vextq_u32(v0, v1, 3);
  const uint32x4_t s2 = vextq_u32(v1, v2, 3);
  const uint32x4_t s3 = vextq_u32(v2, v3, 3);
  vst1q_u32(v, s0);
  vst1q_u32(v + 4, blend(s1, v1, uint32x4_t{4, 5, 6, 7}));
  vst1q_u32(v + 8, blend(s2, v2, uint32x4_t{8, 9, 10, 11}));
  vst1q_u32(v + 12, blend(s3, v3, uint32x4_t{12, 13, 14, 15}));
#else
  const std::array<uint32_t, kRecencyListStorageCap> old = items_;
  for (int i = 1; i < kRecencyListStorageCap; ++i) {
    const size_t u = static_cast<size_t>(i);
    items_[u] = i <= last ? old[u - 1] : old[u];
  }
  items_[0] = id;
#endif
}

void RecencyList::MoveToFront(int rank) {
  if (rank <= 0) {
    return;
  }
  if (rank == 1) {
    const uint32_t id = items_[1];
    items_[1] = items_[0];
    items_[0] = id;
    return;
  }
  ShiftIn(rank, items_[static_cast<size_t>(rank)]);
}

void RecencyList::InsertFront(uint32_t id) {
  if (cap_ <= 0) {
    return;
  }
  if (size_ == 0) {
    items_[0] = id;
    size_ = 1;
    return;
  }
  if (size_ < cap_) {
    ++size_;
  }
#if ARIXV_RECENCY_SSE2
  __m128i* v = reinterpret_cast<__m128i*>(items_.data());
  const __m128i v0 = _mm_load_si128(v + 0);
  const __m128i s0 = _mm_or_si128(_mm_slli_si128(v0, 4),
                                  _mm_cvtsi32_si128(static_cast<int>(id)));
  _mm_store_si128(v + 0, s0);
  if (size_ <= 4) {
    return;
  }
  const __m128i v1 = _mm_load_si128(v + 1);
  _mm_store_si128(v + 1,
                  _mm_or_si128(_mm_slli_si128(v1, 4), _mm_srli_si128(v0, 12)));
  if (size_ <= 8) {
    return;
  }
  const __m128i v2 = _mm_load_si128(v + 2);
  const __m128i v3 = _mm_load_si128(v + 3);
  _mm_store_si128(v + 2,
                  _mm_or_si128(_mm_slli_si128(v2, 4), _mm_srli_si128(v1, 12)));
  _mm_store_si128(v + 3,
                  _mm_or_si128(_mm_slli_si128(v3, 4), _mm_srli_si128(v2, 12)));
#elif ARIXV_RECENCY_NEON
  uint32_t* v = items_.data();
  const uint32x4_t v0 = vld1q_u32(v);
  vst1q_u32(v, vextq_u32(vdupq_n_u32(id), v0, 3));
  if (size_ <= 4) {
    return;
  }
  const uint32x4_t v1 = vld1q_u32(v + 4);
  vst1q_u32(v + 4, vextq_u32(v0, v1, 3));
  if (size_ <= 8) {
    return;
  }
  const uint32x4_t v2 = vld1q_u32(v + 8);
  const uint32x4_t v3 = vld1q_u32(v + 12);
  vst1q_u32(v + 8, vextq_u32(v1, v2, 3));
  vst1q_u32(v + 12, vextq_u32(v2, v3, 3));
#else
  for (int i = size_ - 1; i > 0; --i) {
    items_[static_cast<size_t>(i)] = items_[static_cast<size_t>(i - 1)];
  }
  items_[0] = id;
#endif
}

void RecencyList::ReplaceAt(int rank, uint32_t id) {
  if (rank <= 0) {
    items_[0] = id;
    return;
  }
  if (rank == 1) {
    items_[1] = items_[0];
    items_[0] = id;
    return;
  }
  ShiftIn(rank, id);
}

void RecencyList::Remove(uint32_t id) {
  const int rank = Find(id);
  if (rank >= 0) {
    const int move_count = size_ - rank - 1;
    if (move_count > 0) {
      std::memmove(&items_[rank], &items_[rank + 1],
                   static_cast<size_t>(move_count) * sizeof(uint32_t));
    }
    --size_;
  }
}

Tracker::Tracker() { Reset(); }

uint32_t Tracker::PredictNextResultIdSlow(uint32_t start) const {
  for (int step = 0; step < kResultScanCap; ++step) {
    const uint32_t candidate = start + static_cast<uint32_t>(step);
    if (candidate == 0) {
      break;
    }
    if (candidate > max_seen_id_ || ids_.Find(candidate) == nullptr) {
      return candidate;
    }
  }
  return start;
}

uint32_t Tracker::TypeWidth(uint32_t type_id) const {
  const IdInfo* info = Find(type_id);
  if (!info || info->kind != IdKind::kType) {
    return 0;
  }
  return (info->type_class == TypeClass::kInt ||
          info->type_class == TypeClass::kFloat)
             ? info->width
             : 0;
}

uint32_t Tracker::StructTypeOf(const uint32_t* member_types,
                               uint32_t count) const {
  if (count == 0 || struct_types_.empty()) {
    return 0;
  }
  if (struct_index_dirty_) {
    RebuildStructIndex();
  }
  const uint32_t h = HashStructMembers(member_types, count);
  for (int16_t idx = struct_head_[h & (kStructBuckets - 1)]; idx >= 0;
       idx = struct_next_[static_cast<size_t>(idx)]) {
    const StructTypeEntry& e = struct_types_[static_cast<size_t>(idx)];
    if (e.hash != h || e.count != count) {
      continue;
    }
    const uint32_t* stored = member_types_.data() + e.offset;
    bool match = true;
    for (uint32_t k = 0; k < count; ++k) {
      if (stored[k] != member_types[k]) {
        match = false;
        break;
      }
    }
    if (match) {
      return e.id;
    }
  }
  return 0;
}

void Tracker::RebuildStructIndex() const {
  struct_head_.fill(-1);
  for (size_t i = 0; i < struct_types_.size(); ++i) {
    StructTypeEntry& e = struct_types_[i];
    const IdInfo* info = Find(e.id);
    if (info && info->kind == IdKind::kType &&
        info->type_class == TypeClass::kStruct && info->members.count > 0) {
      e.offset = info->members.offset;
      e.count = info->members.count;
      e.hash = HashStructMembers(member_types_.data() + e.offset, e.count);
      const size_t bucket = e.hash & (kStructBuckets - 1);
      struct_next_[i] = struct_head_[bucket];
      struct_head_[bucket] = static_cast<int16_t>(i);
    } else {
      e.offset = 0;
      e.count = 0;
      e.hash = 0;
    }
  }
  struct_index_dirty_ = false;
}

uint32_t Tracker::WalkCompositeByIds(uint32_t type_id,
                                     const uint32_t* index_ids,
                                     uint32_t count) const {
  constexpr uint32_t kMaxWalkDepth = 32;
  if (type_id == 0 || count == 0 || count > kMaxWalkDepth) {
    return 0;
  }
  uint32_t cur = type_id;
  for (uint32_t i = 0; i < count; ++i) {
    const IdInfo* info = Find(cur);
    if (!info || info->kind != IdKind::kType) {
      return 0;
    }
    switch (info->type_class) {
      case TypeClass::kStruct: {
        uint32_t member_index = 0;
        if (!ConstantIntValue(index_ids[i], &member_index)) {
          return 0;
        }
        cur = StructMemberType(*info, member_index);
        break;
      }
      case TypeClass::kVector:
      case TypeClass::kMatrix:
      case TypeClass::kArray:
      case TypeClass::kRuntimeArray:
        cur = info->element_type;
        break;
      default:
        return 0;
    }
    if (cur == 0) {
      return 0;
    }
  }
  return cur;
}

uint32_t Tracker::WalkCompositeByLiterals(uint32_t type_id,
                                          const uint32_t* indices,
                                          uint32_t count) const {
  constexpr uint32_t kMaxWalkDepth = 32;
  if (type_id == 0 || count == 0 || count > kMaxWalkDepth) {
    return 0;
  }
  uint32_t cur = type_id;
  for (uint32_t i = 0; i < count; ++i) {
    const IdInfo* info = Find(cur);
    if (!info || info->kind != IdKind::kType) {
      return 0;
    }
    switch (info->type_class) {
      case TypeClass::kStruct:
        cur = StructMemberType(*info, indices[i]);
        break;
      case TypeClass::kVector:
      case TypeClass::kMatrix:
      case TypeClass::kArray:
      case TypeClass::kRuntimeArray:
        cur = info->element_type;
        break;
      default:
        return 0;
    }
    if (cur == 0) {
      return 0;
    }
  }
  return cur;
}

Tracker::IdUse Tracker::OnIdUse(uint32_t id, bool touch_recent_ids,
                                uint32_t known_list, int known_typed_rank,
                                int known_recent_rank) {
  bool is_new = false;
  IdInfo& info = Ensure(id, &is_new);
  if ((info.flags & kFlagDefined) == 0) {
    info.flags |= kFlagForwardRef;
    if (is_new) {
      forward_refs_.InsertFront(id);
    } else {
      forward_refs_.Touch(id);
    }
  }
  if (touch_recent_ids) {
    if (is_new || known_recent_rank == -1) {
      recent_ids_.InsertFront(id);
    } else if (known_recent_rank >= 0) {
      recent_ids_.MoveToFront(known_recent_rank);
    } else {
      recent_ids_.Touch(id);
    }
  }
  if (info.kind == IdKind::kType) {
    if (known_list == kRecentTypesList && known_typed_rank >= 0) {
      recent_types_.MoveToFront(known_typed_rank);
    } else if (known_list == kRecentTypesList && known_typed_rank == -1) {
      recent_types_.InsertFront(id);
    } else {
      recent_types_.Touch(id);
    }
  } else if (info.type_list != 0) {
    assert(info.type_list != kRecentTypesList);
    RecencyList& tl = typed_lists_[info.type_list - 1];
    if (info.type_list == known_list && known_typed_rank >= 0) {
      tl.MoveToFront(known_typed_rank);
    } else if (info.type_list == known_list && known_typed_rank == -1) {
      tl.InsertFront(id);
    } else {
      tl.Touch(id);
    }
  }
  return IdUse{info.result_type, info.type_list};
}

// Only looks the type up (never inserts it), so callers' IdInfo references
// stay valid; a type the tracker has never seen (hostile input) gets no list.
uint32_t Tracker::ValuesListFor(uint32_t type) {
  if (type == last_rtype_id_ && last_rtype_values_list_ != 0) {
    return last_rtype_values_list_;
  }
  IdInfo* type_info = ids_.FindMutable(type);
  if (type_info == nullptr) {
    return 0;
  }
  if (type_info->values_list == 0) {
    typed_lists_.emplace_back(kRankListCapIds);
    type_info->values_list = static_cast<uint32_t>(typed_lists_.size());
  }
  last_rtype_id_ = type;
  last_rtype_values_list_ = type_info->values_list;
  return type_info->values_list;
}

uint32_t Tracker::KindListFor(IdKind kind) {
  uint32_t& list = kind_lists_[static_cast<size_t>(kind)];
  if (list == 0) {
    typed_lists_.emplace_back(kRankListCapIds);
    list = static_cast<uint32_t>(typed_lists_.size());
  }
  return list;
}

// Result types are coded from recent_types(), so touching recent_ids() here
// only pushed the values that ID operands reference further down the list
// (removing it: −0.52% corpus size alone, −1.04% with OnResultId below).
void Tracker::OnResultTypeUse(uint32_t id, int known_type_rank) {
  bool is_new = false;
  IdInfo& info = Ensure(id, &is_new);
  if ((info.flags & kFlagDefined) == 0) {
    info.flags |= kFlagForwardRef;
    if (is_new) {
      forward_refs_.InsertFront(id);
    } else {
      forward_refs_.Touch(id);
    }
  }
  if (info.kind == IdKind::kType) {
    if (known_type_rank >= 0) {
      recent_types_.MoveToFront(known_type_rank);
    } else if (known_type_rank == -1) {
      recent_types_.InsertFront(id);
    } else {
      recent_types_.Touch(id);
    }
  }
  if (info.values_list != 0) {
    last_rtype_id_ = id;
    last_rtype_values_list_ = info.values_list;
  }
}

// No recency touch: OnInstructionEnd moves the result to the front once the
// instruction is complete, and an instruction's own later operands do not
// reference its result, so touching it here only shifted their ranks.
// No map insert either: OnInstructionEnd inserts the result, and until then a
// default entry and a missing one read the same to every consumer (Find ->
// TypeWidth 0 / no ext set; OnIdUse and Ensure create the default). Only
// max_seen_id_ must see the ID now.
void Tracker::OnResultId(uint32_t id, int known_run_rank) {
  if (id > max_seen_id_) {
    max_seen_id_ = id;
  }
  if (known_run_rank >= 0) {
    result_runs_.ReplaceAt(known_run_rank, id);
  } else if (known_run_rank == -1) {
    result_runs_.InsertFront(id);
  } else {
    result_runs_.Replace(id - 1, id);
  }
}

uint32_t Tracker::OnInstructionEnd(const uint32_t* words, uint32_t count,
                                   uint16_t inst_index,
                                   uint32_t first_id_operand) {
  const InstructionDesc* desc = cur_desc_;
  const uint32_t opcode = cur_opcode_;
  const uint16_t flags = desc ? desc->flags : 0u;
  uint32_t defined_res_list = kUnresolvedList;

  if (desc) {
    section_ = std::max(section_, SectionOfOpcode(opcode, desc));

    const bool grammar_consistent = desc->fixed_word_count
                                        ? count == desc->min_word_count
                                        : count >= desc->min_word_count;

    // No operand re-walk: per-operand ID bookkeeping already happened via
    // OnIdUse/OnResultId while the instruction was coded, and everything the
    // semantic update below needs sits at a fixed word index — the result
    // type at word 1 with the result ID directly after it, and the
    // width/component/import-name operand at desc->aux_word (both invariants
    // guaranteed by the table generator, which also guarantees
    // aux_word < min_word_count <= count here).
    const uint32_t result_id = grammar_consistent && desc->has_result
                                   ? words[desc->has_result_type ? 2 : 1]
                                   : 0;
    if (result_id != 0) {
      bool is_new = false;
      IdInfo& info = Ensure(result_id, &is_new);
      if (!is_new) {
        if ((info.flags & kFlagTrackedStruct) != 0) {
          struct_index_dirty_ = true;
        }
        if ((info.flags & kFlagForwardRef) != 0) {
          info.flags &= static_cast<uint8_t>(~kFlagForwardRef);
          forward_refs_.Remove(result_id);
        }
      }
      info.flags |= kFlagDefined;
      info.result_type = desc->has_result_type ? words[1] : 0;
      info.type_class = TypeClass::kOther;
      info.aux_flag = 0;
      info.width = 0;
      info.members = {0, 0};
      info.element_type = 0;
      uint32_t list = 0;
      constexpr uint16_t kResultKindFlags =
          static_cast<uint16_t>(kInstDeclaresType) |
          static_cast<uint16_t>(kInstVariable) |
          static_cast<uint16_t>(kInstFunction) |
          static_cast<uint16_t>(kInstLabel) |
          static_cast<uint16_t>(kInstExtInstImport);
      if ((flags & kResultKindFlags) == 0 && desc->result_bucket != 1) {
        info.kind = IdKind::kValue;
      } else if ((flags & static_cast<uint16_t>(kInstDeclaresType)) != 0) {
        info.kind = IdKind::kType;
        info.element_type = first_id_operand;
        info.type_class = ToTrackerTypeClass(desc->type_class);
        if ((flags & static_cast<uint16_t>(kInstTypeWidth)) != 0) {
          info.width = words[desc->aux_word];
          const int wb = ScalarWidthBucket(info.width);
          if (info.type_class == TypeClass::kInt && count >= 4) {
            const uint8_t is_signed = words[3] != 0 ? 1u : 0u;
            info.aux_flag = is_signed;
            if (wb >= 0) {
              scalar_types_[is_signed][wb] = result_id;
            }
          } else if (info.type_class == TypeClass::kFloat && wb >= 0) {
            scalar_types_[2][wb] = result_id;
          }
        } else if (info.type_class == TypeClass::kBool) {
          bool_type_id_ = result_id;
        } else if (info.type_class == TypeClass::kPointer && count >= 4) {
          info.width = words[2];
          ptr_types_.Record(words[2], words[3], result_id);
        } else if (info.type_class == TypeClass::kVector && count >= 4) {
          info.width = words[3];
          vec_types_.Record(words[2], words[3], result_id);
        } else if (info.type_class == TypeClass::kMatrix && count >= 4) {
          info.width = words[3];
          mat_types_.Record(words[2], words[3], result_id);
        } else if (info.type_class == TypeClass::kArray && count >= 4) {
          uint32_t len = 0;
          if (ConstantIntValue(words[3], &len)) {
            info.width = len;
            arr_types_.Record(words[2], len, result_id);
          }
        } else if (info.type_class == TypeClass::kSampledImage && count >= 3) {
          IdInfo* img = ids_.FindMutable(words[2]);
          if (img && img->kind == IdKind::kType &&
              img->type_class == TypeClass::kImage) {
            img->width = result_id;
          }
        } else if (info.type_class == TypeClass::kStruct) {
          const uint32_t num_members = count > 2 ? count - 2 : 0;
          const size_t avail = member_types_.size() < kMaxMemberTypes
                                   ? kMaxMemberTypes - member_types_.size()
                                   : 0;
          const uint32_t take =
              static_cast<uint32_t>(std::min<size_t>(num_members, avail));
          info.members.offset = static_cast<uint32_t>(member_types_.size());
          info.members.count = take;
          if (take > 0) {
            member_types_.insert(member_types_.end(), words + 2,
                                 words + 2 + take);
          }
          if (take == num_members && num_members > 0 &&
              struct_types_.size() < kMaxDerivedTypeEntries) {
            const size_t idx = struct_types_.size();
            if (idx == 0 && !struct_index_dirty_) {
              struct_head_.fill(-1);
            }
            const uint32_t h =
                struct_index_dirty_ ? 0u : HashStructMembers(words + 2, take);
            struct_types_.push_back({result_id, h, info.members.offset, take});
            info.flags |= kFlagTrackedStruct;
            if (!struct_index_dirty_) {
              const size_t bucket = h & (kStructBuckets - 1);
              struct_next_[idx] = struct_head_[bucket];
              struct_head_[bucket] = static_cast<int16_t>(idx);
            }
          }
        } else if (info.type_class == TypeClass::kFunction) {
          const uint32_t num_params = count > 3 ? count - 3 : 0;
          const size_t avail = member_types_.size() < kMaxMemberTypes
                                   ? kMaxMemberTypes - member_types_.size()
                                   : 0;
          const uint32_t take =
              static_cast<uint32_t>(std::min<size_t>(num_params, avail));
          info.members.offset = static_cast<uint32_t>(member_types_.size());
          info.members.count = take;
          if (take > 0) {
            member_types_.insert(member_types_.end(), words + 3,
                                 words + 3 + take);
          }
        }
        if (is_new) {
          recent_types_.InsertFront(result_id);
        } else {
          recent_types_.Touch(result_id);
        }
        list = kRecentTypesList;
      } else if (desc->result_bucket == 1) {
        info.kind = IdKind::kConstant;
        if ((flags & static_cast<uint16_t>(kInstConstantNumber)) != 0 &&
            (count == 4 || (count == 5 && words[4] == 0))) {
          const IdInfo* rtype = Find(words[1]);
          if (rtype && rtype->kind == IdKind::kType &&
              rtype->type_class == TypeClass::kInt) {
            info.aux_flag = 1;
            info.width = words[3];
          }
        } else if (opcode == 46 && count == 3) {
          const IdInfo* rtype = Find(words[1]);
          if (rtype && rtype->kind == IdKind::kType &&
              rtype->type_class == TypeClass::kInt) {
            info.aux_flag = 1;
            info.width = 0;
          }
        }
      } else if ((flags & static_cast<uint16_t>(kInstVariable)) != 0) {
        info.kind = IdKind::kVariable;
        list = KindListFor(IdKind::kVariable);
      } else if ((flags & static_cast<uint16_t>(kInstFunction)) != 0) {
        info.kind = IdKind::kFunction;
        list = KindListFor(IdKind::kFunction);
      } else if ((flags & static_cast<uint16_t>(kInstLabel)) != 0) {
        info.kind = IdKind::kLabel;
      } else {
        info.kind = IdKind::kExtInstSet;
        info.ext_set = FindExtInstSet(
            ReadString(words, desc->aux_word, count - desc->aux_word));
        list = KindListFor(IdKind::kExtInstSet);
      }
      if (is_new) {
        recent_ids_.InsertFront(result_id);
      } else {
        recent_ids_.Touch(result_id);
      }
      if (list == 0 && info.result_type != 0) {
        list = ValuesListFor(info.result_type);
      }
      info.type_list = list;
      defined_res_list = list;
      if (list != 0 && list != kRecentTypesList) {
        if (is_new) {
          typed_lists_[list - 1].InsertFront(result_id);
        } else {
          typed_lists_[list - 1].Touch(result_id);
        }
      }
    }
  }

  constexpr uint16_t kBlockStateFlags =
      static_cast<uint16_t>(kInstFunction) |
      static_cast<uint16_t>(kInstFunctionEnd) |
      static_cast<uint16_t>(kInstLabel) |
      static_cast<uint16_t>(kInstTerminator);
  if ((flags & kBlockStateFlags) != 0) {
    if ((flags & static_cast<uint16_t>(kInstFunction)) != 0) {
      in_function_ = true;
      in_block_ = false;
      current_fn_type_ = count >= 5 ? words[4] : 0;
      current_fn_param_index_ = 0;
    } else if ((flags & static_cast<uint16_t>(kInstFunctionEnd)) != 0) {
      in_function_ = false;
      in_block_ = false;
      current_fn_type_ = 0;
      current_fn_param_index_ = 0;
    } else if ((flags & static_cast<uint16_t>(kInstLabel)) != 0) {
      in_block_ = true;
      current_fn_type_ = 0;
      current_fn_param_index_ = 0;
    } else {
      in_block_ = false;
    }
  } else if (current_fn_type_ != 0 && opcode == 55) {
    ++current_fn_param_index_;
  }

  prev_opcode_ = static_cast<uint16_t>(opcode);
  prev_inst_index_ = inst_index;
  prev_opcode_class_ = desc ? desc->instruction_class : 0xFFu;
  ++instruction_index_;
  return defined_res_list;
}

void Tracker::Reset() {
  section_ = Section::kCapabilities;
  prev_opcode_ = 0xFFFF;
  prev_inst_index_ = 0xFFFF;
  prev_opcode_class_ = 0xFF;
  in_function_ = false;
  in_block_ = false;
  max_seen_id_ = 0;
  instruction_index_ = 0;
  ids_.Clear();
  recent_ids_.Clear();
  recent_types_.Clear();
  forward_refs_.Clear();
  result_runs_.Clear();
  typed_lists_.clear();
  kind_lists_.fill(0);
  bool_type_id_ = 0;
  std::memset(scalar_types_, 0, sizeof(scalar_types_));
  current_fn_type_ = 0;
  current_fn_param_index_ = 0;
  member_types_.clear();
  struct_types_.clear();
  struct_index_dirty_ = false;
  ptr_types_.Clear();
  vec_types_.Clear();
  mat_types_.Clear();
  arr_types_.Clear();
  last_rtype_id_ = 0;
  last_rtype_values_list_ = 0;
  cur_desc_ = nullptr;
  cur_opcode_ = 0;
}

void Tracker::Reserve(size_t word_count) {
  // word_count is derived from the untrusted header size; clamp so a hostile
  // container cannot force a giant allocation before any payload is decoded.
  // Real modules define roughly one ID per 4-6 words, so word_count / 4
  // rarely needs a doubling rehash; the full word count overprovisioned the
  // 24-byte slots ~4x (corpus-measured: page faults per decode 1.55 -> 0.32
  // in 64-file batch processes; / 2 was neutral and / 8 rehashed too often).
  ids_.Reserve(std::min<size_t>(word_count, kMaxReserveWords) / 4);
}

void Tracker::ResetFor(size_t word_count) {
  ids_.DropMisfit(std::min<size_t>(word_count, kMaxReserveWords) / 4);
  Reset();
  Reserve(word_count);
}

Tracker::IdInfo& Tracker::Ensure(uint32_t id, bool* is_new) {
  if (id > max_seen_id_) {
    max_seen_id_ = id;
  }
  return ids_.Ensure(id, is_new);
}

Section SectionOfOpcode(uint32_t /*opcode*/, const InstructionDesc* desc) {
  if (!desc) {
    return Section::kCapabilities;
  }
  return static_cast<Section>(desc->section);
}

uint32_t SpanForField(const OperandCursor::Field& field,
                      const InstructionDesc* desc,
                      uint32_t current_result_type, const Tracker& tracker,
                      const uint32_t* words, uint32_t word_index,
                      uint32_t remaining) {
  if (field.type != OperandCursor::FieldType::kOperand) {
    return 1;
  }
  switch (field.category) {
    case OperandCategory::kLiteralString:
      return StringSpanWords(words, word_index, remaining);
    case OperandCategory::kLiteralContextDependentNumber:
      if (HasInstructionFlag(desc, kInstConstantNumber)) {
        const uint32_t width = tracker.TypeWidth(current_result_type);
        if (width == 0) {
          return remaining;
        }
        return width > 32 ? 2u : 1u;
      }
      return 1;
    default:
      return 1;
  }
}

}  // namespace v1
}  // namespace arixv
