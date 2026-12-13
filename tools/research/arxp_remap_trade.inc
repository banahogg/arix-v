// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// Included inside arxp_trace.cpp's experiment namespace to reuse CodeField.
// Reprice point overrides after the planner has frozen the copy spans.
// All alternatives use the existing wire format. Only the encoder sees
// target words. Runs, span boundaries, base slots and ARX2 bytes stay fixed.
namespace trade {
using Bytes = std::vector<uint8_t>;
using Commands = std::vector<std::pair<Field, uint32_t>>;

struct Slot {
  std::vector<uint32_t> runs;  // identity plus runs, without overrides
  std::vector<std::pair<uint32_t, uint32_t>> observations;
  struct Choice {
    uint32_t id, target, fewer_patches;
  };
  std::vector<Choice> choices;
};

struct Stats {
  uint64_t id_patches = 0, unavoidable = 0, overrides = 0, unused = 0;
  uint64_t changed = 0, retained = 0, span_floor = 0;
};

// An arbitrary one-target-per-ID map cannot avoid the nonmodal occurrences.
// Count them even for slots where the encoder originally chose no remap.
std::vector<Slot> Analyze(const Trace& t, const Member& m, Stats* stats) {
  std::vector<Slot> slots(m.num_bases);
  for (uint32_t s = 0; s < m.num_bases; ++s) {
    const Base& b = t.bases[m.first_base + s];
    auto& map = slots[s].runs;
    map.resize(t.members[b.member].max_id + 1);
    for (uint32_t i = 0; i < map.size(); ++i) map[i] = i;
    for (uint32_t j = 0; j < b.num_runs; ++j) {
      const Run& r = t.runs[b.first_run + j];
      for (uint32_t i = r.start; i < r.start + r.count; ++i)
        map[i] = i + static_cast<uint32_t>(r.delta);
    }
  }
  std::vector<std::pair<uint32_t, uint32_t>> local;
  const auto* dst = t.modules[m.module].data() + 20;
  for (uint32_t i = 0; i < m.num_spans; ++i) {
    const Span& sp = t.spans[m.first_span + i];
    if (!sp.copy) continue;
    const Member& bm = t.members[t.bases[m.first_base + sp.slot].member];
    const auto* src = t.modules[bm.module].data() + 20;
    local.clear();
    for (uint32_t j = sp.ib; j < sp.ie; ++j) {
      const uint32_t off = bm.ids[j] - sp.src;
      local.emplace_back(
          Load32(src + 4ull * bm.ids[j]), Load32(dst + 4ull * (sp.at + off)));
    }
    auto& all = slots[sp.slot].observations;
    all.insert(all.end(), local.begin(), local.end());
    // Relax the mapping scope to one span. This is a count bound only:
    // it charges nothing for communicating new mappings.
    std::sort(local.begin(), local.end());
    size_t best = 0, group = 0;
    for (size_t j = 0; j < local.size();) {
      const auto pair = local[j];
      const size_t first = j;
      while (j < local.size() && local[j] == pair) ++j;
      best = std::max(best, j - first);
      if (j == local.size() || local[j].first != pair.first) {
        stats->span_floor += j - group - best;
        group = j;
        best = 0;
      }
    }
  }
  for (uint32_t s = 0; s < m.num_bases; ++s) {
    Slot& slot = slots[s];
    const Base& b = t.bases[m.first_base + s];
    auto& obs = slot.observations;
    std::sort(obs.begin(), obs.end());
    stats->overrides += b.num_ovs;
    for (uint32_t i = 0; i < b.num_ovs; ++i) {
      const auto id = t.ovs[b.first_ov + i].id;
      auto it = std::lower_bound(obs.begin(), obs.end(), std::make_pair(id, 0u));
      stats->unused += it == obs.end() || it->first != id;
    }
    for (size_t i = 0; i < obs.size();) {
      const uint32_t id = obs[i].first;
      uint32_t best = 0, target = 0, hits = 0;
      const size_t start = i;
      while (i < obs.size() && obs[i].first == id) {
        const auto pair = obs[i];
        uint32_t count = 0;
        do {
          ++count;
          ++i;
        } while (i < obs.size() && obs[i] == pair);
        if (pair.second == slot.runs[id]) hits = count;
        if (count > best) {
          best = count;
          target = pair.second;
        }
      }
      stats->unavoidable += i - start - best;
      if (best > hits) slot.choices.push_back({id, target, best - hits});
    }
  }
  return slots;
}

// Rebuild patches from original target words, including newly introduced
// patches at formerly correct ID sites. Non-ID patches retain their deltas.
Commands Rewrite(const Trace& t, const Member& m, uint32_t begin, uint32_t end,
                 const std::vector<Slot>& slots, uint32_t threshold) {
  std::vector<std::vector<uint32_t>> maps;
  Commands out;
  uint32_t span = m.first_span;
  std::vector<uint32_t> last(m.num_bases, 0);
  for (uint32_t i = begin; i < end; ++i) {
    const Symbol& sym = t.symbols[i];
    if (sym.field == kUsesRemap) {
      const uint32_t s = static_cast<uint32_t>(maps.size());
      const Base& b = t.bases[m.first_base + s];
      const Slot& slot = slots[s];
      maps.push_back(slot.runs);
      uint32_t count = 0;
      for (auto c : slot.choices) count += c.fewer_patches >= threshold;
      out.emplace_back(kUsesRemap, b.num_runs || count);
      if (!b.num_runs && !count) continue;
      out.emplace_back(kNumRuns, b.num_runs);
      uint32_t prev = 0, delta = 0;
      for (uint32_t j = 0; j < b.num_runs; ++j) {
        const Run& r = t.runs[b.first_run + j];
        out.emplace_back(kRunSkip, r.start - prev);
        out.emplace_back(kRunCount, r.count);
        out.emplace_back(kRunDdelta, bulk::ZigZag(static_cast<int32_t>(r.delta - delta)));
        prev = r.start + r.count;
        delta = static_cast<uint32_t>(r.delta);
      }
      out.emplace_back(kNumOverrides, count);
      prev = delta = 0;
      for (auto c : slot.choices) {
        if (c.fewer_patches < threshold) continue;
        maps[s][c.id] = c.target;
        out.emplace_back(kOvSkip, c.id - prev);
        out.emplace_back(kOvDelta, bulk::ZigZag(static_cast<int32_t>(c.target - c.id - delta)));
        prev = c.id + 1;
        delta = c.target - c.id;
      }
    } else if (sym.field == kHasPatches) {
      while (!t.spans[span].copy) ++span;
      const Span& sp = t.spans[span++];
      const Member& bm = t.members[t.bases[m.first_base + sp.slot].member];
      const auto* src = t.modules[bm.module].data() + 20;
      const auto* dst = t.modules[m.module].data() + 20;
      std::vector<std::pair<uint32_t, uint32_t>> changes;
      for (uint32_t j = 0; j < sp.num_patches; ++j) {
        const Patch& p = t.patches[sp.first_patch + j];
        if (!p.at_id) changes.emplace_back(p.off, p.delta);
      }
      for (uint32_t j = sp.ib; j < sp.ie; ++j) {
        const uint32_t off = bm.ids[j] - sp.src;
        const auto prediction = maps[sp.slot][Load32(src + 4ull * bm.ids[j])];
        const auto actual = Load32(dst + 4ull * (sp.at + off));
        if (prediction != actual) changes.emplace_back(off, actual - prediction);
      }
      out.emplace_back(kHasPatches, !changes.empty());
      if (changes.empty()) continue;
      std::sort(changes.begin(), changes.end());
      out.emplace_back(kNumPatches, static_cast<uint32_t>(changes.size()));
      uint32_t prev = 0;
      for (auto change : changes) {
        out.emplace_back(kPatchSkip, change.first - prev);
        prev = change.first + 1;
        out.emplace_back(kPatchSameDelta, change.second == last[sp.slot]);
        if (change.second != last[sp.slot])
          out.emplace_back(kPatchDelta, bulk::ZigZag(static_cast<int32_t>(change.second)));
        last[sp.slot] = change.second;
      }
    } else if (!(sym.field >= kNumRuns && sym.field <= kOvDelta) &&
               !(sym.field >= kNumPatches && sym.field <= kPatchDelta)) {
      out.emplace_back(sym.field, sym.value);
    }
  }
  return out;
}

struct Trial {
  Models md{};
  Bytes cmd;
  RangeEncoder rc;
  Trial() : rc(cmd) {}
  double Price(const Commands& commands) const {
    Models copy = md;
    CostCoder cost;
    for (auto c : commands) CodeField(cost, copy, c.first, c.second);
    return cost.bits;
  }
  void Emit(const Commands& commands) {
    EncCoder enc(rc);
    for (auto c : commands) CodeField(enc, md, c.first, c.second);
  }
  Bytes Finish(const Trace& t, const Block& b) {
    rc.Flush();
    Bytes payload;
    size_t n = cmd.size();
    while (n >= 128) {
      payload.push_back(static_cast<uint8_t>(n | 128));
      n >>= 7;
    }
    payload.push_back(static_cast<uint8_t>(n));
    payload.insert(payload.end(), cmd.begin(), cmd.end());
    const auto start = t.pack.begin() + b.payload_off;
    payload.insert(payload.end(), start + b.varint_bytes + b.cmd_bytes,
                   start + b.payload_bytes);
    return payload;
  }
};

// The decoder maps a whole copy before reading its patches. Freeze the
// prediction for each (member, slot, ID) until a new span starts.
void LastSeen(const Trace& t, const std::string& prefix, Report* out) {
  struct History {
    uint32_t span = kNone, prediction = 0, pending = 0;
  };
  std::unordered_map<uint64_t, History> history;
  uint32_t member = kNone;
  uint64_t fixed = 0, broken = 0;
  ForEachIdSite(t, [&](const IdSite& site, uint32_t actual, uint32_t patch) {
    if (member != site.member) {
      history.clear();
      member = site.member;
    }
    History& h = history[(uint64_t{site.slot} << 32) | site.base_value];
    if (h.span != site.span) {
      h.prediction = h.span == kNone ? site.mapped : h.pending;
      h.span = site.span;
    }
    fixed += patch != kNone && h.prediction == actual;
    broken += patch == kNone && h.prediction != actual;
    h.pending = actual;
  });
  Row(out, prefix + "last_fixed", CostKind::kEstimate, fixed, "count");
  Row(out, prefix + "last_broken", CostKind::kEstimate, broken, "count");
}

bool Run(const Trace& t, Report* out, Trace* refitted = nullptr) {
  namespace pk = ::arixv::pack;
  std::vector<pk::ModuleView> views;
  for (const auto& m : t.modules) views.push_back({m.data(), m.size()});
  std::vector<std::vector<uint32_t>> layout;
  std::vector<uint8_t> stored;
  std::vector<Bytes> runs, modal, selected;
  Stats stats;
  for (const Patch& p : t.patches) stats.id_patches += p.at_id;
  for (const auto& b : t.blocks) {
    layout.emplace_back();
    for (uint32_t j = 0; j < b.num_members; ++j)
      layout.back().push_back(t.members[b.first_member + j].module);
    stored.push_back(b.stored);
    const auto start = t.pack.begin() + b.payload_off;
    Bytes original(start, start + b.payload_bytes);
    if (b.stored) {
      for (auto* v : {&runs, &modal, &selected}) v->push_back(original);
      continue;
    }
    Trial no_points, mode, greedy;
    for (uint32_t i = b.first_symbol; i < b.first_symbol + b.num_symbols;) {
      const uint32_t mi = t.symbols[i].member;
      const uint32_t begin = i;
      Commands best;
      do {
        const Symbol& sym = t.symbols[i++];
        best.emplace_back(sym.field, sym.value);
      } while (i < b.first_symbol + b.num_symbols && t.symbols[i].member == mi);
      if (mi == kNone || t.members[mi].kind != Kind::kDelta) {
        no_points.Emit(best);
        mode.Emit(best);
      } else {
        const Member& m = t.members[mi];
        const auto slots = Analyze(t, m, &stats);
        double price = greedy.Price(best);
        bool changed = false;
        for (uint32_t threshold : {UINT32_MAX, 1u, 2u, 3u}) {
          auto candidate = Rewrite(t, m, begin, i, slots, threshold);
          if (threshold == UINT32_MAX) no_points.Emit(candidate);
          if (threshold == 1) mode.Emit(candidate);
          const double bits = greedy.Price(candidate);
          if (bits < price) {
            changed = true;
            price = bits;
            best = std::move(candidate);
          }
        }
        stats.changed += changed;
      }
      greedy.Emit(best);
    }
    runs.push_back(no_points.Finish(t, b));
    modal.push_back(mode.Finish(t, b));
    Bytes pick = greedy.Finish(t, b);
    // Model choices affect later members. Keep only actual block wins.
    for (const auto* candidate : {&runs.back(), &modal.back(), &original})
      if (candidate->size() <= pick.size()) pick = *candidate;
    stats.retained += pick.size() < original.size();
    selected.push_back(std::move(pick));
  }
  LastSeen(t, "", out);
  auto verify = [&](const char* name, const std::vector<Bytes>& payloads,
                    bool score_history = false) {
    Bytes pack;
    pk::WriteContainer(pk::kVersionBulk, t.pack[6], views.data(), views.size(),
                       layout, t.s1, payloads, stored, &pack);
    Trace decoded;
    std::string err;
    if (!ParsePack(pack.data(), pack.size(), &decoded, &err) ||
        decoded.modules != t.modules) {
      std::fprintf(stderr, "%s did not reproduce modules: %s\n", name, err.c_str());
      return false;
    }
    const std::string prefix = std::string(name) + ".";
    Row(out, prefix + "pack", CostKind::kActualBytes, pack.size(), "bytes");
    Row(out, prefix + "patches", CostKind::kCount, decoded.patches.size(), "count");
    Row(out, prefix + "overrides", CostKind::kCount, decoded.ovs.size(), "count");
    if (score_history) {
      LastSeen(decoded, prefix, out);
      auto predictor = MakeLearnedMapPredictor();
      const auto score = ScorePatchValues(decoded, *predictor, PatchScoreOptions{});
      Row(out, "selected.learned_net", CostKind::kEstimate, score.net_bytes, "bytes");
      if (refitted) {
        // Keep provenance without carrying over oracle or command records.
        decoded.meta = R"({"source":"remap-trade","parent":)" +
                       (t.meta.empty() ? "null" : t.meta) + "}";
        *refitted = std::move(decoded);
      }
    }
    return true;
  };
  Row(out, "id_patches", CostKind::kCount, stats.id_patches, "count");
  Row(out, "min_id_patches", CostKind::kOracle, stats.unavoidable, "count");
  Row(out, "min_span_id_patches", CostKind::kOracle, stats.span_floor, "count");
  Row(out, "overrides", CostKind::kCount, stats.overrides, "count");
  Row(out, "unused_overrides", CostKind::kCount, stats.unused, "count");
  Row(out, "greedy_changed_members", CostKind::kCount, stats.changed, "count");
  Row(out, "smaller_blocks", CostKind::kCount, stats.retained, "count");
  return verify("runs_only", runs) && verify("modal", modal) &&
         verify("selected", selected, true);
}
}  // namespace trade
