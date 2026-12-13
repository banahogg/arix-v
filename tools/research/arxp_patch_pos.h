// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: ARXP v2 patch-position experiment on decision traces
// (docs/development/arxp-patch-positions.md).
//
// The pack codes the positions of a copy span's patches as a has_patches
// flag, a γ count and γ0 word skips (format-arxp.md §6.3). This library
// replays those positions with alternative causal codings that use what a
// decoder has when the span's patches are read: the base's ID positions
// inside the span (with base values, remapped values and, at a cost, the
// base instruction's opcode and operand word), and what earlier spans and
// members of the block patched. It measures exact replayed model costs,
// round-trips every scheme through a real range coder, and charges a
// hypothetical per-block mode bit and the command-length varint change.
//
// Nothing here changes the codec, the format or the encoder.

#ifndef ARIXV_TOOLS_RESEARCH_ARXP_PATCH_POS_H_
#define ARIXV_TOOLS_RESEARCH_ARXP_PATCH_POS_H_

#include <cstdint>
#include <string>
#include <vector>

#include "arxp_trace.h"

namespace arixv_trace {
namespace pos {

// ---- Decoder-available inputs ----------------------------------------------
// One base ID position inside a copy span.
struct Site {
  uint32_t rel = 0;         // offset within the span
  uint32_t base_value = 0;  // base word (an ID, < 2^18)
  uint32_t mapped = 0;      // after the slot's remap table
  uint8_t role = 0;         // opcode class * 4 + operand word bucket; needs
                            // the base's instruction framing
  uint8_t gap = 0;          // distance to the previous base ID position:
                            // 1, 2, 3+ -> 0, 1, 2
};

// Everything a decoder knows about a copy span when it reaches the span's
// patch positions: the span command, the slot's base and remap table, and
// the base's ID positions. Keys are opaque decode-order numbers.
struct SpanInput {
  uint32_t block = 0, member = 0, base_member = 0;  // opaque keys
  uint32_t slot = 0, num_slots = 0;
  uint32_t len = 0;
  uint32_t base_max_id = 0;
  bool remap = false;
  std::vector<Site> sites;
};

// Calls f(input, offsets, values) for every copy span of every coded block
// in decode order; block and member boundaries show as changes of
// input.block and input.member. `offsets` are the span's ascending patch
// offsets (the data being coded) and `values` the final words there, which
// a decoder has only after the span's patch values. Only this function
// reads the trace on the coders' behalf.
template <class F>
void ForEachSpan(const Trace& t, F&& f);

// ---- Schemes ------------------------------------------------------------------
// Spec grammar: KIND[/k][+has][:ctx,ctx,...]
//   base     the pack's coding (has_patches, γ count, γ0 word skips)
//   idskip   γ0 count of patches at ID sites, skips in ID-site index space;
//            other patches: count and skips over the non-site words
//   flags    one adaptive flag per ID site (contexts below), then the other
//            patches as in idskip; "/k" codes the ID-patch count first and
//            stops flagging once it is reached (forced flags are free)
//   hybrid   flags only at "hot" sites (history says patched last time),
//            idskip coding for the other ID sites; "/3" keeps one skip
//            list per cold history class (unseen, unpatched last time);
//            with the remap context, cold lists also split by remapping
//   oracle-id  optimistic bound, not decodable: patches at ID sites are
//            free, the rest is coded as in idskip
//   +has     the has_patches flag gets a context: ID sites in the span
//            (6 buckets) and whether any of them is hot
// Contexts (flags, hybrid):
//   hm    member history of the base value (unseen, unpatched, patched)
//   hb    block history per (base member, base value)
//   role  base opcode class and operand word (needs base framing)
//   prev  previous site in this span patched
//   remap the site's value is renumbered by the remap table
//   gap   distance to the previous base ID position
//   tgt   the mapped value was produced by an earlier patch in the member
struct Scheme {
  enum Kind : uint8_t { kBaseline, kIdSkip, kFlags, kHybrid, kOracleId };
  Kind kind = kBaseline;
  bool count_first = false;
  bool split = false;
  bool ctx_has = false;
  uint32_t ctx = 0;  // Ctx bits
  std::string spec;
};
enum Ctx : uint32_t {
  kHistMember = 1u << 0,
  kHistBlock = 1u << 1,
  kRole = 1u << 2,
  kPrev = 1u << 3,
  kRemapped = 1u << 4,
  kGap = 1u << 5,
  kTarget = 1u << 6,
};
bool ParseScheme(const std::string& spec, Scheme* out, std::string* err);
// Whether a decoder needs base instruction framing (role) for the scheme.
bool NeedsFraming(const Scheme& s);
// False for oracle bounds.
bool Decodable(const Scheme& s);

// ---- Scoring ----------------------------------------------------------------
struct BlockCost {
  uint32_t block = 0;
  double baseline_bits = 0;  // model: the pack's patch-position symbols
  double scheme_bits = 0;    // estimate
};

struct PosScore {
  std::string spec;
  // Counts.
  uint64_t spans = 0, patched_spans = 0, patches = 0, id_patches = 0;
  uint64_t sites = 0, sites_in_patched_spans = 0;
  uint64_t sites_no_remap = 0;  // sites in slots without a remap table
  uint32_t mode_blocks = 0;  // coded blocks with delta members
  // Coding comparison (no format overhead).
  double baseline_bits = 0;  // model, from the pack's symbol costs
  double scheme_bits = 0;    // estimate, replayed adaptive models
  // The baseline scheme reproduces every block's has_patches, num_patches
  // and patch_skip model bits exactly (field by field).
  bool baseline_reproduced = false;
  double coding_saving_bytes = 0;
  bool decodable = true;  // false: the scheme itself is an oracle bound
  // Oracle variants: positions free, and the scheme's site flags coded with
  // static per-context probabilities fitted to the whole pack or to each
  // block, parameters free. Adaptive coding can beat these (densities
  // drift within a block), so they are references, not bounds.
  double free_bound_bytes = 0;
  double static_flag_bits = 0, block_static_flag_bits = 0;
  double adaptive_flag_bits = 0;
  double static_saving_bytes = 0, block_static_saving_bytes = 0;
  // Practical, as a hypothetical format option: one mode bit per block
  // with delta members, plus the command-length varint change.
  double always_net_bytes = 0;
  int64_t always_framing_bytes = 0;
  double select_net_bytes = 0;  // encoder picks the cheaper coding per block
  int64_t select_framing_bytes = 0;
  uint32_t blocks_selected = 0;  // blocks where the scheme was picked
  // Decode work and memory proxies.
  uint64_t baseline_decisions = 0, scheme_decisions = 0;  // binary symbols
  uint64_t site_visits = 0;          // sites walked for position coding
                                     // (once per span)
  uint64_t site_visits_no_remap = 0;  // of those, in slots without remap
  uint64_t history_updates = 0;      // sites whose history was written
                                     // (every site of every copy span)
  uint64_t member_state_bytes = 0;   // peak per member (hm, tgt)
  uint64_t block_state_bytes = 0;    // peak per block (hb)
  uint64_t framing_ids = 0;          // peak ID positions of bases needing a
                                     // role byte, per block
  std::vector<BlockCost> blocks;
};

PosScore ScorePositions(const Trace& t, const Scheme& s);

// Encodes every block's patch positions with a real range coder, decodes
// them from SpanInputs alone and checks that the offsets come back. Returns
// false with a message on a mismatch.
bool RoundTrip(const Trace& t, const Scheme& s, std::string* err);

std::string ScoreJson(const PosScore& sc, uint64_t pack_bytes);

// ---- Implementation of templates ------------------------------------------------
namespace detail {
uint8_t RoleOf(uint32_t opcode, uint32_t word_in_inst);
}  // namespace detail

template <class F>
void ForEachSpan(const Trace& t, F&& f) {
  std::vector<uint32_t> map, offs, vals;
  SpanInput in;
  for (uint32_t bi = 0; bi < t.blocks.size(); ++bi) {
    const Block& blk = t.blocks[bi];
    if (blk.stored) continue;
    for (uint32_t mi = blk.first_member; mi < blk.first_member + blk.num_members;
         ++mi) {
      const Member& m = t.members[mi];
      if (m.kind != Kind::kDelta) continue;
      uint32_t map_base = kNone;
      for (uint32_t s = m.first_span; s < m.first_span + m.num_spans; ++s) {
        const Span& sp = t.spans[s];
        if (!sp.copy) continue;
        const uint32_t bx = m.first_base + sp.slot;
        const Base& b = t.bases[bx];
        const Member& bm = t.members[b.member];
        const uint32_t* bbody = reinterpret_cast<const uint32_t*>(
                                    t.modules[bm.module].data()) + 5;
        if (b.remap && map_base != bx) {
          arixv_trace::detail::BuildRemapTable(t, bx, &map);
          map_base = bx;
        }
        in.block = bi;
        in.member = mi;
        in.base_member = b.member;
        in.slot = sp.slot;
        in.num_slots = m.num_bases;
        in.len = sp.len;
        in.base_max_id = bm.max_id;
        in.remap = b.remap;
        in.sites.clear();
        size_t inst = 0;
        for (uint32_t i = sp.ib; i < sp.ie; ++i) {
          const uint32_t p = bm.ids[i];
          Site st;
          st.rel = p - sp.src;
          st.base_value = bbody[p];
          st.mapped = b.remap && st.base_value < map.size()
                          ? map[st.base_value]
                          : st.base_value;
          const uint32_t g = i == 0 ? p + 1 : p - bm.ids[i - 1];
          st.gap = static_cast<uint8_t>(g <= 1 ? 0 : g == 2 ? 1 : 2);
          if (!bm.inst_begin.empty()) {
            if (i == sp.ib) {
              size_t lo = 0, hi = bm.inst_begin.size();
              while (hi - lo > 1) {
                const size_t mid = (lo + hi) / 2;
                (bm.inst_begin[mid] <= p ? lo : hi) = mid;
              }
              inst = lo;
            }
            while (inst + 1 < bm.inst_begin.size() &&
                   bm.inst_begin[inst + 1] <= p) {
              ++inst;
            }
            const uint32_t ib = bm.inst_begin[inst];
            st.role = detail::RoleOf(bbody[ib] & 0xffffu, p - ib);
          }
          in.sites.push_back(st);
        }
        offs.clear();
        vals.clear();
        for (uint32_t pi = sp.first_patch; pi < sp.first_patch + sp.num_patches;
             ++pi) {
          offs.push_back(t.patches[pi].off);
          vals.push_back(t.patches[pi].actual);
        }
        f(static_cast<const SpanInput&>(in),
          static_cast<const std::vector<uint32_t>&>(offs),
          static_cast<const std::vector<uint32_t>&>(vals));
      }
    }
  }
}

}  // namespace pos
}  // namespace arixv_trace

#endif  // ARIXV_TOOLS_RESEARCH_ARXP_PATCH_POS_H_
