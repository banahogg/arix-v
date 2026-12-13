// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: CLI for ARXP v2 causal patch-value experiments
// (tools/research/arxp_patch_value_exp.h).
//
//   arixv_arxp_patch_value_exp [--json] [--verify-roundtrip] [--summary]
//                              TRACE.arxt [TRACE.arxt ...]

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "arxp_patch_value_exp.h"
#include "arxp_trace.h"

namespace {

namespace tr = arixv_trace;
namespace pe = arixv_trace::patch_exp;

bool ReadFile(const std::string& path, std::vector<uint8_t>* out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  out->assign(std::istreambuf_iterator<char>(f),
              std::istreambuf_iterator<char>());
  return true;
}

std::string Basename(const std::string& p) {
  const size_t pos = p.find_last_of('/');
  return pos == std::string::npos ? p : p.substr(pos + 1);
}

std::pair<std::string, int> ParsePackWidth(const std::string& filename) {
  std::string s = filename;
  if (s.size() > 5 && s.substr(s.size() - 5) == ".arxt") {
    s.resize(s.size() - 5);
  }
  const size_t pos = s.rfind("-p");
  if (pos != std::string::npos) {
    return {s.substr(0, pos), std::atoi(s.c_str() + pos + 2)};
  }
  return {s, 0};
}

bool IsHeldOut(const std::string& pack) {
  return pack == "skia" || pack == "sascha_hlsl";
}

struct TraceSummary {
  std::string filename;
  std::string pack;
  int width = 0;
  bool held_out = false;
  uint64_t pack_bytes = 0;
  uint64_t patches = 0;
  double base_patch_val_bytes = 0.0;
  double learned_net = 0.0;
  double rich_trace_net = 0.0;
  double nocache_net = 0.0;
  double patchonly_net = 0.0;
  double tier1_net = 0.0;
  double tier2_net = 0.0;
  double tier2_blkopt_net = 0.0;
  double oracle_rich_net = 0.0;
  double oracle_zero_net = 0.0;
  uint32_t tier1_reg_blocks = 0;
  uint32_t tier2_reg_blocks = 0;
  uint32_t tier2_blkopt_reg_blocks = 0;
  double tier2_worst_blk = 0.0;
  uint64_t tier2_copied_id_updates = 0;
  uint64_t tier2_literal_id_updates = 0;
  bool roundtrip_ok = true;
};

int Usage() {
  std::fprintf(
      stderr,
      "usage: arixv_arxp_patch_value_exp [--json] [--summary]\n"
      "           [--verify-roundtrip] TRACE.arxt [TRACE.arxt ...]\n");
  return 2;
}

void PrintAggRow(const char* label, const std::vector<TraceSummary>& rows,
                 bool (*pred)(const TraceSummary&)) {
  double pb = 0, bval = 0, pl = 0, rt = 0, nc = 0, po = 0, t1 = 0, t2 = 0,
         t2b = 0, orich = 0, ozero = 0;
  int count = 0;
  for (const TraceSummary& r : rows) {
    if (!pred(r)) continue;
    ++count;
    pb += static_cast<double>(r.pack_bytes);
    bval += r.base_patch_val_bytes;
    pl += r.learned_net;
    rt += r.rich_trace_net;
    nc += r.nocache_net;
    po += r.patchonly_net;
    t1 += r.tier1_net;
    t2 += r.tier2_net;
    t2b += r.tier2_blkopt_net;
    orich += r.oracle_rich_net;
    ozero += r.oracle_zero_net;
  }
  if (!count || pb <= 0.0) return;
  auto pct = [&](double v) { return 100.0 * v / pb; };
  std::printf(
      "| %-22s | %8.0f | %5.2f%% | %6.2f%% | %6.2f%% | %6.2f%% | %6.2f%% | "
      "%6.2f%% | %6.2f%% | %6.2f%% | %6.2f%% | %6.2f%% |\n",
      label, pb, pct(bval), pct(pl), pct(rt), pct(nc), pct(po), pct(t1),
      pct(t2), pct(t2b), pct(orich), pct(ozero));
}

}  // namespace

