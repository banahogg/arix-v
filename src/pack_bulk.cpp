// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// ARXP v2 bulk block decoder and the normative ID scan
// (docs/format-arxp.md §6). Every loop is bounded by the declared output
// size: spans, runs, overrides and patches each advance a cursor that is
// checked against it, so hostile command streams fail fast.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <string_view>
#include <utility>
#include <vector>

#include "arixv/arixv.h"
#include "grammar_tables.h"
#include "operand_cursor.h"
#include "pack_bulk.h"
#include "pack_features.h"
#include "platform.h"
#include "range_coder.h"

namespace arixv {
inline namespace v1 {
namespace pack {
namespace bulk {
namespace {

bool IsIdCategory(OperandCategory c) {
  return c == OperandCategory::kIdResult ||
         c == OperandCategory::kIdResultType ||
         c == OperandCategory::kIdRef || c == OperandCategory::kIdScope ||
         c == OperandCategory::kIdMemorySemantics;
}

// Fixed-word-count core instructions: their ID operands are positional, so
// a mask gives the same positions as the operand walk (pack_test checks
// this on every corpus module it sees).
struct FastOps {
  static constexpr uint32_t kMaxOp = 512;
  uint8_t wc[kMaxOp] = {};
  uint32_t mask[kMaxOp] = {};
  FastOps() {
    const uint16_t n = NumCoreInstructions();
    for (uint16_t i = 0; i < n; ++i) {
      const InstructionDesc& d = GetCoreInstruction(i);
      if (d.opcode < kMaxOp && d.fixed_word_count && d.min_word_count >= 1 &&
          d.min_word_count <= 33) {
        const OperandSlotDesc* slots = GetOperandSlots(d);
        uint32_t m = 0;
        for (uint8_t s = 0; s < d.num_operands; ++s) {
          if (IsIdCategory(GetOperandKind(slots[s].kind).category)) {
            m |= 1u << s;
          }
        }
        wc[d.opcode] = static_cast<uint8_t>(d.min_word_count);
        mask[d.opcode] = m;
      }
    }
  }
};

const FastOps& Fast() {
  static const FastOps t;
  return t;
}

bool WordHasNul(uint32_t w) {
  return ((w - 0x01010101u) & ~w & 0x80808080u) != 0;
}

}  // namespace

// Walks the instructions in body words [pos, end) (word 0 of `body` is body
// word 0), appending ID positions and raising *max_id. A word count of 0 or
// an instruction that runs past `end` fails when `strict`, else ends the
// walk. Each walk starts with no OpExtInstImport sets known.
bool WalkIds(const uint8_t* body, uint32_t pos, uint32_t end, bool strict,
             bool use_fast, std::vector<uint32_t>* ids, uint32_t* max_id_io,
             std::vector<Frame>* frames) {
  auto word = [&](uint32_t i) { return LoadWord(body + 4 * size_t{i}); };
  const FastOps& fast = Fast();
  uint32_t max_id = *max_id_io;
  std::array<std::pair<uint32_t, const ExtInstSetDesc*>, 16> sets{};
  size_t nsets = 0;
  OperandCursor cursor;
  auto add = [&](uint32_t p, uint32_t v) {
    if (v < kMaxMapId) {
      ids->push_back(p);
      if (v > max_id) max_id = v;
    }
  };
  bool ok = true;
  while (pos < end) {
    const uint32_t w0 = word(pos);
    const uint32_t op = w0 & 0xffffu;
    const uint32_t wc = w0 >> 16;
    if (wc == 0 || wc > end - pos) {
      ok = !strict;
      break;
    }
    if (frames) frames->push_back({pos, wc});
    if (use_fast && op < FastOps::kMaxOp && fast.wc[op] == wc) {
      for (uint32_t m = fast.mask[op]; m; m &= m - 1) {
        const uint32_t p = pos + 1 + static_cast<uint32_t>(Ctz32(m));
        add(p, word(p));
      }
      pos += wc;
      continue;
    }
    if (op == 11 && wc >= 3) {  // OpExtInstImport
      const uint32_t id = word(pos + 1);
      add(pos + 1, id);
      if (nsets < sets.size()) {
        const char* s =
            reinterpret_cast<const char*>(body + 4 * size_t{pos + 2});
        const size_t cap = size_t{wc - 2} * 4;
        size_t len = 0;
        while (len < cap && s[len] != '\0') ++len;
        const ExtInstSetDesc* set = FindExtInstSet(std::string_view(s, len));
        if (set) sets[nsets++] = {id, set};
      }
      pos += wc;
      continue;
    }
    const InstructionDesc* desc = FindInstruction(op);
    if (desc && wc >= desc->min_word_count) {
      cursor.Begin(desc, wc, false);
      const uint32_t operand_words = wc - 1;
      uint32_t consumed = 0;
      while (consumed < operand_words) {
        const OperandCursor::Field f = cursor.Next();
        if (f.type != OperandCursor::FieldType::kOperand) break;
        const uint32_t p = pos + 1 + consumed;
        const uint32_t v = word(p);
        uint32_t span = 1;
        if (IsIdCategory(f.category)) {
          add(p, v);
          if (op == 12 && f.slot == 2) {  // OpExtInst set operand
            const ExtInstSetDesc* found = nullptr;
            for (size_t k = 0; k < nsets; ++k) {
              if (sets[k].first == v) {
                found = sets[k].second;
                break;
              }
            }
            cursor.SetExtInstSet(found);
          }
        } else if (f.category == OperandCategory::kLiteralString) {
          const uint32_t rem = operand_words - consumed;
          span = 0;
          while (span < rem) {
            if (WordHasNul(word(p + span++))) break;
          }
        } else if (f.category ==
                   OperandCategory::kLiteralContextDependentNumber) {
          break;
        }
        cursor.Consume(f, span, v);
        consumed += span;
      }
    }
    pos += wc;
  }
  *max_id_io = max_id;
  return ok;
}

bool ScanIdsImpl(const uint8_t* bytes, size_t size, std::vector<uint32_t>* ids,
                 uint32_t* max_id, std::vector<Frame>* frames, bool use_fast) {
  ids->clear();
  if (frames) frames->clear();
  *max_id = 0;
  if (size < 20 || size % 4 != 0 || size / 4 > UINT32_MAX ||
      LoadWord(bytes) != kSpirvMagic) {
    return false;
  }
  return WalkIds(bytes + 20, 0, static_cast<uint32_t>(size / 4 - 5), true,
                 use_fast, ids, max_id, frames);
}

bool ScanIds(const uint8_t* bytes, size_t size, std::vector<uint32_t>* ids,
             uint32_t* max_id, std::vector<Frame>* frames) {
  return ScanIdsImpl(bytes, size, ids, max_id, frames, true);
}

void ScanRange(const uint8_t* body, uint32_t begin, uint32_t len,
               std::vector<uint32_t>* ids, uint32_t* max_id) {
  (void)WalkIds(body, begin, begin + len, false, true, ids, max_id, nullptr);
}

// ---- Reference checks (§6.2) ----------------------------------------------
namespace check {
namespace {

bool Overlaps(const void* a, size_t an, const void* b, size_t bn) {
  const uintptr_t x = reinterpret_cast<uintptr_t>(a);
  const uintptr_t y = reinterpret_cast<uintptr_t>(b);
  return an != 0 && bn != 0 && x < y + bn && y < x + an;
}

// Strictly ascending positions below `limit`.
bool AscendingBelow(const uint32_t* ids, size_t n, uint32_t limit) {
  for (size_t i = 0; i < n; ++i) {
    if (ids[i] >= limit || (i != 0 && ids[i] <= ids[i - 1])) return false;
  }
  return true;
}

}  // namespace

Result VerifyDerived(const uint8_t* body, uint32_t body_words,
                     const Span* spans, size_t nspans, const Base* bases,
                     uint32_t nbases, const uint32_t* ids, uint32_t nids,
                     uint32_t max_id) {
  for (uint32_t b = 0; b < nbases; ++b) {
    const Base& bs = bases[b];
    if (Overlaps(bs.ids, 4 * size_t{bs.nids}, body, 4 * size_t{body_words}) ||
        !AscendingBelow(bs.ids, bs.nids, bs.body_words)) {
      return Result::kSkipped;
    }
  }
  std::vector<uint32_t> ref;
  uint32_t ref_max = 0;
  uint64_t at = 0;
  for (size_t s = 0; s < nspans; ++s) {
    const Span& sp = spans[s];
    if (at + sp.len > body_words) return Result::kMismatch;
    const uint32_t a = static_cast<uint32_t>(at);
    if (sp.slot == kLiteral) {
      // The operand walk alone: independent of the decoder's fast path.
      (void)WalkIds(body, a, a + sp.len, false, false, &ref, &ref_max,
                    nullptr);
    } else {
      if (sp.slot >= nbases) return Result::kMismatch;
      const Base& bs = bases[sp.slot];
      const uint64_t end = uint64_t{sp.src} + sp.len;
      if (end > bs.body_words) return Result::kMismatch;
      const uint32_t* p = std::lower_bound(bs.ids, bs.ids + bs.nids, sp.src);
      for (; p != bs.ids + bs.nids && *p < end; ++p) {
        const uint32_t q = a + (*p - sp.src);
        const uint32_t v = LoadWord(body + 4 * size_t{q});
        if (v < kMaxMapId) {
          ref.push_back(q);
          if (v > ref_max) ref_max = v;
        }
      }
    }
    at += sp.len;
  }
  if (at != body_words || !AscendingBelow(ref.data(), ref.size(), body_words) ||
      ref.size() != nids || ref_max != max_id ||
      !std::equal(ref.begin(), ref.end(), ids)) {
    return Result::kMismatch;
  }
  return Result::kOk;
}

Result VerifyScanned(const uint8_t* bytes, uint64_t size, bool indexed,
                     const uint32_t* ids, uint32_t nids, uint32_t max_id) {
  std::vector<uint32_t> ref;
  uint32_t ref_max = 0;
  const bool ok = static_cast<uint64_t>(static_cast<size_t>(size)) == size &&
                  ScanIdsImpl(bytes, static_cast<size_t>(size), &ref,
                              &ref_max, nullptr, false);
  if (ok != indexed) return Result::kMismatch;
  if (ok && (ref.size() != nids || ref_max != max_id ||
             !std::equal(ref.begin(), ref.end(), ids))) {
    return Result::kMismatch;
  }
  return Result::kOk;
}

void Fail(const char* what, const char* file, int line) {
  std::fprintf(stderr, "ARXP check failed: %s (%s:%d)\n", what, file, line);
  std::fflush(stderr);
  std::abort();
}

}  // namespace check

void EnsureScanned(Member* m, OwnScan* storage) {
  if (m->scanned) return;
  m->scanned = true;
  uint32_t max_id = 0;
  m->indexed = ScanIds(m->bytes, static_cast<size_t>(m->size), &storage->ids,
                       &max_id);
  m->ids = storage->ids.data();
  m->nids = static_cast<uint32_t>(storage->ids.size());
  m->max_id = max_id;
#if ARIXV_PACK_CHECKS_ON
  // Duplicates included: their positions are the scan of their bytes, never
  // their source's positions.
  ARIXV_PACK_REQUIRE(
      check::VerifyScanned(m->bytes, m->size, m->indexed, m->ids, m->nids,
                           m->max_id) == check::Result::kOk,
      "cached ID positions or max_id of a non-delta member differ from the "
      "scan of its bytes (format-arxp.md 6.2)");
#endif
}

void PublishStage1(Member* m, OwnScan* storage) {
#if ARIXV_PACK_CHECKS_ON
  // A delta member publishes the positions it was decoded with (checked
  // against its coding history then), not a rescan. A stage-1 block has no
  // shared bases, so they are well formed whatever the outputs hold.
  const bool delta = m->kind == features::kDelta;
  const Member derived = *m;
  if (delta) {
    ARIXV_PACK_REQUIRE(
        m->scanned && m->indexed && m->size >= 20 &&
            m->ids == storage->ids.data() &&
            m->nids == storage->ids.size() && m->max_id < kMaxMapId &&
            check::AscendingBelow(m->ids, m->nids,
                                  static_cast<uint32_t>(m->size / 4 - 5)),
        "a stage-1 delta member has no well-formed derived ID positions "
        "(format-arxp.md 6.2)");
  }
#endif
  EnsureScanned(m, storage);
#if ARIXV_PACK_CHECKS_ON
  ARIXV_PACK_REQUIRE(
      m->scanned && m->ids == storage->ids.data() &&
          m->nids == storage->ids.size() &&
          (!delta || (m->indexed && m->ids == derived.ids &&
                      m->nids == derived.nids &&
                      m->max_id == derived.max_id)),
      "a stage-1 member does not publish its own cached ID positions, or a "
      "delta member not its derived ones (format-arxp.md 6.2)");
#endif
}

namespace {

constexpr arixv_status kBad = ARIXV_STATUS_BAD_CONTAINER;
namespace ft = features;

#if ARIXV_PACK_FEATURES_ON
// Per slot: whether the base is shared, and its full scan if that differs
// from its ID positions.
struct FeatureSlot {
  bool shared = false;
  bool differs = false;
  std::vector<uint32_t> scan;
};

// A base's kind and whether its ID positions differ from a full scan.
void NoteBase(const Member& m, bool shared, FeatureSlot* fs) {
  ft::Hit((shared ? ft::kBaseShared : ft::kBaseInBlock) + m.kind);
  fs->shared = shared;
  uint32_t max_id = 0;
  const bool ok =
      ScanIds(m.bytes, static_cast<size_t>(m.size), &fs->scan, &max_id);
  fs->differs = !ok || fs->scan.size() != m.nids ||
                !std::equal(fs->scan.begin(), fs->scan.end(), m.ids);
  if (fs->differs) {
    ft::Hit(shared ? ft::kBaseNotScanShared : ft::kBaseNotScanInBlock);
  }
}

// A remapped copy of base words [src, src + len), whose ID positions in
// that range are ids[ib, ie): does a word where they and the full scan
// disagree get a different value from the remap?
void NoteCopy(const FeatureSlot& fs, const Member& base, const uint32_t* map,
              uint32_t map_size, uint32_t src, uint32_t len, uint32_t ib,
              uint32_t ie) {
  if (!fs.differs || !map) return;
  auto it = std::lower_bound(fs.scan.begin(), fs.scan.end(), src);
  const auto end = std::lower_bound(it, fs.scan.end(), src + len);
  std::vector<uint32_t> only;  // in exactly one of the two lists
  std::set_symmetric_difference(base.ids + ib, base.ids + ie, it, end,
                                std::back_inserter(only));
  for (uint32_t pos : only) {
    const uint32_t v = LoadWord(base.bytes + 20 + 4 * size_t{pos});
    if (v >= map_size || map[v] != v) {
      ft::Hit(fs.shared ? ft::kPositionsDecideShared
                        : ft::kPositionsDecideInBlock);
      return;
    }
  }
}
#endif

struct Slot {
  const Member* base = nullptr;
  uint32_t body_words = 0;   // base body words
  uint32_t map_size = 0;     // remap table entries (0: no remap)
  uint32_t expected = 0;     // next expected source word
  uint32_t pdelta = 0;       // last patch delta
  uint32_t id_cursor = 0;    // index into base->ids
};

struct Undo {
  uint32_t slot, start, count;
};

// Decoder state reused across a block's members.
struct Scratch {
  std::vector<std::vector<uint32_t>> maps;  // per slot, identity outside undo
  std::vector<Undo> undo;
  Slot slots[kMaxBases];

  uint32_t* Map(uint32_t slot, uint32_t n) {
    if (maps.size() <= slot) maps.resize(slot + 1);
    std::vector<uint32_t>& m = maps[slot];
    if (m.size() < n) {
      const size_t old = m.size();
      m.resize(n);
      for (size_t i = old; i < n; ++i) m[i] = static_cast<uint32_t>(i);
    }
    return m.data();
  }
  void Restore() {
    for (const Undo& u : undo) {
      uint32_t* m = maps[u.slot].data();
      for (uint32_t x = u.start; x < u.start + u.count; ++x) m[x] = x;
    }
    undo.clear();
  }
};

// Reads one remap table into slot `s` (its map starts as the identity).
bool ReadRemap(RangeDecoder& rc, Models& md, Scratch& sc, uint32_t s,
               uint32_t map_size) {
  uint32_t* map = sc.Map(s, map_size);
  const uint32_t nruns = DecU32(rc, md.num_runs);
  if (nruns) ft::Hit(ft::kRemapRuns);
  uint64_t prev_end = 0;
  int32_t prev_d = 0;
  for (uint32_t r = 0; r < nruns; ++r) {
    const uint64_t start = prev_end + DecU32(rc, md.run_skip);
    const uint32_t count = DecGamma(rc, md.run_count);
    const int32_t d = static_cast<int32_t>(
        static_cast<uint32_t>(prev_d) +
        static_cast<uint32_t>(UnZigZag(DecFull(rc, md.run_ddelta))));
    if (start + count > map_size) return false;
    const uint32_t s0 = static_cast<uint32_t>(start);
    sc.undo.push_back({s, s0, count});
    for (uint32_t x = s0; x < s0 + count; ++x) {
      map[x] = x + static_cast<uint32_t>(d);
    }
    prev_end = start + count;
    prev_d = d;
  }
  const uint32_t nov = DecU32(rc, md.num_overrides);
  if (nov) ft::Hit(ft::kRemapOverrides);
  uint64_t prev = 0;
  int32_t prev_od = 0;
  for (uint32_t o = 0; o < nov; ++o) {
    const uint64_t skip = DecU32(rc, md.ov_skip);
    const uint64_t id = o == 0 ? skip : prev + skip + 1;
    const int32_t d = static_cast<int32_t>(
        static_cast<uint32_t>(prev_od) +
        static_cast<uint32_t>(UnZigZag(DecFull(rc, md.ov_delta))));
    if (id >= map_size) return false;
    const uint32_t i = static_cast<uint32_t>(id);
    sc.undo.push_back({s, i, 1});
    map[i] = i + static_cast<uint32_t>(d);
    prev = id;
    prev_od = d;
  }
  return true;
}

// Copies `len` base body words from `src` to dst (body word offsets) and
// remaps the base's ID positions in that range through `map` (if any).
// [*ib, *ie) is that range of base->ids, for inheritance.
ARIXV_FORCE_INLINE bool CopySpan(uint8_t* dst_body, uint32_t len, Slot& sl,
                                 uint32_t src, const uint32_t* map,
                                 uint32_t* ib, uint32_t* ie) {
  const uint8_t* sb = sl.base->bytes + 20;
  std::memcpy(dst_body, sb + 4 * size_t{src}, 4 * size_t{len});
  const uint32_t* ip = sl.base->ids;
  const uint32_t n = sl.base->nids;
  uint32_t i = sl.id_cursor;
  if (i >= n || ip[i] > src) {
    i = static_cast<uint32_t>(std::lower_bound(ip, ip + n, src) - ip);
  } else {
    while (i < n && ip[i] < src) ++i;
  }
  *ib = i;
  if (map) {
    const uint32_t map_size = sl.map_size;
    for (; i < n; ++i) {
      const uint32_t rel = ip[i] - src;
      if (rel >= len) break;
      const uint32_t v = LoadWord(sb + 4 * size_t{ip[i]});
      if (v >= map_size) return false;  // only from a corrupt shared scan
      StoreWord(dst_body + 4 * size_t{rel}, map[v]);
    }
  } else {
    while (i < n && ip[i] - src < len) ++i;
  }
  *ie = i;
  sl.id_cursor = i;
  return true;
}

class BlockDecoder {
 public:
  BlockDecoder(const uint8_t* payload, size_t n, const uint64_t* sizes,
               uint8_t* const* outs, uint32_t count, const Member* shared,
               size_t ns, std::vector<Member>* own,
               std::vector<OwnScan>* scans)
      : payload_(payload),
        n_(n),
        sizes_(sizes),
        outs_(outs),
        count_(count),
        shared_(shared),
        ns_(ns),
        own_(*own),
        scans_(*scans) {}

  arixv_status Run();

 private:
  // Member at global index g < ns + decoded own members.
  Member* At(uint64_t g) {
    return g < ns_ ? const_cast<Member*>(&shared_[g]) : &own_[g - ns_];
  }
  // Takes the next `len` bytes of the stream area.
  const uint8_t* Take(uint64_t len) {
    if (len > n_ - pos_) return nullptr;
    const uint8_t* p = payload_ + pos_;
    pos_ += static_cast<size_t>(len);
    return p;
  }
  arixv_status Delta(uint32_t j, uint64_t g, uint8_t* out, uint64_t size);
  // Coding history of the current delta member, for the reference check.
  void NoteSpan(uint32_t len, uint32_t slot, uint32_t src) {
#if ARIXV_PACK_CHECKS_ON
    check_spans_.push_back({len, slot, src});
#else
    (void)len;
    (void)slot;
    (void)src;
#endif
  }
#if ARIXV_PACK_CHECKS_ON
  void CheckDelta(uint32_t j, uint32_t nb, const uint8_t* body,
                  uint32_t body_words, const Member& self);
#endif

  const uint8_t* payload_;
  size_t n_;
  size_t pos_ = 0;
  const uint64_t* sizes_;
  uint8_t* const* outs_;
  uint32_t count_;
  const Member* shared_;
  size_t ns_;
  std::vector<Member>& own_;
  std::vector<OwnScan>& scans_;
  RangeDecoder* rc_ = nullptr;
  Models* md_ = nullptr;
  Scratch sc_;
  std::vector<uint32_t> residual_;  // residual body words (native order)
  uint64_t res_pos_ = 0;
#if ARIXV_PACK_FEATURES_ON
  FeatureSlot ft_slots_[kMaxBases];
#endif
#if ARIXV_PACK_CHECKS_ON
  std::vector<check::Span> check_spans_;
  // Per own member: its positions derive from a shared base. Stage 2 reads
  // shared members from caller scratch, which may hold anything.
  std::vector<uint8_t> check_untrusted_;
  // Per own member: its cached positions were checked against its bytes.
  std::vector<uint8_t> check_rescanned_;
  int check_disjoint_ = -1;  // this block's outputs do not overlap (lazy)
#endif
};

#if ARIXV_PACK_CHECKS_ON
// Member j's ID positions and max_id against its coding history (§6.2).
// The check may skip only when a base's positions came, directly or
// through earlier delta members of this block, from a shared member: in
// stage 2 those are caller scratch. Positions this block derived from its
// own members alone are always well formed.
void BlockDecoder::CheckDelta(uint32_t j, uint32_t nb, const uint8_t* body,
                              uint32_t body_words, const Member& self) {
  if (check_untrusted_.size() != count_) {
    check_untrusted_.assign(count_, 0);
    check_rescanned_.assign(count_, 0);
  }
  if (check_disjoint_ < 0) {
    // Outputs that overlap (a caller error) may change a member's bytes
    // after its positions were cached; its rescan is then skipped.
    std::vector<std::pair<uintptr_t, uint64_t>> r;
    for (uint32_t i = 0; i < count_; ++i) {
      if (sizes_[i]) {
        r.push_back({reinterpret_cast<uintptr_t>(outs_[i]), sizes_[i]});
      }
    }
    std::sort(r.begin(), r.end());
    check_disjoint_ = 1;
    for (size_t i = 1; i < r.size(); ++i) {
      if (r[i].first - r[i - 1].first < r[i - 1].second) check_disjoint_ = 0;
    }
  }
  check::Base bases[kMaxBases];
  bool trusted = true;
  const std::less<const Member*> lt;
  for (uint32_t b = 0; b < nb; ++b) {
    const Member* m = sc_.slots[b].base;
    bases[b] = {m->ids, m->nids, static_cast<uint32_t>(m->size / 4 - 5)};
    if (!lt(m, shared_) && lt(m, shared_ + ns_)) {
      trusted = false;
      continue;
    }
    const size_t k = static_cast<size_t>(m - own_.data());
    if (check_untrusted_[k]) trusted = false;
    // An in-block base caches its own positions: derived if it is a delta
    // member (checked when it was decoded), else the scan of its bytes,
    // whatever it duplicates.
    ARIXV_PACK_REQUIRE(m->scanned && m->ids == scans_[k].ids.data() &&
                           m->nids == scans_[k].ids.size(),
                       "an in-block base does not use its own cached ID "
                       "positions (format-arxp.md 6.2)");
    if (m->kind != ft::kDelta && check_disjoint_ && !check_rescanned_[k]) {
      check_rescanned_[k] = 1;
      ARIXV_PACK_REQUIRE(
          check::VerifyScanned(m->bytes, m->size, m->indexed, m->ids,
                               m->nids, m->max_id) == check::Result::kOk,
          "an in-block non-delta base's ID positions or max_id differ from "
          "the scan of its bytes (format-arxp.md 6.2)");
    }
  }
  check_untrusted_[j] = trusted ? 0 : 1;
  const check::Result r = check::VerifyDerived(
      body, body_words, check_spans_.data(), check_spans_.size(), bases, nb,
      self.ids, self.nids, self.max_id);
  ARIXV_PACK_REQUIRE(r != check::Result::kMismatch,
                     "derived ID positions or max_id of a delta member "
                     "differ from its coding history (format-arxp.md 6.2)");
  ARIXV_PACK_REQUIRE(r == check::Result::kOk || !trusted,
                     "a delta member's in-block bases have malformed ID "
                     "positions (format-arxp.md 6.2)");
}
#endif

arixv_status BlockDecoder::Delta(uint32_t j, uint64_t g, uint8_t* out,
                                 uint64_t size) {
  RangeDecoder& rc = *rc_;
  Models& md = *md_;
#if ARIXV_PACK_CHECKS_ON
  check_spans_.clear();
#endif
  const uint32_t nb = DecGamma(rc, md.num_bases);
  if (nb == 0 || nb > kMaxBases || nb > g) return kBad;
  if (nb > 1) ft::Hit(ft::kMultiBase);
  for (uint32_t b = 0; b < nb; ++b) {
    const uint32_t d = DecGamma(rc, md.base_dist);
    if (d == 0 || d > g) return kBad;
    const uint64_t bg = g - d;
    Member* m = At(bg);
    if (bg >= ns_) EnsureScanned(m, &scans_[bg - ns_]);
    if (!m->indexed) return kBad;
#if ARIXV_PACK_FEATURES_ON
    NoteBase(*m, bg < ns_, &ft_slots_[b]);
    for (uint32_t e = 0; e < b; ++e) {
      if (sc_.slots[e].base == m) ft::Hit(ft::kRepeatedBase);
    }
#endif
    Slot& sl = sc_.slots[b];
    sl = Slot{};
    sl.base = m;
    sl.body_words = static_cast<uint32_t>(m->size / 4 - 5);
  }
  const uint8_t* b0 = sc_.slots[0].base->bytes;
  uint32_t hdr[5];
  hdr[0] = kSpirvMagic;
  if (rc.DecodeBit(md.same_hdr)) {
    hdr[1] = LoadWord(b0 + 4);
    hdr[2] = LoadWord(b0 + 8);
    hdr[4] = LoadWord(b0 + 16);
  } else {
    ft::Hit(ft::kExplicitHeader);
    hdr[1] = DecFull(rc, md.hdr_word);
    hdr[2] = DecFull(rc, md.hdr_word);
    hdr[4] = DecFull(rc, md.hdr_word);
  }
  const uint32_t bound_delta =
      static_cast<uint32_t>(UnZigZag(DecFull(rc, md.bound_delta)));
  if (bound_delta) ft::Hit(ft::kBoundDelta);
  hdr[3] = LoadWord(b0 + 12) + bound_delta;
  std::memcpy(out, hdr, 20);
  for (uint32_t b = 0; b < nb; ++b) {
    Slot& sl = sc_.slots[b];
    if (!rc.DecodeBit(md.uses_remap)) {
      ft::Hit(ft::kNoRemap);
      continue;
    }
    ft::Hit(ft::kRemap);
    sl.map_size = sl.base->max_id + 1;
    if (!ReadRemap(rc, md, sc_, b, sl.map_size)) return kBad;
  }
  const uint32_t body_words = static_cast<uint32_t>(size / 4 - 5);
  uint8_t* body = out + 20;
  // ID positions (§6.2): scanned literal spans and inherited copy spans.
  std::vector<uint32_t>& pos = scans_[j].ids;
  uint32_t max_id = 0;
  uint32_t at = 0;
  uint32_t cur = 0;
  int prev_copy = 0;
  while (at < body_words) {
    const uint32_t room = body_words - at;
    const int is_copy = rc.DecodeBit(md.span_is_copy[prev_copy]);
    if (is_copy && prev_copy) ft::Hit(ft::kCopyAfterCopy);
    prev_copy = is_copy;
    if (!is_copy) {
      ft::Hit(ft::kLiteralSpan);
      const uint32_t len = DecGamma(rc, md.span_len[0]);
      if (len > room || len > residual_.size() - res_pos_) return kBad;
      std::memcpy(body + 4 * size_t{at}, residual_.data() + res_pos_,
                  4 * size_t{len});
      ScanRange(body, at, len, &pos, &max_id);
      NoteSpan(len, check::kLiteral, 0);
      res_pos_ += len;
      at += len;
      continue;
    }
    if (nb > 1 && rc.DecodeBit(md.switch_base)) {
      ft::Hit(ft::kSwitchBase);
      cur = DecU32(rc, md.base_slot);
      if (cur >= nb) return kBad;
    }
    Slot& sl = sc_.slots[cur];
    const uint32_t len = DecGamma(rc, md.span_len[1]);
    if (len > room) return kBad;
    uint32_t src = sl.expected;
    if (!rc.DecodeBit(md.src_is_expected)) {
      ft::Hit(ft::kSourceOffset);
      src += static_cast<uint32_t>(UnZigZag(DecFull(rc, md.src_delta)));
    }
    if (uint64_t{src} + len > sl.body_words) return kBad;
    sl.expected = src + len;
    NoteSpan(len, cur, src);
    uint8_t* dst = body + 4 * size_t{at};
    uint32_t ib = 0, ie = 0;
    if (!CopySpan(dst, len, sl, src,
                  sl.map_size ? sc_.maps[cur].data() : nullptr, &ib, &ie)) {
      return kBad;
    }
#if ARIXV_PACK_FEATURES_ON
    NoteCopy(ft_slots_[cur], *sl.base,
             sl.map_size ? sc_.maps[cur].data() : nullptr, sl.map_size, src,
             len, ib, ie);
#endif
    if (rc.DecodeBit(md.has_patches)) {
      ft::Hit(ft::kPatch);
      const uint32_t np = DecGamma(rc, md.num_patches);
      uint64_t off = 0;
      for (uint32_t i = 0; i < np; ++i) {
        const uint64_t skip = DecU32(rc, md.patch_skip);
        off = i == 0 ? skip : off + skip + 1;
        if (off >= len) return kBad;
        if (!rc.DecodeBit(md.patch_same_delta)) {
          sl.pdelta = static_cast<uint32_t>(
              UnZigZag(DecFull(rc, md.patch_delta)));
        } else {
          ft::Hit(ft::kPatchSameDelta);
        }
        uint8_t* w = dst + 4 * static_cast<size_t>(off);
        StoreWord(w, LoadWord(w) + sl.pdelta);
      }
    }
    // Inherit the base's positions whose final value is still an ID.
    const uint32_t* ip = sl.base->ids;
    for (uint32_t i = ib; i < ie; ++i) {
      const uint32_t rel = ip[i] - src;
      const uint32_t v = LoadWord(dst + 4 * size_t{rel});
      if (v < kMaxMapId) {
        pos.push_back(at + rel);
        if (v > max_id) max_id = v;
      }
    }
    at += len;
  }
  sc_.Restore();
  Member& self = own_[j];
  self.scanned = true;
  self.indexed = true;
  self.ids = pos.data();
  self.nids = static_cast<uint32_t>(pos.size());
  self.max_id = max_id;
#if ARIXV_PACK_CHECKS_ON
  CheckDelta(j, nb, body, body_words, self);
#endif
  return ARIXV_STATUS_OK;
}

arixv_status BlockDecoder::Run() {
  // Command stream length, then the stream itself.
  uint64_t cmd_len = 0;
  {
    unsigned shift = 0;
    for (;;) {
      if (pos_ >= n_) return ARIXV_STATUS_TRUNCATED;
      const uint8_t c = payload_[pos_++];
      if (shift == 63 && (c & 0xfe)) return kBad;
      cmd_len |= uint64_t{c & 0x7fu} << shift;
      if (!(c & 0x80)) {
        if (c == 0 && shift > 0) return kBad;
        break;
      }
      shift += 7;
      if (shift > 63) return kBad;
    }
  }
  const uint8_t* cmd = Take(cmd_len);
  if (!cmd) return ARIXV_STATUS_TRUNCATED;
  RangeDecoder rc(cmd, static_cast<size_t>(cmd_len));
  std::vector<Models> models_storage(1);  // ~4 KiB, off the stack
  Models& md = models_storage[0];
  rc_ = &rc;
  md_ = &md;
  own_.assign(count_, Member{});
  scans_.assign(count_, OwnScan{});
  // Block residual.
  if (rc.DecodeBit(md.has_residual)) {
    ft::Hit(ft::kResidual);
    const uint32_t words = DecGamma(rc, md.residual_words);
    const uint32_t len = DecGamma(rc, md.residual_len);
    const uint8_t* s = Take(len);
    if (!s) return ARIXV_STATUS_TRUNCATED;
    // Residual words replace body words of this block's members.
    uint64_t total = 0;
    for (uint32_t j = 0; j < count_; ++j) total += sizes_[j];
    if (uint64_t{words} > total / 4) return kBad;
    const uint64_t bytes = 20 + 4 * uint64_t{words};
    residual_.resize(static_cast<size_t>(words) + 5);
    size_t got = static_cast<size_t>(bytes);
    if (arixv_decode(s, len, residual_.data(), &got, nullptr) !=
            ARIXV_STATUS_OK ||
        got != bytes) {
      return kBad;
    }
    residual_.erase(residual_.begin(), residual_.begin() + 5);
  }
  for (uint32_t j = 0; j < count_; ++j) {
    const uint64_t g = ns_ + j;
    const uint64_t size = sizes_[j];
    uint8_t* out = outs_[j];
    Member& self = own_[j];
    self.bytes = out;
    self.size = size;
    self.kind = ft::kEmpty;
    if (size == 0) continue;
    if (g > 0 && rc.DecodeBit(md.dup)) {
      const uint32_t d = DecGamma(rc, md.dup_dist);
      if (d == 0 || d > g) return kBad;
      const Member* src = At(g - d);
      if (src->size != size) return kBad;
      std::memcpy(out, src->bytes, static_cast<size_t>(size));
      self.kind = ft::kDup;
      ft::Hit((d > j ? ft::kDupShared : ft::kDupInBlock) + src->kind);
      continue;
    }
    if (size >= 20 && size % 4 == 0 && rc.DecodeBit(md.delta)) {
      self.kind = ft::kDelta;
      const arixv_status st = Delta(j, g, out, size);
      if (st != ARIXV_STATUS_OK) return st;
      continue;
    }
    self.kind = ft::kArx2;
    const uint32_t len = DecGamma(rc, md.arx2_len);
    const uint8_t* s = Take(len);
    if (!s) return ARIXV_STATUS_TRUNCATED;
    size_t got = static_cast<size_t>(size);
    if (arixv_decode(s, len, out, &got, nullptr) != ARIXV_STATUS_OK ||
        got != size) {
      return kBad;
    }
  }
  if (rc.exhausted() || rc.consumed_size() != cmd_len) return kBad;
  if (res_pos_ != residual_.size() || pos_ != n_) return kBad;
  return ARIXV_STATUS_OK;
}

}  // namespace

arixv_status DecodeBlock(const uint8_t* payload, size_t payload_size,
                         const uint64_t* sizes, uint8_t* const* outs,
                         uint32_t count, const Member* shared, size_t ns,
                         std::vector<Member>* own,
                         std::vector<OwnScan>* scans) {
  BlockDecoder d(payload, payload_size, sizes, outs, count, shared, ns, own,
                 scans);
  return d.Run();
}

}  // namespace bulk
}  // namespace pack
}  // namespace v1
}  // namespace arixv
