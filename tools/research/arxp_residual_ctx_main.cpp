// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: arixv_arxp_residual_ctx, residual-context experiments on
// ARXP v2 traces (docs/development/arxp-residual-context.md).
//
//   arixv_arxp_residual_ctx [--policies P,...] [--orders member,upfront]
//                           [--no-oracle] [--per-block] TRACE.arxt...
//
// Prints one JSON object per trace, order and policy (and per oracle), each
// with a "trace" field. Traces must be captured with --oracle=inst.

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "arxp_residual_ctx.h"
#include "arxp_trace.h"

namespace {

namespace rc = arixv_trace::rctx;

std::vector<std::string> Split(const std::string& s) {
  std::vector<std::string> out;
  size_t a = 0;
  while (a <= s.size()) {
    size_t e = s.find(',', a);
    if (e == std::string::npos) e = s.size();
    if (e > a) out.push_back(s.substr(a, e - a));
    a = e + 1;
  }
  return out;
}

std::string Base(const std::string& path) {
  const size_t s = path.find_last_of('/');
  std::string b = s == std::string::npos ? path : path.substr(s + 1);
  const size_t d = b.rfind(".arxt");
  return d == std::string::npos ? b : b.substr(0, d);
}

int Usage() {
  std::fprintf(stderr,
               "usage: arixv_arxp_residual_ctx [--policies P,...] "
               "[--orders member,upfront] [--no-oracle] [--per-block] "
               "TRACE.arxt...\npolicies:");
  for (const std::string& n : rc::DefaultPolicyNames()) {
    std::fprintf(stderr, " %s", n.c_str());
  }
  std::fprintf(stderr, " (window<K>, '+' combines)\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> policies = rc::DefaultPolicyNames();
  std::vector<rc::Order> orders = {rc::Order::kMember, rc::Order::kUpfront};
  bool oracle = true, per_block = false;
  std::vector<std::string> traces;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--policies" && i + 1 < argc) {
      policies = Split(argv[++i]);
    } else if (a == "--orders" && i + 1 < argc) {
      orders.clear();
      for (const std::string& o : Split(argv[++i])) {
        if (o == "member") {
          orders.push_back(rc::Order::kMember);
        } else if (o == "upfront") {
          orders.push_back(rc::Order::kUpfront);
        } else {
          return Usage();
        }
      }
    } else if (a == "--no-oracle") {
      oracle = false;
    } else if (a == "--per-block") {
      per_block = true;
    } else if (!a.empty() && a[0] == '-') {
      return Usage();
    } else {
      traces.push_back(a);
    }
  }
  if (traces.empty()) return Usage();
  for (const std::string& n : policies) {
    if (!rc::MakePolicy(n)) {
      std::fprintf(stderr, "unknown policy %s\n", n.c_str());
      return Usage();
    }
  }
  setenv("ARIXV_STATS", "1", 1);
  for (const std::string& path : traces) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)),
                                    std::istreambuf_iterator<char>());
    arixv_trace::Trace t;
    std::string err;
    if (data.empty() ||
        !arixv_trace::Deserialize(data.data(), data.size(), &t, &err)) {
      std::fprintf(stderr, "%s: %s\n", path.c_str(), err.c_str());
      return 1;
    }
    const std::string tag = "{\"trace\":\"" + Base(path) + "\",";
    for (rc::Order o : orders) {
      for (const std::string& n : policies) {
        auto p = rc::MakePolicy(n);
        rc::ScoreOptions opts;
        opts.order = o;
        rc::ContextScore s;
        if (!rc::ScoreResidualContext(t, *p, opts, &s, &err)) {
          std::fprintf(stderr, "%s: %s\n", path.c_str(), err.c_str());
          return 1;
        }
        std::printf("%s%s\n", tag.c_str(), rc::ScoreJson(s).c_str() + 1);
        if (per_block) {
          for (const rc::BlockScore& b : s.per_block) {
            std::printf(
                "%s\"block_of\":\"%s/%s\",\"block\":%u,\"residual_bytes\":%llu,"
                "\"saving_bytes\":%.3f,\"injected_insts\":%llu}\n",
                tag.c_str(), n.c_str(), rc::OrderName(o), b.block,
                static_cast<unsigned long long>(b.residual_bytes),
                (b.baseline_bits - b.replay_bits) / 8,
                static_cast<unsigned long long>(b.injected_insts));
          }
        }
        std::fflush(stdout);
      }
    }
    if (oracle) {
      rc::OracleScore os;
      if (rc::ScoreOracleStandalone(t, &os, &err)) {
        std::printf("%s%s\n", tag.c_str(), rc::OracleJson(os).c_str() + 1);
      }
      if (rc::ScoreOracleDefs(t, &os, &err)) {
        std::printf("%s%s\n", tag.c_str(), rc::OracleJson(os).c_str() + 1);
      }
    }
  }
  return 0;
}
