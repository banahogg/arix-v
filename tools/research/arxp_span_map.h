// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
// RESEARCH ONLY: span-local ID mapping experiment
// (docs/development/arxp-span-local-map.md). Trusted inputs only.
#pragma once
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

#include "arxp_joint.h"
#include "arxp_trace.h"

namespace arixv_trace::span_map {

// Inherited ID sites only (patches at base ID positions).
struct Counts {
  uint64_t members = 0, spans = 0, spans_with_id_patches = 0;
  uint64_t sites = 0, patches = 0, id_patches = 0;
  uint64_t free_span_misses = 0;          // oracle: free map per span
  uint64_t free_span_groups_changed = 0;  // (span, base) groups != table
  uint64_t free_span_groups_changed_sites = 0;
  uint64_t modal_member_misses = 0;  // oracle: free map per member slot
  uint64_t c1_misses = 0, c1_fixed = 0, c1_broken = 0;  // last value, member
  uint64_t c2_misses = 0, c2_fixed = 0, c2_broken = 0;  // within span
  uint64_t c3_misses = 0, c3_fixed = 0, c3_broken = 0;  // earlier span
  // First occurrence of a base value in a span; "contested": the member's
  // last value for it differs from the table.
  uint64_t first_sites = 0, first_contested = 0;
  uint64_t first_table = 0, first_other = 0;
  uint64_t first_contested_table = 0, first_contested_last = 0,
           first_contested_other = 0;
  // Of the "other" (neither table nor last): table + last span delta, base +
  // last raw delta, in-span neighbour interpolation.
  uint64_t first_other_tdelta = 0, first_other_rdelta = 0,
           first_other_interp = 0;
};
void Analyze(const Trace& t, Counts* c, std::vector<uint64_t>* hist = nullptr);
void AnalyzeRuns(const Trace& t, uint64_t out[6]);
void AnalyzeCarry(const Trace& t, uint64_t r[4][3]);
void AnalyzeNonSite(const Trace& t, uint64_t words[5], uint64_t patched[5],
                    uint64_t hit_tmp[5]);

// The experimental patch stream (arxp_span_map.cpp).
struct Options {
  bool repeat = false;  // in-span temporary map
  bool near = false;    // near-new flags after a deviation
  bool near_pos = false;  // near flags only above the last deviation
  bool r_merge = false;   // one lazy class for repeat sites
  bool hot_dev = false;
  bool r_dev_only = false;
  bool lazy_ctx = false;  // class counts at the first site, deviation ctx  // repeat class only after an off-table occurrence   // hot flags see whether the span deviated yet
};
std::unique_ptr<joint::PatchStream> MakeCoder(const Options& o);

// Encoder-side model costs, summed over everything encoded (bits).
struct Stats {
  uint64_t spans = 0, sites = 0, devs = 0;
  uint64_t temp_entries = 0;  // peak temporary-map slots of one block coder
  uint64_t devs_by_cls[8] = {};
  uint64_t hits[16] = {};
  uint64_t esc[8] = {};
  double esc_log[6] = {};  // sum log2(|actual - anchor| + 1)  // escape anchor study (encoder)  // Tier 1 source of each value, see SiteValues
  double pos_bits = 0, hot_bits = 0, near_bits = 0, value_bits = 0;
  double has_bits = 0, non_pos_bits = 0, value_non_bits = 0;
  double lazy_count_bits[6] = {}, lazy_skip_bits[6] = {};
  double PosBits() const {
    double b = has_bits + non_pos_bits;
    for (int i = 0; i < 6; ++i) b += lazy_count_bits[i] + lazy_skip_bits[i];
    return b;
  }
};
extern Stats g_stats;
// Off for timing: no shared statistics from decoder threads.
extern bool g_collect;
// Debug: the encoder records each span's patches by (member, span index in
// the member); the decoder compares the spans it decodes with them.
using DebugLog = std::map<std::pair<uint32_t, uint32_t>, std::vector<uint32_t>>;
extern DebugLog* g_debug;
extern size_t g_debug_pos;
extern bool g_debug_failed;

}  // namespace arixv_trace::span_map