int main(int argc, char** argv) {
  bool json = false;
  bool summary = false;
  bool verify_rt = false;
  std::vector<std::string> paths;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--json") {
      json = true;
    } else if (a == "--summary") {
      summary = true;
    } else if (a == "--verify-roundtrip") {
      verify_rt = true;
    } else if (!a.empty() && a[0] == '-') {
      return Usage();
    } else {
      paths.push_back(a);
    }
  }
  if (paths.empty()) return Usage();

  std::vector<TraceSummary> rows;
  for (const std::string& path : paths) {
    std::vector<uint8_t> data;
    if (!ReadFile(path, &data)) {
      std::fprintf(stderr, "cannot read %s\n", path.c_str());
      return 1;
    }
    tr::Trace t;
    std::string err;
    if (!tr::Deserialize(data.data(), data.size(), &t, &err)) {
      std::fprintf(stderr, "%s: %s\n", path.c_str(), err.c_str());
      return 1;
    }

    if (!summary) {
      std::printf("# %s\n", Basename(path).c_str());
      for (const tr::Report& r : pe::RunPatchValueSuite(t, verify_rt)) {
        const std::string s =
            json ? tr::ReportJson(r, t.pack.size()) + "\n"
                 : tr::ReportText(r, t.pack.size());
        std::fwrite(s.data(), 1, s.size(), stdout);
      }
      continue;
    }

    TraceSummary ts;
    ts.filename = Basename(path);
    auto pw = ParsePackWidth(ts.filename);
    ts.pack = pw.first;
    ts.width = pw.second;
    ts.held_out = IsHeldOut(ts.pack);
    ts.pack_bytes = t.pack.size();

    auto pnull = tr::MakeNullPredictor();
    tr::PatchScoreOptions recon;
    recon.as_format_option = false;
    const tr::PatchScore sn = tr::ScorePatchValues(t, *pnull, recon);
    if (!sn.baseline_reproduced) {
      std::fprintf(stderr, "%s: baseline not reproduced\n", path.c_str());
      return 1;
    }
    ts.patches = sn.patches;
    ts.base_patch_val_bytes = sn.baseline_bits / 8.0;

    auto pl = tr::MakeLearnedMapPredictor();
    ts.learned_net = tr::ScorePatchValues(t, *pl).net_bytes;

    auto prt = pe::MakeRichTracePredictor();
    ts.rich_trace_net = tr::ScorePatchValues(t, *prt).net_bytes;

    const pe::PracticalScore snc =
        pe::ScorePracticalPatchValues(t, pe::PracticalMode::kNoCache, verify_rt);
    const pe::PracticalScore spo =
        pe::ScorePracticalPatchValues(t, pe::PracticalMode::kPatchOnly, verify_rt);
    const pe::PracticalScore st1 =
        pe::ScorePracticalPatchValues(t, pe::PracticalMode::kTier1, verify_rt);
    const pe::PracticalScore st2 =
        pe::ScorePracticalPatchValues(t, pe::PracticalMode::kTier2, verify_rt);
    const pe::PracticalScore st2b = pe::ScorePracticalPatchValues(
        t, pe::PracticalMode::kTier2BlockOpt, verify_rt);
    const pe::OptimisticBounds ob = pe::ScoreOptimisticBounds(t);

    ts.nocache_net = snc.net_bytes;
    ts.patchonly_net = spo.net_bytes;
    ts.tier1_net = st1.net_bytes;
    ts.tier2_net = st2.net_bytes;
    ts.tier2_blkopt_net = st2b.net_bytes;
    ts.tier1_reg_blocks = st1.blocks_regressed;
    ts.tier2_reg_blocks = st2.blocks_regressed;
    ts.tier2_blkopt_reg_blocks = st2b.blocks_regressed;
    ts.tier2_worst_blk = st2.worst_block_net_bytes;
    ts.tier2_copied_id_updates = st2.copied_id_updates;
    ts.tier2_literal_id_updates = st2.literal_id_updates;
    ts.oracle_rich_net = ob.rich_static_net_bytes;
    ts.oracle_zero_net = ob.zero_val_net_bytes;
    if (verify_rt) {
      ts.roundtrip_ok = snc.roundtrip_ok && spo.roundtrip_ok &&
                        st1.roundtrip_ok && st2.roundtrip_ok &&
                        st2b.roundtrip_ok;
      if (!ts.roundtrip_ok) {
        std::fprintf(stderr, "%s: roundtrip verification failed\n",
                     path.c_str());
        return 1;
      }
    }
    rows.push_back(std::move(ts));
  }

  if (!summary) return 0;

  std::printf(
      "| Trace                  |     Pack | p-val | p-learn | rich-tr | "
      "nocache | patchon |   tier1 |   tier2 | t2-blko | O:rich0 | O:zero  |\n");
  std::printf(
      "|------------------------|---------:|------:|--------:|--------:|"
      "--------:|--------:|--------:|--------:|--------:|--------:|--------:|\n");
  for (const TraceSummary& r : rows) {
    const double pb = static_cast<double>(r.pack_bytes);
    auto pct = [&](double v) { return pb > 0.0 ? 100.0 * v / pb : 0.0; };
    std::string label = r.pack + "-p" + std::to_string(r.width);
    if (r.held_out) label += " [H]";
    std::printf(
        "| %-22s | %8llu | %5.2f%% | %6.2f%% | %6.2f%% | %6.2f%% | %6.2f%% | "
        "%6.2f%% | %6.2f%% | %6.2f%% | %6.2f%% | %6.2f%% |\n",
        label.c_str(), static_cast<unsigned long long>(r.pack_bytes),
        pct(r.base_patch_val_bytes), pct(r.learned_net), pct(r.rich_trace_net),
        pct(r.nocache_net), pct(r.patchonly_net), pct(r.tier1_net),
        pct(r.tier2_net), pct(r.tier2_blkopt_net), pct(r.oracle_rich_net),
        pct(r.oracle_zero_net));
  }
  std::printf("\nAggregates (byte-weighted net whole-pack saving):\n");
  std::printf(
      "| Subset                 |     Pack | p-val | p-learn | rich-tr | "
      "nocache | patchon |   tier1 |   tier2 | t2-blko | O:rich0 | O:zero  |\n");
  std::printf(
      "|------------------------|---------:|------:|--------:|--------:|"
      "--------:|--------:|--------:|--------:|--------:|--------:|--------:|\n");
  PrintAggRow("All (all widths)", rows, [](const TraceSummary&) { return true; });
  PrintAggRow("All non-Xenia", rows,
              [](const TraceSummary& r) { return r.pack != "xenia"; });
  PrintAggRow("All non-Xenia/Wicked", rows, [](const TraceSummary& r) {
    return r.pack != "xenia" && r.pack != "wicked";
  });
  PrintAggRow("Dev 8 packs", rows,
              [](const TraceSummary& r) { return !r.held_out; });
  PrintAggRow("Dev 7 non-Xenia", rows, [](const TraceSummary& r) {
    return !r.held_out && r.pack != "xenia";
  });
  PrintAggRow("Held-out 2 (Skia+HLSL)", rows,
              [](const TraceSummary& r) { return r.held_out; });
  PrintAggRow("All P=1", rows,
              [](const TraceSummary& r) { return r.width == 1; });
  PrintAggRow("All P=8", rows,
              [](const TraceSummary& r) { return r.width == 8; });
  PrintAggRow("All P=16", rows,
              [](const TraceSummary& r) { return r.width == 16; });
  PrintAggRow("Non-Xenia P=1", rows, [](const TraceSummary& r) {
    return r.width == 1 && r.pack != "xenia";
  });
  PrintAggRow("Non-Xenia P=8", rows, [](const TraceSummary& r) {
    return r.width == 8 && r.pack != "xenia";
  });
  PrintAggRow("Non-Xenia P=16", rows, [](const TraceSummary& r) {
    return r.width == 16 && r.pack != "xenia";
  });
  PrintAggRow("Held-out P=1", rows,
              [](const TraceSummary& r) { return r.width == 1 && r.held_out; });
  PrintAggRow("Held-out P=8", rows,
              [](const TraceSummary& r) { return r.width == 8 && r.held_out; });
  PrintAggRow("Held-out P=16", rows, [](const TraceSummary& r) {
    return r.width == 16 && r.held_out;
  });

  if (verify_rt) {
    std::printf("\nRound-trip verification: ALL PASSED (bit-exact decode)\n");
  }

  // Per-trace block regression and CPU work summary
  std::printf("\nBlock regressions & CPU work counts (tier1 / tier2 / t2-blko):\n");
  std::printf(
      "| Trace                  | patches | t1_reg | t2_reg | t2b_reg | "
      "t2_worstB | copied_id_upd | lit_id_upd | upd/patch |\n");
  std::printf(
      "|------------------------|--------:|-------:|-------:|--------:|"
      "----------:|--------------:|-----------:|----------:|\n");
  uint64_t sum_p = 0, sum_cid = 0, sum_lid = 0;
  uint32_t sum_t1r = 0, sum_t2r = 0, sum_t2br = 0;
  for (const TraceSummary& r : rows) {
    std::string label = r.pack + "-p" + std::to_string(r.width);
    if (r.held_out) label += " [H]";
    sum_p += r.patches;
    sum_cid += r.tier2_copied_id_updates;
    sum_lid += r.tier2_literal_id_updates;
    sum_t1r += r.tier1_reg_blocks;
    sum_t2r += r.tier2_reg_blocks;
    sum_t2br += r.tier2_blkopt_reg_blocks;
    std::printf(
        "| %-22s | %7llu | %6u | %6u | %7u | %9.2f | %13llu | %10llu | %9.1f |\n",
        label.c_str(), static_cast<unsigned long long>(r.patches),
        r.tier1_reg_blocks, r.tier2_reg_blocks, r.tier2_blkopt_reg_blocks,
        r.tier2_worst_blk,
        static_cast<unsigned long long>(r.tier2_copied_id_updates),
        static_cast<unsigned long long>(r.tier2_literal_id_updates),
        r.patches ? static_cast<double>(r.tier2_copied_id_updates +
                                        r.tier2_literal_id_updates) /
                        static_cast<double>(r.patches)
                  : 0.0);
  }
  char tot_label[64];
  std::snprintf(tot_label, sizeof tot_label, "TOTAL (%zu traces)", rows.size());
  std::printf(
      "| %-22s | %7llu | %6u | %6u | %7u | %9s | %13llu | %10llu | %9.1f |\n",
      tot_label, static_cast<unsigned long long>(sum_p), sum_t1r,
      sum_t2r, sum_t2br, "-", static_cast<unsigned long long>(sum_cid),
      static_cast<unsigned long long>(sum_lid),
      sum_p ? static_cast<double>(sum_cid + sum_lid) / static_cast<double>(sum_p)
            : 0.0);
  return 0;
}
