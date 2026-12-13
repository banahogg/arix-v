// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: patch-position experiment CLI
// (docs/development/arxp-patch-positions.md).
//
//   arixv_arxp_patch_pos [--schemes SPEC;SPEC...] [--roundtrip] TRACE.arxt...
//
// Prints one JSON line per trace and scheme. Summarize with
// scripts/bench/arxp_patch_pos_summary.py.

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "arxp_patch_pos.h"
#include "arxp_trace.h"

namespace {

namespace pos = arixv_trace::pos;

// The schemes reported in docs/development/arxp-patch-positions.md, chosen
// on the tuning packs (Skia and Sascha HLSL held out).
const char* const kDefaultSchemes =
    "base;idskip;idskip+has;hybrid/3+has:hm,prev,remap;"
    "flags+has:hm,prev,remap,tgt;flags+has:hm,role,prev,remap,gap;oracle-id";

std::vector<std::string> Split(const std::string& s, char sep) {
  std::vector<std::string> out;
  size_t at = 0;
  while (at <= s.size()) {
    size_t end = s.find(sep, at);
    if (end == std::string::npos) end = s.size();
    if (end > at) out.push_back(s.substr(at, end - at));
    at = end + 1;
  }
  return out;
}

std::string Base(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  std::string b = slash == std::string::npos ? path : path.substr(slash + 1);
  const size_t dot = b.rfind(".arxt");
  return dot == std::string::npos ? b : b.substr(0, dot);
}

}  // namespace

int main(int argc, char** argv) {
  std::string specs = kDefaultSchemes;
  bool roundtrip = false;
  std::vector<std::string> traces;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--schemes" && i + 1 < argc) {
      specs = argv[++i];
    } else if (a == "--roundtrip") {
      roundtrip = true;
    } else if (!a.empty() && a[0] == '-') {
      std::fprintf(stderr,
                   "usage: arixv_arxp_patch_pos [--schemes SPEC;SPEC...] "
                   "[--roundtrip] TRACE.arxt...\n");
      return 2;
    } else {
      traces.push_back(a);
    }
  }
  std::vector<pos::Scheme> schemes;
  for (const std::string& sp : Split(specs, ';')) {
    pos::Scheme s;
    std::string err;
    if (!pos::ParseScheme(sp, &s, &err)) {
      std::fprintf(stderr, "%s\n", err.c_str());
      return 2;
    }
    schemes.push_back(s);
  }
  int rc = 0;
  for (const std::string& path : traces) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)),
                                    std::istreambuf_iterator<char>());
    arixv_trace::Trace t;
    std::string err;
    if (data.empty() ||
        !arixv_trace::Deserialize(data.data(), data.size(), &t, &err)) {
      std::fprintf(stderr, "%s: cannot load: %s\n", path.c_str(), err.c_str());
      rc = 1;
      continue;
    }
    for (const pos::Scheme& s : schemes) {
      const pos::PosScore sc = pos::ScorePositions(t, s);
      int rt = -1;
      if (roundtrip && pos::Decodable(s)) {
        rt = pos::RoundTrip(t, s, &err) ? 1 : 0;
        if (!rt) {
          std::fprintf(stderr, "%s: %s\n", path.c_str(), err.c_str());
          rc = 1;
        }
      }
      std::string j = pos::ScoreJson(sc, t.pack.size());
      j.insert(1, "\"trace\":\"" + Base(path) + "\",\"roundtrip\":" +
                      std::to_string(rt) + ",");
      std::printf("%s\n", j.c_str());
    }
  }
  return rc;
}
