// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: CLI for ARXP v2 causal remap encoding experiments.
//
//   arixv_arxp_remap_exp replay TRACE.arxt [--exp NAME[,NAME...]] [--json]
//   arixv_arxp_remap_exp roundtrip TRACE.arxt [--exp NAME[,NAME...]]

#include <cstdio>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include "arxp_remap_exp.h"
#include "arxp_trace.h"

namespace {

namespace tr = arixv_trace;
namespace re = arixv_trace::remap_exp;

int Usage() {
  std::fprintf(
      stderr,
      "usage:\n"
      "  arixv_arxp_remap_exp replay TRACE.arxt [--exp NAME,...] [--json]\n"
      "  arixv_arxp_remap_exp roundtrip TRACE.arxt [--exp NAME,...]\n"
      "experiments:");
  for (const std::string& n : re::RemapExperimentNames()) {
    std::fprintf(stderr, " %s", n.c_str());
  }
  std::fprintf(stderr, "\n");
  return 2;
}

bool LoadTrace(const std::string& path, tr::Trace* t) {
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    std::fprintf(stderr, "cannot read %s\n", path.c_str());
    return false;
  }
  std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)),
                            std::istreambuf_iterator<char>());
  std::string err;
  if (!tr::Deserialize(data.data(), data.size(), t, &err)) {
    std::fprintf(stderr, "%s: %s\n", path.c_str(), err.c_str());
    return false;
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) return Usage();
  const std::string cmd = argv[1];
  if (cmd != "replay" && cmd != "roundtrip") return Usage();

  tr::Trace t;
  if (!LoadTrace(argv[2], &t)) return 1;

  std::vector<std::string> exps;
  bool json = false;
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
  if (exps.empty()) exps = re::RemapExperimentNames();

  if (cmd == "replay") {
    for (const std::string& e : exps) {
      tr::Report r;
      if (!re::RunRemapExperiment(t, e, &r)) {
        std::fprintf(stderr, "unknown experiment %s\n", e.c_str());
        return Usage();
      }
      const std::string s = json ? tr::ReportJson(r, t.pack.size()) + "\n"
                                 : tr::ReportText(r, t.pack.size());
      std::fwrite(s.data(), 1, s.size(), stdout);
    }
    return 0;
  }

  for (const std::string& e : exps) {
    if (e == "remap-oracle-bounds") continue;
    re::RemapScoreOptions opts;
    if (!re::GetRemapScoreOptions(e, &opts)) {
      std::fprintf(stderr, "unknown experiment %s\n", e.c_str());
      return Usage();
    }
    if (opts.scope == re::Scope::kCrossBlockOracle || opts.oracle_zero_signal) {
      continue;
    }
    const re::RoundTripResult rt = re::RoundTripRemapCodec(t, opts);
    if (!rt.ok) {
      std::fprintf(stderr, "roundtrip %s FAILED: %s\n", e.c_str(),
                   rt.error.c_str());
      return 1;
    }
    std::printf("roundtrip %-26s ok  slots=%llu  coded=%llu B  model=%.2f B\n",
                e.c_str(), static_cast<unsigned long long>(rt.slots_verified),
                static_cast<unsigned long long>(rt.total_coded_bytes),
                rt.total_model_bits / 8.0);
  }
  return 0;
}
