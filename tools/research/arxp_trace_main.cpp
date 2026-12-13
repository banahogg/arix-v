// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: arixv_arxp_trace, a small CLI over tools/research/
// arxp_trace.h. See docs/development/arxp-trace.md.
//
//   arixv_arxp_trace capture -o OUT.arxt [encode options] [--oracle=MODE]
//                            -- FILE... | @LIST
//   arixv_arxp_trace capture -o OUT.arxt --pack IN.arxp [--oracle=MODE]
//   arixv_arxp_trace refit TRACE.arxt OUT.arxt
//   arixv_arxp_trace report  TRACE.arxt
//   arixv_arxp_trace replay  TRACE.arxt [--exp NAME[,NAME...]] [--json]
//   arixv_arxp_trace jsonl   TRACE.arxt
//   arixv_arxp_trace extract TRACE.arxt OUT.arxp

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include "arixv/arixv.h"
#include "arxp_trace.h"
#include "pack.h"

namespace {

using arixv_trace::Trace;

bool ReadFile(const std::string& path, std::vector<uint8_t>* out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  out->assign(std::istreambuf_iterator<char>(f),
              std::istreambuf_iterator<char>());
  return true;
}

bool WriteFile(const std::string& path, const std::vector<uint8_t>& data) {
  std::ofstream f(path, std::ios::binary);
  f.write(reinterpret_cast<const char*>(data.data()),
          static_cast<std::streamsize>(data.size()));
  return static_cast<bool>(f);
}

std::string JsonString(const std::string& s) {
  std::string o = "\"";
  for (char c : s) {
    if (c == '"' || c == '\\') o += '\\';
    if (static_cast<unsigned char>(c) < 0x20) continue;
    o += c;
  }
  return o + "\"";
}

int Usage() {
  std::fprintf(
      stderr,
      "usage:\n"
      "  arixv_arxp_trace capture -o OUT.arxt [--parallelism N] [--budget PCT]\n"
      "      [--max-block-bytes N] [--initial-layout]\n"
      "      [--span-plan auto|legacy|size|tw4|fast|fast-accept]\n"
      "      [--oracle=none|standalone|inst] -- FILE... | @LIST\n"
      "  arixv_arxp_trace capture -o OUT.arxt --pack IN.arxp [--oracle=...]\n"
      "  arixv_arxp_trace refit TRACE.arxt OUT.arxt\n"
      "  arixv_arxp_trace report TRACE.arxt\n"
      "  arixv_arxp_trace replay TRACE.arxt [--exp NAME,...] [--json]\n"
      "  arixv_arxp_trace jsonl TRACE.arxt\n"
      "  arixv_arxp_trace extract TRACE.arxt OUT.arxp\n"
      "experiments: remap-trade (opt-in)");
  for (const std::string& n : arixv_trace::ExperimentNames()) {
    std::fprintf(stderr, " %s", n.c_str());
  }
  std::fprintf(stderr, "\n");
  return 2;
}

bool Load(const std::string& path, Trace* t) {
  std::vector<uint8_t> data;
  if (!ReadFile(path, &data)) {
    std::fprintf(stderr, "cannot read %s\n", path.c_str());
    return false;
  }
  std::string err;
  if (!arixv_trace::Deserialize(data.data(), data.size(), t, &err)) {
    std::fprintf(stderr, "%s: %s\n", path.c_str(), err.c_str());
    return false;
  }
  return true;
}

int Capture(int argc, char** argv) {
  std::string out, pack_in, oracle = "none";
  uint32_t parallelism = 0, budget = 0;
  uint64_t max_block = 0;
  bool initial = false;
  bool span_plan_set = false;
  uint8_t span_plan = arixv::pack::kSpanPlanAuto;
  std::string span_plan_name = "default";
  std::vector<std::string> inputs;
  int i = 0;
  for (; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> const char* {
      return i + 1 < argc ? argv[++i] : nullptr;
    };
    if (a == "--") {
      ++i;
      break;
    } else if (a == "-o") {
      const char* v = next();
      if (!v) return Usage();
      out = v;
    } else if (a == "--pack") {
      const char* v = next();
      if (!v) return Usage();
      pack_in = v;
    } else if (a == "--parallelism") {
      const char* v = next();
      if (!v) return Usage();
      parallelism = static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
    } else if (a == "--budget") {
      const char* v = next();
      if (!v) return Usage();
      budget = static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
    } else if (a == "--max-block-bytes") {
      const char* v = next();
      if (!v) return Usage();
      max_block = std::strtoull(v, nullptr, 10);
    } else if (a == "--initial-layout") {
      initial = true;
    } else if (a == "--span-plan") {
      const char* v = next();
      if (!v) return Usage();
      span_plan_name = v;
      span_plan_set = true;
      if (span_plan_name == "auto") span_plan = arixv::pack::kSpanPlanAuto;
      else if (span_plan_name == "legacy") span_plan = arixv::pack::kSpanPlanLegacy;
      else if (span_plan_name == "size") span_plan = arixv::pack::kSpanPlanSize;
      else if (span_plan_name == "tw4") span_plan = arixv::pack::kSpanPlanTw4;
      else if (span_plan_name == "fast") span_plan = arixv::pack::kSpanPlanFast;
      else if (span_plan_name == "fast-accept") span_plan = arixv::pack::kSpanPlanFastAccept;
      else return Usage();
    } else if (a.rfind("--oracle=", 0) == 0) {
      oracle = a.substr(9);
    } else {
      return Usage();
    }
  }
  for (; i < argc; ++i) {
    const std::string a = argv[i];
    if (!a.empty() && a[0] == '@') {
      std::ifstream f(a.substr(1));
      if (!f) {
        std::fprintf(stderr, "cannot read %s\n", a.c_str() + 1);
        return 1;
      }
      std::string line;
      while (std::getline(f, line)) {
        if (!line.empty()) inputs.push_back(line);
      }
    } else {
      inputs.push_back(a);
    }
  }
  if (out.empty() || (pack_in.empty() == inputs.empty()) ||
      (oracle != "none" && oracle != "standalone" && oracle != "inst")) {
    return Usage();
  }
  if (oracle == "inst") {
    if (!arixv_trace::InstCostsAvailable()) {
      std::fprintf(stderr, "--oracle=inst needs the research cost build\n");
      return 1;
    }
    // EncodeModuleInstCosts reads the model's entropy statistics.
    setenv("ARIXV_STATS", "1", 1);
  }
  std::vector<uint8_t> pack;
  std::string meta = "{\"tool\":\"arixv_arxp_trace\",\"trace_format\":1";
  if (!pack_in.empty()) {
    if (!ReadFile(pack_in, &pack)) {
      std::fprintf(stderr, "cannot read %s\n", pack_in.c_str());
      return 1;
    }
    meta += ",\"source\":\"pack\",\"pack_file\":" + JsonString(pack_in);
  } else {
    std::vector<std::vector<uint8_t>> mods(inputs.size());
    std::vector<const void*> ptrs(inputs.size());
    std::vector<size_t> sizes(inputs.size());
    for (size_t k = 0; k < inputs.size(); ++k) {
      if (!ReadFile(inputs[k], &mods[k])) {
        std::fprintf(stderr, "cannot read %s\n", inputs[k].c_str());
        return 1;
      }
      ptrs[k] = mods[k].data();
      sizes[k] = mods[k].size();
    }
    arixv_status st;
    if (initial || span_plan_set) {
      // Internal encoder path for --initial-layout or explicit --span-plan.
      std::vector<arixv::pack::ModuleView> views(inputs.size());
      for (size_t k = 0; k < inputs.size(); ++k) {
        views[k] = {mods[k].data(), mods[k].size()};
      }
      arixv::pack::EncodeParams params;
      params.parallelism = parallelism;
      params.latency_budget_pct = budget;
      params.max_block_bytes = max_block;
      params.bulk = arixv::pack::kBulkOnly;
      params.single_layout = initial;
      if (span_plan_set) params.span_plan = span_plan;
      st = arixv::pack::Encode(views.data(), views.size(), params, &pack,
                               nullptr);
    } else {
      // The public encoder, exactly as a caller would use it.
      arixv_pack_encode_options opts{};
      opts.struct_size = sizeof opts;
      opts.flags = ARIXV_PACK_ENCODE_BULK_ONLY;
      opts.parallelism = parallelism;
      opts.latency_budget_pct = budget;
      opts.max_block_bytes = max_block;
      size_t cap = arixv_pack_encode_bound(
          sizes.data(), static_cast<uint32_t>(sizes.size()), &opts);
      pack.resize(cap);
      st = arixv_pack_encode(ptrs.data(), sizes.data(),
                             static_cast<uint32_t>(sizes.size()), pack.data(),
                             &cap, &opts);
      pack.resize(cap);
    }
    if (st != ARIXV_STATUS_OK) {
      std::fprintf(stderr, "encode failed: %s\n", arixv_status_string(st));
      return 1;
    }
    const std::string enc_label =
        initial ? "internal-initial-layout"
                : (span_plan_set ? "internal-span-plan" : "public");
    meta += ",\"source\":\"encode\",\"encoder\":" + JsonString(enc_label) +
            ",\"span_plan\":" + JsonString(span_plan_name) +
            ",\"flags\":\"BULK_ONLY\",\"parallelism\":" +
            std::to_string(parallelism) + ",\"latency_budget_pct\":" +
            std::to_string(budget) + ",\"max_block_bytes\":" +
            std::to_string(max_block) + ",\"inputs\":[";
    for (size_t k = 0; k < inputs.size(); ++k) {
      meta += (k ? "," : "") + JsonString(inputs[k]);
    }
    meta += "]";
  }
  meta += ",\"oracle\":" + JsonString(oracle) + "}";
  Trace t;
  t.meta = meta;
  std::string err;
  if (!arixv_trace::ParsePack(pack.data(), pack.size(), &t, &err)) {
    std::fprintf(stderr, "trace: %s\n", err.c_str());
    return 1;
  }
  if (oracle != "none" &&
      !arixv_trace::ComputeOracle(&t, oracle == "inst", &err)) {
    std::fprintf(stderr, "oracle: %s\n", err.c_str());
    return 1;
  }
  const arixv_trace::Reconciliation rc = arixv_trace::Reconcile(t);
  if (!rc.ok) {
    std::fprintf(stderr, "reconciliation failed\n");
    return 1;
  }
  if (!WriteFile(out, arixv_trace::Serialize(t))) {
    std::fprintf(stderr, "cannot write %s\n", out.c_str());
    return 1;
  }
  std::fprintf(stderr,
               "%s: %zu modules, %zu blocks, pack %zu bytes, %zu symbols "
               "(reconciled)\n",
               out.c_str(), t.modules.size(), t.blocks.size(), t.pack.size(),
               t.symbols.size());
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return Usage();
  const std::string cmd = argv[1];
  if (cmd == "capture") return Capture(argc - 2, argv + 2);
  if (argc < 3) return Usage();
  Trace t;
  if (!Load(argv[2], &t)) return 1;
  if (cmd == "refit") {
    if (argc != 4 || std::strcmp(argv[2], argv[3]) == 0) return Usage();
    Trace refitted;
    if (!arixv_trace::RefitOverrides(t, &refitted) ||
        !arixv_trace::Reconcile(refitted).ok ||
        !WriteFile(argv[3], arixv_trace::Serialize(refitted))) {
      std::fprintf(stderr, "failed to create refitted trace %s\n", argv[3]);
      return 1;
    }
    return 0;
  }
  if (cmd == "report" || cmd == "replay") {
    std::vector<std::string> exps;
    bool json = false;
    if (cmd == "report") exps = {"accounting"};
    for (int i = 3; i < argc; ++i) {
      const std::string a = argv[i];
      if (a == "--json") {
        json = true;
      } else if (a == "--exp" && i + 1 < argc) {
        std::stringstream ss(argv[++i]);
        std::string name;
        exps.clear();
        while (std::getline(ss, name, ',')) exps.push_back(name);
      } else {
        return Usage();
      }
    }
    if (exps.empty()) exps = arixv_trace::ExperimentNames();
    for (const std::string& e : exps) {
      arixv_trace::Report r;
      if (!arixv_trace::RunExperiment(t, e, &r)) {
        std::fprintf(stderr, "unknown experiment %s\n", e.c_str());
        return Usage();
      }
      const std::string s = json ? arixv_trace::ReportJson(r, t.pack.size()) + "\n"
                                 : arixv_trace::ReportText(r, t.pack.size());
      std::fwrite(s.data(), 1, s.size(), stdout);
    }
    return 0;
  }
  if (cmd == "jsonl") {
    std::printf("{\"type\":\"meta\",\"meta\":%s}\n",
                t.meta.empty() ? "null" : t.meta.c_str());
    const std::string s = arixv_trace::RecordsJsonl(t);
    std::fwrite(s.data(), 1, s.size(), stdout);
    return 0;
  }
  if (cmd == "extract" && argc == 4) {
    return WriteFile(argv[3], t.pack) ? 0 : 1;
  }
  return Usage();
}
