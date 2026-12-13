// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// ARXP shader-pack tests: the public pack C API (two-stage and convenience
// decode, encode, inspection), the documented check order and scratch
// rules, hostile input, concurrency, encoder determinism, and the ARXP v1
// golden vectors in tests/golden/pack (docs/format-arxp.md).
//
//   pack_test --golden-dir tests/golden [--fuzz-iters N]
//   pack_test --golden-dir tests/golden --write-pack-goldens
//
// Built against a library with ARIXV_PACK_FEATURES=1 (the
// pack_feature_gate test), the run also records which ARXP v2 format
// features round-tripped and fails if a required one never did
// (docs/development/pack-feature-coverage.md).

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "arixv/arixv.h"
#include "model.h"
#include "pack.h"
#include "pack_bulk.h"
#include "pack_features.h"
#include "test_util.h"

namespace pk = arixv::pack;

namespace {

#if ARIXV_PACK_FEATURES_ON
namespace ft = arixv::pack::features;
// Features of every pack whose decode reproduced its inputs.
uint8_t g_verified[ft::kCount] = {};
#endif

using Bytes = std::vector<uint8_t>;

// ---------------------------------------------------------------------------
// Synthetic modules.
// ---------------------------------------------------------------------------
void AppendWord(uint32_t word, Bytes& out) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(word >> (8 * i)));
}

Bytes Module(const std::vector<uint32_t>& body, uint32_t version = 0x00010300u,
             uint32_t generator = 0, uint32_t bound = 1, uint32_t schema = 0) {
  Bytes out;
  AppendWord(0x07230203u, out);
  AppendWord(version, out);
  AppendWord(generator, out);
  AppendWord(bound, out);
  AppendWord(schema, out);
  for (uint32_t w : body) AppendWord(w, out);
  return out;
}

uint32_t Op(uint16_t opcode, uint16_t words) {
  return (static_cast<uint32_t>(words) << 16) | opcode;
}

void AppendString(const std::string& text, std::vector<uint32_t>& out) {
  std::string b = text;
  b.push_back('\0');
  while (b.size() % 4) b.push_back('\0');
  for (size_t i = 0; i < b.size(); i += 4) {
    uint32_t w = 0;
    for (int k = 0; k < 4; ++k) {
      w |= static_cast<uint32_t>(static_cast<uint8_t>(b[i + k])) << (8 * k);
    }
    out.push_back(w);
  }
}

// A small but structurally varied shader-like module: capabilities, ext-inst
// import, memory model, entry point, decorations, types, variables, and a
// function with a block. Unless `framed`, OpEntryPoint declares one word
// too many (kept for the committed v1 vectors), so only the model's lenient
// framing accepts it.
Bytes ShaderLike(uint32_t seed, bool framed = false) {
  std::vector<uint32_t> b;
  b.insert(b.end(), {Op(17, 2), 1});  // OpCapability Shader
  b.push_back(Op(11, 6));             // OpExtInstImport %1 "GLSL.std.450"
  b.push_back(1);
  AppendString("GLSL.std.450", b);
  b.insert(b.end(), {Op(14, 3), 0, 1});  // OpMemoryModel Logical GLSL450
  b.push_back(Op(15, framed ? 5 : 6));   // OpEntryPoint Fragment %5 "main"
  b.push_back(4);
  b.push_back(5);
  AppendString("main", b);
  b.insert(b.end(), {Op(16, 3), 5, 7});  // OpExecutionMode OriginUpperLeft
  b.insert(b.end(), {Op(71, 4), 10, 30, seed % 8});  // Location
  b.insert(b.end(), {Op(71, 4), 11, 30, (seed + 1) % 8});
  b.insert(b.end(), {Op(71, 4), 12, 33, seed % 4});  // Binding
  b.insert(b.end(), {Op(19, 2), 2});                 // OpTypeVoid %2
  b.insert(b.end(), {Op(33, 3), 3, 2});              // OpTypeFunction %3 %2
  b.insert(b.end(), {Op(22, 3), 6, 32});             // OpTypeFloat %6 32
  b.insert(b.end(), {Op(23, 4), 7, 6, 4});           // OpTypeVector %7 %6 4
  b.insert(b.end(), {Op(32, 4), 8, 3, 7});  // OpTypePointer %8 Output %7
  b.insert(b.end(), {Op(32, 4), 9, 1, 7});  // OpTypePointer %9 Input %7
  b.insert(b.end(), {Op(59, 4), 8, 10, 3});  // OpVariable %8 %10 Output
  b.insert(b.end(), {Op(59, 4), 9, 11, 1});  // OpVariable %9 %11 Input
  b.insert(b.end(), {Op(43, 4), 6, 13, 0x3f800000u + seed});  // OpConstant
  b.insert(b.end(), {Op(54, 5), 2, 5, seed % 4, 3});  // OpFunction (control)
  b.insert(b.end(), {Op(248, 2), 14});                // OpLabel
  b.insert(b.end(), {Op(61, 4), 7, 15, 11});          // OpLoad
  b.insert(b.end(), {Op(12, 6), 7, 16, 1, 31, 15});   // OpExtInst Normalize
  b.insert(b.end(), {Op(62, 3), 10, 16});             // OpStore
  b.insert(b.end(), {Op(253, 1), Op(56, 1)});         // OpReturn OpFunctionEnd
  return Module(b, 0x00010300u, (8u << 16) | 11u, 17);
}

// ShaderLike(seed, true) with an OpenCL.DebugInfo.100 import (%40) and
// one of two runs of debug instructions after its OpStore. A delta of one
// variant from the other codes its own run as a literal span. A range scan
// (§6.2) does not know the import there, so it lists no operands after the
// set, and the member's ID positions omit operand IDs that its full scan
// lists.
Bytes ShaderLikeDebug(uint32_t seed, int run) {
  const Bytes s = ShaderLike(seed, true);
  std::vector<uint32_t> import = {Op(11, 8), 40};
  AppendString("OpenCL.DebugInfo.100", import);
  std::vector<uint32_t> calls;
  if (run == 1) {
    // DebugTypeVector %41 %6 4; DebugTypeBasic %42 %13 %13 3;
    // DebugCompilationUnit %43 65536 4 %13 5.
    calls = {Op(12, 7), 2, 41, 40, 6, 6, 4,
             Op(12, 8), 2, 42, 40, 2, 13, 13, 3,
             Op(12, 9), 2, 43, 40, 1, 65536, 4, 13, 5};
  } else {
    // Word counts unlike run 1's, so neither run copies from the other:
    // DebugTypeArray %41 %6 %13 x4; DebugTypeFunction %42 0 %2 %6 %7 %6 %7;
    // DebugTypeArray %43 %7 %13 x6.
    calls = {Op(12, 10), 2, 41, 40, 5, 6, 13, 13, 13, 13,
             Op(12, 11), 2, 42, 40, 8, 0, 2, 6, 7, 6, 7,
             Op(12, 12), 2, 43, 40, 5, 7, 13, 13, 13, 13, 13, 13};
  }
  // Body word 8 follows OpCapability and the GLSL.std.450 import.
  Bytes out(s.begin(), s.begin() + 20 + 4 * 8);
  for (uint32_t w : import) AppendWord(w, out);
  out.insert(out.end(), s.begin() + 20 + 4 * 8, s.end() - 8);
  for (uint32_t w : calls) AppendWord(w, out);
  out.insert(out.end(), s.end() - 8, s.end());  // OpReturn, OpFunctionEnd
  const uint32_t bound = 44;
  for (int i = 0; i < 4; ++i) out[12 + i] = static_cast<uint8_t>(bound >> (8 * i));
  return out;
}

Bytes HeaderOnly() { return Module({}, 0x00010000u, 0, 1); }

Bytes Swapped(const Bytes& m) {
  Bytes s = m;
  for (size_t i = 0; i + 3 < s.size(); i += 4) {
    std::swap(s[i], s[i + 3]);
    std::swap(s[i + 1], s[i + 2]);
  }
  return s;
}

bool Renumberable(const Bytes& m) {
  std::vector<pk::FrameSpan> f;
  std::vector<uint8_t> mask;
  return m.size() >= 20 && m[0] == 0x03 && m[1] == 0x02 && m[2] == 0x23 &&
         m[3] == 0x07 && pk::ModuleIdRoles(m.data(), m.size(), &f, &mask);
}

uint32_t Word(const Bytes& m, size_t at) {
  return m[at] | (m[at + 1] << 8) | (m[at + 2] << 16) |
         (static_cast<uint32_t>(m[at + 3]) << 24);
}

// Adds `delta` to every ID word (model roles) and to the bound: a variant
// the block coder can copy from its original.
Bytes Renumber(const Bytes& m, uint32_t delta) {
  std::vector<pk::FrameSpan> f;
  std::vector<uint8_t> mask;
  CHECK(pk::ModuleIdRoles(m.data(), m.size(), &f, &mask));
  Bytes out = m;
  auto put = [&](size_t at, uint32_t w) {
    for (int i = 0; i < 4; ++i) out[at + i] = static_cast<uint8_t>(w >> (8 * i));
  };
  put(12, Word(m, 12) + delta);
  for (size_t i = 0; i < mask.size(); ++i) {
    if (mask[i]) put(20 + 4 * i, Word(m, 20 + 4 * i) + delta);
  }
  return out;
}

bool ReadFile(const std::filesystem::path& p, Bytes* out) {
  std::ifstream in(p, std::ios::binary);
  if (!in) return false;
  out->assign(std::istreambuf_iterator<char>(in),
              std::istreambuf_iterator<char>());
  return true;
}

Bytes Arx2Decode(const Bytes& blob) {
  size_t n = 0;
  CHECK(arixv_decode(blob.data(), blob.size(), nullptr, &n, nullptr) ==
        ARIXV_STATUS_OK);
  Bytes out(n);
  CHECK(arixv_decode(blob.data(), blob.size(), out.data(), &n, nullptr) ==
        ARIXV_STATUS_OK);
  return out;
}

// Every committed ARX2 golden vector, decoded, in file-name order.
std::vector<Bytes> AllGoldenArx2(const std::string& dir) {
  std::vector<Bytes> out;
  if (dir.empty()) return out;
  std::vector<std::filesystem::path> files;
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    if (e.path().extension() == ".arx2") files.push_back(e.path());
  }
  std::sort(files.begin(), files.end());
  for (const auto& f : files) {
    Bytes blob;
    CHECK(ReadFile(f, &blob));
    out.push_back(Arx2Decode(blob));
  }
  return out;
}

uint64_t g_rng = 0x9E3779B97F4A7C15ull;
uint32_t Rand() {
  g_rng ^= g_rng << 13;
  g_rng ^= g_rng >> 7;
  g_rng ^= g_rng << 17;
  return static_cast<uint32_t>(g_rng >> 16);
}

// ---------------------------------------------------------------------------
// Pack helpers.
// ---------------------------------------------------------------------------
std::vector<pk::ModuleView> Views(const std::vector<const Bytes*>& ms) {
  std::vector<pk::ModuleView> v;
  for (const Bytes* m : ms) v.push_back({m->data(), m->size()});
  return v;
}

// Internal encode (test knobs); deterministic. When the parameters are
// expressible through the public API, it must produce the same bytes.
Bytes MustEncode(const std::vector<const Bytes*>& ms,
                 const pk::EncodeParams& p, pk::EncodeStats* stats = nullptr) {
  const auto v = Views(ms);
  Bytes out, again;
  CHECK(pk::Encode(v.data(), v.size(), p, &out, stats) == ARIXV_STATUS_OK);
  CHECK(pk::Encode(v.data(), v.size(), p, &again, nullptr) == ARIXV_STATUS_OK);
  CHECK(again == out);
  if ((p.codec_flags & pk::kCodecWarm) && !p.reverse_coding_order &&
      p.stage1_chains == 0 && !p.balance_stage2_work &&
      p.hub_target == UINT32_MAX && p.stage2_target == 0 && !p.single_layout &&
      p.span_plan == pk::kSpanPlanAuto) {
    std::vector<const void*> ptrs;
    std::vector<size_t> sizes;
    for (const Bytes* m : ms) {
      ptrs.push_back(m->empty() ? nullptr : m->data());
      sizes.push_back(m->size());
    }
    arixv_pack_encode_options o = {sizeof o, 0, p.parallelism,
                                   p.latency_budget_pct, p.max_block_bytes};
    if (p.codec_flags & pk::kCodecFastDecode) {
      o.flags = ARIXV_PACK_ENCODE_FAST_DECODE;
    }
    // The public default is auto, so v1 must be requested explicitly (both
    // spellings of auto are exercised: no flag and BULK).
    if (p.bulk == pk::kBulkOff) o.flags |= ARIXV_PACK_ENCODE_V1;
    if (p.bulk == pk::kBulkAuto) {
      if (ms.size() & 1) o.flags |= ARIXV_PACK_ENCODE_BULK;
    }
    if (p.bulk == pk::kBulkOnly) o.flags |= ARIXV_PACK_ENCODE_BULK_ONLY;
    const uint32_t n = static_cast<uint32_t>(ms.size());
    size_t cap = arixv_pack_encode_bound(sizes.data(), n, &o);
    CHECK(cap >= out.size());
    Bytes pub(cap);
    CHECK(arixv_pack_encode(ptrs.data(), sizes.data(), n, pub.data(), &cap,
                            &o) == ARIXV_STATUS_OK);
    pub.resize(cap);
    CHECK(pub == out);
  }
  return out;
}

pk::EncodeParams Par(uint32_t parallelism, uint32_t budget = 0) {
  pk::EncodeParams p;
  p.parallelism = parallelism;
  p.latency_budget_pct = budget;
  return p;
}

pk::EncodeParams Bulk(uint32_t parallelism, uint32_t budget = 0) {
  pk::EncodeParams p = Par(parallelism, budget);
  p.bulk = pk::kBulkOnly;
  return p;
}

arixv_pack_info Inspect(const Bytes& pack) {
  arixv_pack_info info = {};
  info.struct_size = sizeof info;
  CHECK(arixv_pack_inspect(pack.data(), pack.size(), &info) == ARIXV_STATUS_OK);
  return info;
}

std::vector<arixv_pack_module_info> Modules(const Bytes& pack, uint32_t n) {
  std::vector<arixv_pack_module_info> mi(n);
  CHECK(arixv_pack_inspect_modules(pack.data(), pack.size(), mi.data(), n) ==
        ARIXV_STATUS_OK);
  return mi;
}

struct Bufs {
  std::vector<Bytes> data;
  std::vector<void*> ptrs;
  std::vector<size_t> caps;
  arixv_pack_outputs view{};
};

Bufs MakeBufs(const Bytes& pack, uint8_t fill = 0xAB) {
  Bufs b;
  const arixv_pack_info info = Inspect(pack);
  const auto mi = Modules(pack, info.module_count);
  uint64_t sum = 0;
  for (const auto& m : mi) sum += m.size;
  CHECK(sum == info.total_output_size);
  b.data.resize(info.module_count);
  for (uint32_t i = 0; i < info.module_count; ++i) {
    b.data[i].assign(static_cast<size_t>(mi[i].size), fill);
    b.ptrs.push_back(b.data[i].data());
    b.caps.push_back(b.data[i].size());
  }
  b.view = {sizeof(arixv_pack_outputs), info.module_count, b.ptrs.data(),
            b.caps.data()};
  return b;
}

arixv_status Stage1(const Bytes& p, uint32_t i, const arixv_pack_outputs* o,
                    void* s, size_t ss) {
  return arixv_pack_decode_stage1(p.data(), p.size(), i, o, s, ss, nullptr);
}
arixv_status Stage2(const Bytes& p, uint32_t i, const arixv_pack_outputs* o,
                    const void* s, size_t ss) {
  return arixv_pack_decode_stage2(p.data(), p.size(), i, o, s, ss, nullptr);
}

// Serial convenience path and the explicit two-stage path (stage 2 in
// reverse order, misaligned dirty scratch reused across passes) must both
// reproduce every module. In feature builds, `features` (if set) gets the
// v2 features this pack's decodes hit.
void MustRoundTrip(const std::vector<const Bytes*>& ms, const Bytes& pack,
                   std::vector<uint8_t>* features = nullptr) {
#if ARIXV_PACK_FEATURES_ON
  ft::Take(nullptr);  // drop features of earlier, unverified decodes
#endif
  {
    Bufs b = MakeBufs(pack);
    CHECK(arixv_pack_decode(pack.data(), pack.size(), &b.view, nullptr) ==
          ARIXV_STATUS_OK);
    for (size_t i = 0; i < ms.size(); ++i) CHECK(b.data[i] == *ms[i]);
  }
  const arixv_pack_info info = Inspect(pack);
  CHECK(info.module_count == ms.size());
  CHECK((info.scratch_size == 0) == (info.stage1_block_count == 0));
  const size_t ss = static_cast<size_t>(info.scratch_size);
  Bytes scratch(ss + 5, 0xCD);
  void* sp = ss ? scratch.data() + 5 : nullptr;  // misaligned
  for (int pass = 0; pass < 2; ++pass) {
    Bufs b = MakeBufs(pack);
    CHECK(arixv_pack_reset_scratch(pack.data(), pack.size(), sp, ss) ==
          ARIXV_STATUS_OK);
    for (uint32_t i = 0; i < info.stage1_block_count; ++i) {
      CHECK(Stage1(pack, i, &b.view, sp, ss) == ARIXV_STATUS_OK);
    }
    for (uint32_t j = info.stage2_block_count; j-- > 0;) {
      CHECK(Stage2(pack, j, &b.view, sp, ss) == ARIXV_STATUS_OK);
    }
    for (size_t i = 0; i < ms.size(); ++i) CHECK(b.data[i] == *ms[i]);
  }
#if ARIXV_PACK_FEATURES_ON
  uint8_t hit[ft::kCount];
  ft::Take(hit);
  for (uint32_t f = 0; f < ft::kCount; ++f) g_verified[f] |= hit[f];
  if (features) features->assign(hit, hit + ft::kCount);
#else
  (void)features;
#endif
  // The frozen ARX2 decoder recognizes the family but not packs.
  size_t n = 0;
  CHECK(arixv_decode(pack.data(), pack.size(), nullptr, &n, nullptr) ==
        ARIXV_STATUS_UNSUPPORTED_FORMAT);
}

void Resign(Bytes& t, size_t header_len) {
  const uint64_t h = pk::Fnv1a(t.data(), header_len - 8);
  for (int i = 0; i < 8; ++i) {
    t[header_len - 8 + i] = static_cast<uint8_t>(h >> (8 * i));
  }
}

// Runs every public decode entry point on (possibly hostile) bytes.
void DecodeAnything(const Bytes& t, size_t max_bytes) {
  arixv_pack_info ti = {};
  ti.struct_size = sizeof ti;
  if (arixv_pack_inspect(t.data(), t.size(), &ti) != ARIXV_STATUS_OK) return;
  if (ti.total_output_size > max_bytes || ti.scratch_size > 4 * max_bytes) {
    return;
  }
  Bufs b = MakeBufs(t);
  (void)arixv_pack_decode(t.data(), t.size(), &b.view, nullptr);
  Bytes sc(static_cast<size_t>(ti.scratch_size));
  (void)arixv_pack_reset_scratch(t.data(), t.size(), sc.data(), sc.size());
  for (uint32_t i = 0; i < ti.stage1_block_count; ++i) {
    (void)Stage1(t, i, &b.view, sc.data(), sc.size());
  }
  for (uint32_t j = 0; j < ti.stage2_block_count; ++j) {
    (void)Stage2(t, j, &b.view, sc.data(), sc.size());
  }
}

// ---------------------------------------------------------------------------
// Tests.
// ---------------------------------------------------------------------------
std::vector<Bytes> ApiModules(const std::vector<Bytes>& fx) {
  std::vector<Bytes> mods;
  for (const Bytes& m : fx) mods.push_back(m);
  for (uint32_t d : {3u, 7u, 11u}) {
    for (const Bytes& m : fx) {
      if (Renumberable(m)) mods.push_back(Renumber(m, d));
    }
  }
  mods.push_back(mods[0]);  // exact duplicate
  mods.push_back({1, 2, 3});
  mods.push_back({});
  return mods;
}

void TestLayouts(const std::vector<Bytes>& fx, Bytes* two_stage_out) {
  const std::vector<Bytes> mods = ApiModules(fx);
  std::vector<const Bytes*> ms;
  for (const Bytes& m : mods) ms.push_back(&m);
  Bytes two_stage;
  for (uint32_t par : {1u, 2u, 4u, 8u, 0u}) {
    for (uint64_t cap : {uint64_t{0}, uint64_t{4096}}) {
      pk::EncodeParams p = Par(par);
      p.max_block_bytes = cap;
      pk::EncodeStats st;
      const Bytes pack = MustEncode(ms, p, &st);
      if (par == 1 && cap == 0) {
        CHECK(st.stage1_blocks == 0 && st.stage2_blocks == 1);
      }
      if (par >= 4) CHECK(st.stage1_blocks > 0);
      MustRoundTrip(ms, pack);
      if (st.stage1_blocks > 0 && two_stage.empty()) two_stage = pack;
    }
  }
  CHECK(!two_stage.empty());
  *two_stage_out = two_stage;
}

void TestInspection(const Bytes& pk_bytes) {
  const Bytes& p = pk_bytes;
  arixv_pack_info info = Inspect(p);
  CHECK(info.magic == 0x50585241u &&
        (info.flags == 0 || info.flags == ARIXV_PACK_INFO_BULK));
  CHECK((info.flags == ARIXV_PACK_INFO_BULK) == (p[4] == pk::kVersionBulk));
  // Versioned struct: v1 size, larger with a zero-filled tail, too small or
  // too large rejected and left untouched.
  struct Big {
    arixv_pack_info i;
    uint8_t tail[24];
  } big;
  std::memset(&big, 0xEE, sizeof big);
  big.i.struct_size = sizeof big;
  CHECK(arixv_pack_inspect(p.data(), p.size(), &big.i) == ARIXV_STATUS_OK);
  for (uint8_t c : big.tail) CHECK(c == 0);
  CHECK(big.i.module_count == info.module_count);
  arixv_pack_info bad;
  std::memset(&bad, 0xEE, sizeof bad);
  bad.struct_size = ARIXV_PACK_INFO_V1_SIZE - 1;
  CHECK(arixv_pack_inspect(p.data(), p.size(), &bad) ==
        ARIXV_STATUS_INVALID_ARGUMENT);
  CHECK(bad.module_count == 0xEEEEEEEEu);
  bad.struct_size = 4097;
  CHECK(arixv_pack_inspect(p.data(), p.size(), &bad) ==
        ARIXV_STATUS_INVALID_ARGUMENT);
  CHECK(arixv_pack_inspect(nullptr, 0, &info) == ARIXV_STATUS_INVALID_ARGUMENT);
  CHECK(arixv_pack_inspect(p.data(), p.size(), nullptr) ==
        ARIXV_STATUS_INVALID_ARGUMENT);
  // Untouched on a header error.
  arixv_pack_info keep;
  std::memset(&keep, 0xEE, sizeof keep);
  keep.struct_size = sizeof keep;
  CHECK(arixv_pack_inspect(p.data(), p.size() - 1, &keep) != ARIXV_STATUS_OK);
  CHECK(keep.module_count == 0xEEEEEEEEu);
  // Module table: stage, index within stage, sizes summing to the total.
  const auto mi = Modules(p, info.module_count);
  uint32_t s1_seen = 0, s2_seen = 0;
  for (const auto& m : mi) {
    CHECK(m.stage == ARIXV_PACK_STAGE_1 || m.stage == ARIXV_PACK_STAGE_2);
    CHECK(m.reserved == 0 && m.flags == 0);
    if (m.stage == ARIXV_PACK_STAGE_1) {
      CHECK(m.block_index < info.stage1_block_count);
      s1_seen |= 1u << (m.block_index % 32);
    } else {
      CHECK(m.block_index < info.stage2_block_count);
      s2_seen |= 1u << (m.block_index % 32);
    }
  }
  CHECK(s1_seen != 0 && s2_seen != 0);
  std::vector<arixv_pack_module_info> wrong(info.module_count + 1);
  CHECK(arixv_pack_inspect_modules(p.data(), p.size(), wrong.data(),
                                   info.module_count + 1) ==
        ARIXV_STATUS_INVALID_ARGUMENT);
  CHECK(arixv_pack_inspect_modules(p.data(), p.size(), nullptr,
                                   info.module_count) ==
        ARIXV_STATUS_INVALID_ARGUMENT);
}

void TestDecodeContract(const std::vector<Bytes>& fx, const Bytes& pkb) {
  const Bytes& p = pkb;
  const arixv_pack_info info = Inspect(p);
  const size_t ss = static_cast<size_t>(info.scratch_size);
  Bytes scratch(ss);
  // Stage 2 before stage 1 (fresh, reset scratch): dependency error.
  {
    Bufs b = MakeBufs(p);
    CHECK(arixv_pack_reset_scratch(p.data(), p.size(), scratch.data(), ss) ==
          ARIXV_STATUS_OK);
    CHECK(Stage2(p, 0, &b.view, scratch.data(), ss) ==
          ARIXV_STATUS_DEPENDENCY_INCOMPLETE);
  }
  // Argument and capacity errors; outputs untouched before step 6.
  {
    Bufs b = MakeBufs(p, 0x5A);
    CHECK(Stage1(p, 0, &b.view, scratch.data(), ss - 1) ==
          ARIXV_STATUS_BUFFER_TOO_SMALL);
    CHECK(Stage1(p, 0, &b.view, nullptr, 0) == ARIXV_STATUS_INVALID_ARGUMENT);
    CHECK(Stage1(p, 0, &b.view, nullptr, 8) == ARIXV_STATUS_INVALID_ARGUMENT);
    CHECK(Stage1(p, info.stage1_block_count, &b.view, scratch.data(), ss) ==
          ARIXV_STATUS_INVALID_ARGUMENT);
    CHECK(Stage2(p, info.stage2_block_count, &b.view, scratch.data(), ss) ==
          ARIXV_STATUS_INVALID_ARGUMENT);
    // Header-independent errors win over header errors (step 1 first).
    CHECK(arixv_pack_decode_stage1(p.data(), 3, 0, nullptr, scratch.data(), ss,
                                   nullptr) == ARIXV_STATUS_INVALID_ARGUMENT);
    arixv_pack_outputs wrong = b.view;
    wrong.module_count -= 1;
    CHECK(Stage1(p, 0, &wrong, scratch.data(), ss) ==
          ARIXV_STATUS_INVALID_ARGUMENT);
    arixv_pack_outputs small_struct = b.view;
    small_struct.struct_size = ARIXV_PACK_OUTPUTS_V1_SIZE - 1;
    CHECK(Stage1(p, 0, &small_struct, scratch.data(), ss) ==
          ARIXV_STATUS_INVALID_ARGUMENT);
    arixv_pack_outputs no_caps = b.view;
    no_caps.caps = nullptr;
    CHECK(arixv_pack_decode(p.data(), p.size(), &no_caps, nullptr) ==
          ARIXV_STATUS_INVALID_ARGUMENT);
    arixv_pack_decode_options opts = {sizeof opts, 1};
    CHECK(arixv_pack_decode(p.data(), p.size(), &b.view, &opts) ==
          ARIXV_STATUS_INVALID_ARGUMENT);
    opts = {ARIXV_PACK_DECODE_OPTIONS_V1_SIZE - 1, 0};
    CHECK(arixv_pack_decode(p.data(), p.size(), &b.view, &opts) ==
          ARIXV_STATUS_INVALID_ARGUMENT);
    // Larger options with a zero tail are accepted; a nonzero tail is not.
    struct BigOpts {
      arixv_pack_decode_options o;
      uint32_t tail[2];
    } bo = {{sizeof(BigOpts), 0}, {0, 0}};
    std::vector<size_t> small = b.caps;
    for (auto& c : small) c = c ? c - 1 : 0;
    arixv_pack_outputs tight = {sizeof tight, b.view.module_count,
                                b.ptrs.data(), small.data()};
    CHECK(arixv_pack_decode(p.data(), p.size(), &tight, &bo.o) ==
          ARIXV_STATUS_BUFFER_TOO_SMALL);
    bo.tail[1] = 1;
    CHECK(arixv_pack_decode(p.data(), p.size(), &b.view, &bo.o) ==
          ARIXV_STATUS_INVALID_ARGUMENT);
    // A NULL own output with nonzero size outranks a short capacity.
    std::vector<void*> nulls = b.ptrs;
    for (auto& q : nulls) q = nullptr;
    arixv_pack_outputs null_out = {sizeof null_out, b.view.module_count,
                                   nulls.data(), small.data()};
    CHECK(arixv_pack_decode(p.data(), p.size(), &null_out, nullptr) ==
          ARIXV_STATUS_INVALID_ARGUMENT);
    for (const Bytes& d : b.data) {
      for (uint8_t c : d) CHECK(c == 0x5A);
    }
  }
  // Scratch published for one pack is rejected by another pack's stage 2.
  {
    std::vector<Bytes> mods = ApiModules(fx);
    std::vector<const Bytes*> other;
    for (size_t i = 0; i < mods.size() / 2; ++i) other.push_back(&mods[i]);
    const Bytes op = MustEncode(other, Par(8));
    const arixv_pack_info oi = Inspect(op);
    Bufs b = MakeBufs(p);
    CHECK(arixv_pack_reset_scratch(p.data(), p.size(), scratch.data(), ss) ==
          ARIXV_STATUS_OK);
    for (uint32_t i = 0; i < info.stage1_block_count; ++i) {
      CHECK(Stage1(p, i, &b.view, scratch.data(), ss) == ARIXV_STATUS_OK);
    }
    if (oi.stage1_block_count && oi.scratch_size <= ss) {
      Bufs ob = MakeBufs(op);
      CHECK(Stage2(op, 0, &ob.view, scratch.data(), ss) ==
            ARIXV_STATUS_DEPENDENCY_INCOMPLETE);
    }
  }
  // Concurrent stages on one scratch buffer.
  {
    std::vector<Bytes> mods = ApiModules(fx);
    Bufs b = MakeBufs(p);
    CHECK(arixv_pack_reset_scratch(p.data(), p.size(), scratch.data(), ss) ==
          ARIXV_STATUS_OK);
    std::atomic<int> bad{0};
    auto run = [&](uint32_t n, bool stage1) {
      std::vector<std::thread> th;
      std::atomic<uint32_t> next{0};
      for (int t = 0; t < 4; ++t) {
        th.emplace_back([&] {
          for (uint32_t i; (i = next++) < n;) {
            const arixv_status r =
                stage1 ? Stage1(p, i, &b.view, scratch.data(), ss)
                       : Stage2(p, i, &b.view, scratch.data(), ss);
            if (r != ARIXV_STATUS_OK) ++bad;
          }
        });
      }
      for (auto& x : th) x.join();
    };
    run(info.stage1_block_count, true);
    run(info.stage2_block_count, false);
    CHECK(bad == 0);
    for (size_t i = 0; i < mods.size(); ++i) CHECK(b.data[i] == mods[i]);
  }
  // Jobs see only their own output slots (others NULL, capacity 0).
  {
    std::vector<Bytes> mods = ApiModules(fx);
    const auto mi = Modules(p, info.module_count);
    std::vector<Bytes> data(mi.size());
    for (size_t i = 0; i < mi.size(); ++i) {
      data[i].resize(static_cast<size_t>(mi[i].size));
    }
    CHECK(arixv_pack_reset_scratch(p.data(), p.size(), scratch.data(), ss) ==
          ARIXV_STATUS_OK);
    for (uint8_t stage : {uint8_t{ARIXV_PACK_STAGE_1},
                          uint8_t{ARIXV_PACK_STAGE_2}}) {
      const uint32_t n = stage == ARIXV_PACK_STAGE_1 ? info.stage1_block_count
                                                     : info.stage2_block_count;
      for (uint32_t b = 0; b < n; ++b) {
        std::vector<void*> ptrs(mi.size(), nullptr);
        std::vector<size_t> caps(mi.size(), 0);
        for (size_t i = 0; i < mi.size(); ++i) {
          if (mi[i].stage == stage && mi[i].block_index == b) {
            ptrs[i] = data[i].data();
            caps[i] = data[i].size();
          }
        }
        const arixv_pack_outputs v{sizeof v, info.module_count, ptrs.data(),
                                   caps.data()};
        CHECK((stage == ARIXV_PACK_STAGE_1
                   ? Stage1(p, b, &v, scratch.data(), ss)
                   : Stage2(p, b, &v, scratch.data(), ss)) == ARIXV_STATUS_OK);
      }
    }
    for (size_t i = 0; i < mods.size(); ++i) CHECK(data[i] == mods[i]);
  }
  // Failed stage-1 attempt, then reset and retry.
  {
    Bufs b = MakeBufs(p);
    CHECK(arixv_pack_reset_scratch(p.data(), p.size(), scratch.data(), ss) ==
          ARIXV_STATUS_OK);
    std::vector<size_t> zero(b.caps.size(), 0);
    const arixv_pack_outputs tight{sizeof tight, b.view.module_count,
                                   b.ptrs.data(), zero.data()};
    CHECK(Stage1(p, 0, &tight, scratch.data(), ss) ==
          ARIXV_STATUS_BUFFER_TOO_SMALL);
    CHECK(Stage2(p, 0, &b.view, scratch.data(), ss) ==
          ARIXV_STATUS_DEPENDENCY_INCOMPLETE);
    CHECK(arixv_pack_reset_scratch(p.data(), p.size(), scratch.data(), ss) ==
          ARIXV_STATUS_OK);
    for (uint32_t i = 0; i < info.stage1_block_count; ++i) {
      CHECK(Stage1(p, i, &b.view, scratch.data(), ss) == ARIXV_STATUS_OK);
    }
    for (uint32_t j = 0; j < info.stage2_block_count; ++j) {
      CHECK(Stage2(p, j, &b.view, scratch.data(), ss) == ARIXV_STATUS_OK);
    }
  }
  // Reset scratch rules.
  CHECK(arixv_pack_reset_scratch(p.data(), p.size(), nullptr, 1) ==
        ARIXV_STATUS_INVALID_ARGUMENT);
  CHECK(arixv_pack_reset_scratch(p.data(), p.size(), nullptr, 0) ==
        ARIXV_STATUS_INVALID_ARGUMENT);
  CHECK(arixv_pack_reset_scratch(p.data(), p.size(), scratch.data(), ss - 1) ==
        ARIXV_STATUS_BUFFER_TOO_SMALL);
}

void TestConformance(const std::vector<Bytes>& fx) {
  // Foreign, short and future-version inputs (1.0 status order).
  {
    const Bytes& m = fx[0];
    size_t cap = arixv_encode_bound(m.size(), nullptr);
    Bytes arx2(cap);
    CHECK(arixv_encode(m.data(), m.size(), arx2.data(), &cap, nullptr) ==
          ARIXV_STATUS_OK);
    arx2.resize(cap);
    arixv_pack_info info = {};
    info.struct_size = sizeof info;
    CHECK(arixv_pack_inspect(arx2.data(), arx2.size(), &info) ==
          ARIXV_STATUS_BAD_CONTAINER);
    const Bytes tiny = {'A', 'R', 'X'};
    CHECK(arixv_pack_inspect(tiny.data(), tiny.size(), &info) ==
          ARIXV_STATUS_BAD_CONTAINER);
    const Bytes magic = {'A', 'R', 'X', 'P'};
    CHECK(arixv_pack_inspect(magic.data(), magic.size(), &info) ==
          ARIXV_STATUS_TRUNCATED);
    const Bytes future = {'A', 'R', 'X', 'P', 0x99};
    CHECK(arixv_pack_inspect(future.data(), future.size(), &info) ==
          ARIXV_STATUS_UNSUPPORTED_FORMAT);
    CHECK(arixv_status_string(ARIXV_STATUS_DEPENDENCY_INCOMPLETE) !=
          std::string("unknown status"));
  }
  std::vector<Bytes> mods;
  for (const Bytes& m : fx) mods.push_back(m);
  for (const Bytes& m : fx) {
    if (Renumberable(m)) mods.push_back(Renumber(m, 9));
  }
  mods.push_back(HeaderOnly());
  mods.push_back(HeaderOnly());
  std::vector<const Bytes*> ms;
  std::vector<size_t> sizes;
  for (const Bytes& m : mods) {
    ms.push_back(&m);
    sizes.push_back(m.size());
  }
  const Bytes p = MustEncode(ms, Par(4));
  MustRoundTrip(ms, p);
  const uint32_t n = static_cast<uint32_t>(ms.size());
  CHECK(p.size() <= arixv_pack_encode_bound(sizes.data(), n, nullptr));
  arixv_pack_info info = Inspect(p);
  CHECK(info.stage1_block_count > 0);
  const size_t hl = pk::HeaderBytes(p.data(), p.size());
  CHECK(hl > 8);
  // Varints: non-minimal and overflowing encodings are malformed; a cut
  // inside one is truncated.
  {
    CHECK(p[8] < 0x80);  // module_count fits one byte here
    Bytes t(p.begin(), p.begin() + 8);
    t.push_back(static_cast<uint8_t>(p[8] | 0x80));
    t.push_back(0x00);
    t.insert(t.end(), p.begin() + 9, p.end());
    Resign(t, hl + 1);
    CHECK(arixv_pack_inspect(t.data(), t.size(), &info) ==
          ARIXV_STATUS_BAD_CONTAINER);
    Bytes o(p.begin(), p.begin() + 8);
    for (int i = 0; i < 10; ++i) o.push_back(0xff);
    o.push_back(0x01);
    o.insert(o.end(), p.begin() + 9, p.end());
    CHECK(arixv_pack_inspect(o.data(), o.size(), &info) ==
          ARIXV_STATUS_BAD_CONTAINER);
    const Bytes cut(p.begin(), p.begin() + 9);
    CHECK(arixv_pack_inspect(cut.data(), cut.size(), &info) ==
          ARIXV_STATUS_TRUNCATED);
    // Header checksum, reserved byte and flag bits.
    Bytes c = p;
    c[hl - 1] ^= 1;
    CHECK(arixv_pack_inspect(c.data(), c.size(), &info) ==
          ARIXV_STATUS_BAD_CONTAINER);
    for (size_t at : {size_t{5}, size_t{6}, size_t{7}}) {
      Bytes r = p;
      r[at] |= 0x80;
      Resign(r, hl);
      CHECK(arixv_pack_inspect(r.data(), r.size(), &info) ==
            ARIXV_STATUS_BAD_CONTAINER);
    }
    Bytes trail = p;
    trail.push_back(0);
    CHECK(arixv_pack_inspect(trail.data(), trail.size(), &info) ==
          ARIXV_STATUS_BAD_CONTAINER);
  }
  // Scratch-free (solid) pack: (NULL, 0) and pooled buffers accepted.
  {
    const Bytes sp = MustEncode(ms, Par(1));
    CHECK(Inspect(sp).scratch_size == 0);
    Bufs b = MakeBufs(sp);
    Bytes pool(64);
    CHECK(arixv_pack_reset_scratch(sp.data(), sp.size(), nullptr, 0) ==
          ARIXV_STATUS_OK);
    CHECK(arixv_pack_reset_scratch(sp.data(), sp.size(), pool.data(),
                                   pool.size()) == ARIXV_STATUS_OK);
    CHECK(Stage2(sp, 0, &b.view, nullptr, 1) == ARIXV_STATUS_INVALID_ARGUMENT);
    CHECK(Stage2(sp, 0, &b.view, pool.data(), pool.size()) == ARIXV_STATUS_OK);
    for (size_t i = 0; i < mods.size(); ++i) CHECK(b.data[i] == mods[i]);
  }
  // Explicit coding order (header positions) and FAST_DECODE.
  {
    pk::EncodeParams rev = Par(4);
    rev.reverse_coding_order = true;
    const Bytes rp2 = MustEncode(ms, rev);
    CHECK(rp2[5] == 0);  // pack flags: explicit order
    MustRoundTrip(ms, rp2);
    pk::EncodeParams fast = Par(4);
    fast.codec_flags |= pk::kCodecFastDecode;
    const Bytes fp = MustEncode(ms, fast);
    CHECK(Inspect(fp).flags == ARIXV_PACK_INFO_FAST_DECODE);
    MustRoundTrip(ms, fp);
  }
  // Stored blocks, edge-case sets, extreme parallelism, budgets.
  {
    std::vector<Bytes> noise;
    for (int i = 0; i < 6; ++i) {
      Bytes r(3000 + 7 * i);
      for (auto& c : r) c = static_cast<uint8_t>(Rand());
      noise.push_back(r);
    }
    std::vector<const Bytes*> nm;
    std::vector<size_t> nsz;
    for (const Bytes& r : noise) {
      nm.push_back(&r);
      nsz.push_back(r.size());
    }
    pk::EncodeStats st;
    const Bytes np = MustEncode(nm, Par(4), &st);
    CHECK(st.stored_blocks > 0);
    CHECK(np.size() <= arixv_pack_encode_bound(
                           nsz.data(), static_cast<uint32_t>(nsz.size()),
                           nullptr));
    MustRoundTrip(nm, np);
    const Bytes empty;
    std::vector<const Bytes*> empties(5, &empty);
    MustRoundTrip(empties, MustEncode(empties, Par(4)));
    // 100% means no stage 1, even when every module fits a zero allowance.
    {
      pk::EncodeStats es;
      MustRoundTrip(empties, MustEncode(empties, Par(4, 100), &es));
      CHECK(es.stage1_blocks == 0);
    }
    std::vector<const Bytes*> one(1, &mods[0]);
    MustRoundTrip(one, MustEncode(one, Par(0)));
    std::vector<const Bytes*> dups(10, &mods[0]);
    MustRoundTrip(dups, MustEncode(dups, Par(4)));
    MustRoundTrip(ms, MustEncode(ms, Par(0xffffffffu)));
    for (uint32_t budget : {100u, 150u, 300u, 1000u, 100000u}) {
      pk::EncodeStats bs;
      MustRoundTrip(ms, MustEncode(ms, Par(4, budget), &bs));
      if (budget == 100) CHECK(bs.stage1_blocks == 0);
    }
  }
  // Encode argument validation.
  {
    std::vector<const void*> ptrs;
    for (const Bytes& m : mods) ptrs.push_back(m.data());
    size_t cap = arixv_pack_encode_bound(sizes.data(), n, nullptr);
    CHECK(cap > 0);
    Bytes out(cap);
    auto enc = [&](const arixv_pack_encode_options* o) {
      size_t c = out.size();
      return arixv_pack_encode(ptrs.data(), sizes.data(), n, out.data(), &c, o);
    };
    arixv_pack_encode_options o = {sizeof o, 0, 4, 0, 0};
    CHECK(enc(&o) == ARIXV_STATUS_OK);
    for (uint32_t budget : {1u, 99u, 100001u}) {
      o.latency_budget_pct = budget;
      CHECK(enc(&o) == ARIXV_STATUS_INVALID_ARGUMENT);
      CHECK(arixv_pack_encode_bound(sizes.data(), n, &o) == 0);
    }
    o = {sizeof o, 16, 4, 0, 0};  // unknown flag
    CHECK(enc(&o) == ARIXV_STATUS_INVALID_ARGUMENT);
    o = {ARIXV_PACK_ENCODE_OPTIONS_V1_SIZE - 1, 0, 4, 0, 0};
    CHECK(enc(&o) == ARIXV_STATUS_INVALID_ARGUMENT);
    size_t c = out.size();
    CHECK(arixv_pack_encode(ptrs.data(), sizes.data(), 0, out.data(), &c,
                            nullptr) == ARIXV_STATUS_INVALID_ARGUMENT);
    CHECK(arixv_pack_encode(nullptr, sizes.data(), n, out.data(), &c,
                            nullptr) == ARIXV_STATUS_INVALID_ARGUMENT);
    CHECK(arixv_pack_encode(ptrs.data(), sizes.data(), n, nullptr, &c,
                            nullptr) == ARIXV_STATUS_INVALID_ARGUMENT);
    std::vector<const void*> holes = ptrs;
    holes[0] = nullptr;
    CHECK(arixv_pack_encode(holes.data(), sizes.data(), n, out.data(), &c,
                            nullptr) == ARIXV_STATUS_INVALID_ARGUMENT);
    // BUFFER_TOO_SMALL reports the exact size and leaves out untouched.
    const size_t need = p.size();
    Bytes small(need - 1, 0x77);
    size_t sc = small.size();
    o = {sizeof o, 0, 4, 0, 0};
    CHECK(arixv_pack_encode(ptrs.data(), sizes.data(), n, small.data(), &sc,
                            &o) == ARIXV_STATUS_BUFFER_TOO_SMALL);
    CHECK(sc == need);
    for (uint8_t b : small) CHECK(b == 0x77);
    CHECK(arixv_pack_encode_bound(nullptr, n, nullptr) == 0);
    CHECK(arixv_pack_encode_bound(sizes.data(), 0, nullptr) == 0);
    const size_t huge = size_t{UINT32_MAX} + (sizeof(size_t) > 4 ? 1 : 0);
    if (sizeof(size_t) > 4) {
      CHECK(arixv_pack_encode_bound(&huge, 1, nullptr) == 0);
    }
  }
}

// The planner's integer log2 is within 2/65536 bit of floor(log2(x)*2^16).
void TestLog2Q16() {
  std::vector<uint64_t> xs = {1, 2, 3, 4, 5, 7, 8, 9, 1000, 4095, 4096, 65535,
                              65536, 1ull << 31, (1ull << 32) - 1, 1ull << 40,
                              ~0ull};
  for (int i = 0; i < 20000; ++i) {
    xs.push_back(1 + (uint64_t{Rand()} << (Rand() % 32)));
  }
  for (uint64_t x : xs) {
    const int64_t got = pk::Log2Q16(x);
    const double want = std::floor(std::log2(static_cast<double>(x)) * 65536.0);
    CHECK(std::fabs(static_cast<double>(got) - want) <= 2.0);
  }
  CHECK(pk::Log2Q16(1) == 0 && pk::Log2Q16(2) == 65536 &&
        pk::Log2Q16(1ull << 32) == (int64_t{32} << 16));
}

void TestHostile(const Bytes& p) {
  const size_t hl = pk::HeaderBytes(p.data(), p.size());
  CHECK(hl > 8);
  for (int it = 0; it < 3000; ++it) {
    Bytes t = p;
    const int muts = 1 + static_cast<int>(Rand() % 3);
    const bool header_only = it % 2 == 0;
    for (int k = 0; k < muts; ++k) {
      const size_t at = header_only ? Rand() % (hl - 8) : Rand() % t.size();
      t[at] ^= static_cast<uint8_t>(1u << (Rand() % 8));
    }
    if (header_only) Resign(t, hl);
    if (Rand() % 4 == 0) t.resize(Rand() % t.size());
    DecodeAnything(t, size_t{1} << 26);
  }
}

// Random module sets (with renumbered variants, bit flips and duplicates)
// must round-trip under random layouts; their mutated packs must decode
// safely.
void Fuzz(const std::vector<Bytes>& fx, int iters) {
  for (int it = 0; it < iters; ++it) {
    const size_t n = 1 + Rand() % 7;
    std::vector<Bytes> mods;
    for (size_t k = 0; k < n; ++k) {
      Bytes m = fx[Rand() % fx.size()];
      if (Rand() % 3 == 0 && Renumberable(m)) m = Renumber(m, Rand() % 64);
      const int flips = static_cast<int>(Rand() % 3);
      for (int f = 0; f < flips && m.size() > 4; ++f) {
        const size_t at = 4 + Rand() % (m.size() - 4);
        m[at] = static_cast<uint8_t>(m[at] ^ (1u << (Rand() % 8)));
      }
      if (Rand() % 5 == 0 && !mods.empty()) m = mods[Rand() % mods.size()];
      mods.push_back(m);
    }
    std::vector<const Bytes*> ptrs;
    for (const Bytes& m : mods) ptrs.push_back(&m);
    pk::EncodeParams p = Par(Rand() % 6, Rand() % 2 ? 0 : 100 + Rand() % 400);
    if (Rand() % 3 == 0) p.max_block_bytes = 64 + Rand() % 4096;
    if (Rand() % 4 == 0) p.codec_flags &= static_cast<uint8_t>(~pk::kCodecWarm);
    if (Rand() % 4 == 0) p.codec_flags |= pk::kCodecFastDecode;
    p.reverse_coding_order = Rand() % 4 == 0;
    p.bulk = static_cast<uint8_t>(Rand() % 3);  // off, auto, only
    p.stage1_chains = Rand() % 3;
    Bytes pack = MustEncode(ptrs, p);
    MustRoundTrip(ptrs, pack);
    const int muts = 1 + static_cast<int>(Rand() % 4);
    for (int k = 0; k < muts && !pack.empty(); ++k) {
      switch (Rand() % 3) {
        case 0: pack[Rand() % pack.size()] ^= static_cast<uint8_t>(1u << (Rand() % 8)); break;
        case 1: pack.resize(Rand() % pack.size()); break;
        case 2: pack[Rand() % pack.size()] = static_cast<uint8_t>(Rand()); break;
      }
    }
    DecodeAnything(pack, size_t{1} << 22);
  }
}

// ---- ARXP v2 (bulk) --------------------------------------------------------
namespace bk = arixv::pack::bulk;
constexpr uint32_t kNone = 0xffffffffu;

// The ID scan's fixed-word-count fast path lists exactly the positions of
// the operand walk.
void TestScanEquivalence(const std::vector<Bytes>& mods) {
  for (const Bytes& m : mods) {
    std::vector<uint32_t> a, b;
    uint32_t ma = 0, mb = 0;
    const bool oa = bk::ScanIds(m.data(), m.size(), &a, &ma);
    const bool ob = bk::ScanIdsImpl(m.data(), m.size(), &b, &mb, nullptr, false);
    CHECK(oa == ob && a == b && ma == mb);
    CHECK(std::is_sorted(a.begin(), a.end()));
    CHECK(std::adjacent_find(a.begin(), a.end()) == a.end());
  }
}

// Single-call and two-stage decode must agree on success and output.
void DecodeAgree(const Bytes& t) {
  arixv_pack_info ti = {};
  ti.struct_size = sizeof ti;
  if (arixv_pack_inspect(t.data(), t.size(), &ti) != ARIXV_STATUS_OK) return;
  if (ti.total_output_size > (1u << 22)) return;
  Bufs a = MakeBufs(t), b = MakeBufs(t);
  const arixv_status sa = arixv_pack_decode(t.data(), t.size(), &a.view, nullptr);
  Bytes sc(static_cast<size_t>(ti.scratch_size) + 7);
  void* sp = ti.scratch_size ? sc.data() + 7 : nullptr;
  const size_t ss = static_cast<size_t>(ti.scratch_size);
  arixv_status sb = arixv_pack_reset_scratch(t.data(), t.size(), sp, ss);
  for (uint32_t i = 0; sb == ARIXV_STATUS_OK && i < ti.stage1_block_count; ++i) {
    sb = Stage1(t, i, &b.view, sp, ss);
  }
  for (uint32_t j = 0; sb == ARIXV_STATUS_OK && j < ti.stage2_block_count; ++j) {
    sb = Stage2(t, j, &b.view, sp, ss);
  }
  CHECK(sb != ARIXV_STATUS_DEPENDENCY_INCOMPLETE);
  CHECK((sa == ARIXV_STATUS_OK) == (sb == ARIXV_STATUS_OK));
  if (sa == ARIXV_STATUS_OK) CHECK(a.data == b.data);
}

// Hand-built single-block v2 packs, to reach each payload check directly.
struct Crafter {
  std::vector<Bytes> mods;  // only sizes matter to the container
  std::vector<uint8_t> cmd;
  arixv::RangeEncoder rc{cmd};
  bk::Models md;
  Bytes streams;
  Bytes Finish(int extra_tail = 0) {
    rc.Flush();
    Bytes payload;
    uint64_t v = cmd.size();
    while (v >= 0x80) {
      payload.push_back(static_cast<uint8_t>(v | 0x80));
      v >>= 7;
    }
    payload.push_back(static_cast<uint8_t>(v));
    payload.insert(payload.end(), cmd.begin(), cmd.end());
    payload.insert(payload.end(), streams.begin(), streams.end());
    for (int i = 0; i < extra_tail; ++i) payload.push_back(0);
    std::vector<pk::ModuleView> views;
    std::vector<uint32_t> all;
    for (uint32_t k = 0; k < mods.size(); ++k) {
      views.push_back({mods[k].data(), mods[k].size()});
      all.push_back(k);
    }
    Bytes out;
    pk::WriteContainer(pk::kVersionBulk, 0, views.data(), views.size(), {all},
                       0, {payload}, {0}, &out);
    return out;
  }
};

Bytes Arx2Encode(const Bytes& m) {
  size_t n = arixv_encode_bound(m.size(), nullptr);
  Bytes out(n);
  CHECK(arixv_encode(m.data(), m.size(), out.data(), &n, nullptr) ==
        ARIXV_STATUS_OK);
  out.resize(n);
  return out;
}

arixv_status DecodeStatus(const Bytes& pack) {
  Bufs b = MakeBufs(pack);
  const arixv_status st =
      arixv_pack_decode(pack.data(), pack.size(), &b.view, nullptr);
  DecodeAgree(pack);
  return st;
}

void TestBulkMalformed(const std::vector<Bytes>& fx) {
  // A small framed SPIR-V module (ShaderLike is deliberately loose).
  Bytes a;
  for (const Bytes& m : fx) {
    std::vector<uint32_t> ids;
    uint32_t mx = 0;
    if (m.size() >= 200 && bk::ScanIds(m.data(), m.size(), &ids, &mx) &&
        mx >= 8 && (a.empty() || m.size() < a.size())) {
      a = m;
    }
  }
  CHECK(!a.empty());
  const uint32_t w = static_cast<uint32_t>(a.size() / 4 - 5);
  const Bytes a2 = Arx2Encode(a);
  // Member 0: ARX2 stream of `a`; member 1: delta from member 0, with the
  // copy-span fields given (`len`, `src_delta`, `patch_off`).
  struct Delta {
    uint32_t nb = 1, dist = 1, len = 0, src_delta = 0, patch_off = kNone;
    bool remap = false;
    uint32_t run_skip = 0, run_count = 1;
    bool literal = false;
  };
  auto craft = [&](const Delta& d, const Bytes& m0, int extra_tail = 0,
                   uint32_t m1_size = 0) {
    Crafter c;
    c.mods = {m0, Bytes(m1_size ? m1_size : a.size())};
    c.rc.EncodeBit(c.md.has_residual, 0);
    if (m0.size() >= 20 && m0.size() % 4 == 0) c.rc.EncodeBit(c.md.delta, 0);
    const Bytes s0 = Arx2Encode(m0);
    bk::EncGamma(c.rc, c.md.arx2_len, static_cast<uint32_t>(s0.size()));
    c.streams = s0;
    c.rc.EncodeBit(c.md.dup, 0);
    c.rc.EncodeBit(c.md.delta, 1);
    bk::EncGamma(c.rc, c.md.num_bases, d.nb);
    for (uint32_t b = 0; b < d.nb; ++b) bk::EncGamma(c.rc, c.md.base_dist, d.dist);
    c.rc.EncodeBit(c.md.same_hdr, 1);
    bk::EncFull(c.rc, c.md.bound_delta, 0);
    for (uint32_t b = 0; b < d.nb; ++b) {
      c.rc.EncodeBit(c.md.uses_remap, d.remap ? 1 : 0);
      if (!d.remap) continue;
      bk::EncU32(c.rc, c.md.num_runs, 1);
      bk::EncU32(c.rc, c.md.run_skip, d.run_skip);
      bk::EncGamma(c.rc, c.md.run_count, d.run_count);
      bk::EncFull(c.rc, c.md.run_ddelta, bk::ZigZag(5));
      bk::EncU32(c.rc, c.md.num_overrides, 0);
    }
    c.rc.EncodeBit(c.md.span_is_copy[0], d.literal ? 0 : 1);
    if (d.literal) {
      bk::EncGamma(c.rc, c.md.span_len[0], w);
      return c.Finish(extra_tail);
    }
    if (d.nb > 1) c.rc.EncodeBit(c.md.switch_base, 0);
    bk::EncGamma(c.rc, c.md.span_len[1], d.len ? d.len : w);
    c.rc.EncodeBit(c.md.src_is_expected, d.src_delta == 0 ? 1 : 0);
    if (d.src_delta) {
      bk::EncFull(c.rc, c.md.src_delta,
                  bk::ZigZag(static_cast<int32_t>(d.src_delta)));
    }
    c.rc.EncodeBit(c.md.has_patches, d.patch_off != kNone ? 1 : 0);
    if (d.patch_off != kNone) {
      bk::EncGamma(c.rc, c.md.num_patches, 1);
      bk::EncU32(c.rc, c.md.patch_skip, d.patch_off);
      c.rc.EncodeBit(c.md.patch_same_delta, 0);
      bk::EncFull(c.rc, c.md.patch_delta, bk::ZigZag(1));
    }
    return c.Finish(extra_tail);
  };
  // The well-formed baseline decodes to two copies of `a`.
  {
    const Bytes p = craft(Delta{}, a);
    Bufs b = MakeBufs(p);
    const arixv_status st0 = arixv_pack_decode(p.data(), p.size(), &b.view, nullptr);
    CHECK(st0 == ARIXV_STATUS_OK);
    CHECK(b.data[0] == a && b.data[1] == a);
    DecodeAgree(p);
    // A patch adds its delta to one word.
    Delta d;
    d.patch_off = 3;
    const Bytes pp = craft(d, a);
    Bufs pb = MakeBufs(pp);
    CHECK(arixv_pack_decode(pp.data(), pp.size(), &pb.view, nullptr) ==
          ARIXV_STATUS_OK);
    CHECK(pb.data[1] != a && Word(pb.data[1], 20 + 12) == Word(a, 32) + 1);
    // A remap run shifts the IDs it covers.
    Delta r;
    r.remap = true;
    r.run_skip = 0;
    r.run_count = 3;
    const Bytes rp = craft(r, a);
    CHECK(DecodeStatus(rp) == ARIXV_STATUS_OK);
  }
  const arixv_status bad = ARIXV_STATUS_BAD_CONTAINER;
  {
    Delta d;
    d.len = w + 1;  // past the target
    CHECK(DecodeStatus(craft(d, a)) == bad);
    d = Delta{};
    d.src_delta = 1;  // past the base
    CHECK(DecodeStatus(craft(d, a)) == bad);
    d = Delta{};
    d.src_delta = static_cast<uint32_t>(-5);  // wraps below 0
    CHECK(DecodeStatus(craft(d, a)) == bad);
    d = Delta{};
    d.dist = 2;  // no member before member 0
    CHECK(DecodeStatus(craft(d, a)) == bad);
    d = Delta{};
    d.nb = 2;  // more bases than earlier members
    CHECK(DecodeStatus(craft(d, a)) == bad);
    d = Delta{};
    d.nb = bk::kMaxBases + 1;
    CHECK(DecodeStatus(craft(d, a)) == bad);
    d = Delta{};
    d.patch_off = w;  // outside the span
    CHECK(DecodeStatus(craft(d, a)) == bad);
    d = Delta{};
    d.remap = true;
    d.run_skip = 1u << 18;  // past the base's remap table
    CHECK(DecodeStatus(craft(d, a)) == bad);
    d = Delta{};
    d.literal = true;  // no residual
    CHECK(DecodeStatus(craft(d, a)) == bad);
    // Trailing payload bytes.
    CHECK(DecodeStatus(craft(Delta{}, a, 1)) == bad);
    // A base without ID positions (not SPIR-V).
    Bytes junk(a.size(), 0x41);
    CHECK(DecodeStatus(craft(Delta{}, junk)) == bad);
    // Delta target shorter than the copied span.
    CHECK(DecodeStatus(craft(Delta{}, a, 0, 24)) == bad);
  }
  // Duplicate of a different size; residual larger than the block.
  {
    Crafter c;
    c.mods = {a, Bytes(a.size() + 4)};
    c.rc.EncodeBit(c.md.has_residual, 0);
    c.rc.EncodeBit(c.md.delta, 0);
    bk::EncGamma(c.rc, c.md.arx2_len, static_cast<uint32_t>(a2.size()));
    c.streams = a2;
    c.rc.EncodeBit(c.md.dup, 1);
    bk::EncGamma(c.rc, c.md.dup_dist, 1);
    CHECK(DecodeStatus(c.Finish()) == bad);
  }
  {
    Crafter c;
    c.mods = {a};
    c.rc.EncodeBit(c.md.has_residual, 1);
    bk::EncGamma(c.rc, c.md.residual_words, static_cast<uint32_t>(a.size()));
    bk::EncGamma(c.rc, c.md.residual_len, 10);
    c.streams.assign(10, 0);
    CHECK(DecodeStatus(c.Finish()) == bad);
  }
  // ARX2 stream length beyond the payload.
  {
    Crafter c;
    c.mods = {a};
    c.rc.EncodeBit(c.md.has_residual, 0);
    c.rc.EncodeBit(c.md.delta, 0);
    bk::EncGamma(c.rc, c.md.arx2_len, static_cast<uint32_t>(a2.size() + 1));
    c.streams = a2;
    CHECK(DecodeStatus(c.Finish()) == ARIXV_STATUS_TRUNCATED);
  }
}

// Public version policy. v1 is the locked format and v2 is provisional, so
// only the selection rule is asserted for v2, never its exact bytes: the
// default (NULL options, zeroed flags, or the explicit BULK spelling) emits
// the smaller of the forced-v1 and forced-v2 packs, v2 on ties; V1 reproduces
// the internal v1 encoder; V1 combined with a v2 request is rejected by both
// the encoder and the bound.
void TestVersionPolicy(const std::vector<const Bytes*>& ms) {
  std::vector<const void*> ptrs;
  std::vector<size_t> sizes;
  for (const Bytes* m : ms) {
    ptrs.push_back(m->empty() ? nullptr : m->data());
    sizes.push_back(m->size());
  }
  const uint32_t n = static_cast<uint32_t>(ms.size());
  auto enc = [&](const arixv_pack_encode_options* o, Bytes* out) -> arixv_status {
    size_t cap = arixv_pack_encode_bound(sizes.data(), n, o);
    if (cap == 0) return ARIXV_STATUS_INVALID_ARGUMENT;
    out->assign(cap, 0);
    const arixv_status st =
        arixv_pack_encode(ptrs.data(), sizes.data(), n, out->data(), &cap, o);
    out->resize(st == ARIXV_STATUS_OK ? cap : 0);
    return st;
  };
  auto opt = [](uint32_t flags, uint32_t par) {
    return arixv_pack_encode_options{sizeof(arixv_pack_encode_options), flags,
                                     par, 0, 0};
  };
  for (uint32_t par : {0u, 1u, 4u}) {
    for (uint32_t fast : {0u, uint32_t{ARIXV_PACK_ENCODE_FAST_DECODE}}) {
      Bytes v1, v2, dflt, bulk, zero;
      const arixv_pack_encode_options o1 =
          opt(fast | ARIXV_PACK_ENCODE_V1, par);
      const arixv_pack_encode_options o2 =
          opt(fast | ARIXV_PACK_ENCODE_BULK_ONLY, par);
      const arixv_pack_encode_options od = opt(fast, par);
      const arixv_pack_encode_options ob =
          opt(fast | ARIXV_PACK_ENCODE_BULK, par);
      CHECK(enc(&o1, &v1) == ARIXV_STATUS_OK);
      CHECK(enc(&o2, &v2) == ARIXV_STATUS_OK);
      CHECK(enc(&od, &dflt) == ARIXV_STATUS_OK);
      CHECK(enc(&ob, &bulk) == ARIXV_STATUS_OK);
      CHECK(v1[4] == pk::kVersion && v2[4] == pk::kVersionBulk);
      CHECK(dflt == (v2.size() <= v1.size() ? v2 : v1));
      CHECK(bulk == dflt);  // BULK is the explicit spelling of the default
      CHECK((Inspect(v1).flags & ARIXV_PACK_INFO_FAST_DECODE) ==
            (fast ? uint32_t{ARIXV_PACK_INFO_FAST_DECODE} : 0u));
      CHECK(!(Inspect(v1).flags & ARIXV_PACK_INFO_BULK));
      CHECK(!(Inspect(v2).flags & ARIXV_PACK_INFO_FAST_DECODE));
      CHECK(Inspect(v2).flags & ARIXV_PACK_INFO_BULK);
      // Forced v1 equals the internal v1 encoder with the same parameters.
      pk::EncodeParams p = Par(par);
      if (fast) p.codec_flags |= pk::kCodecFastDecode;
      CHECK(MustEncode(ms, p) == v1);
      MustRoundTrip(ms, v1);
      MustRoundTrip(ms, dflt);
    }
  }
  // NULL options and zero-initialized options (library defaults) match the
  // default policy, as does a larger struct whose tail is zero.
  {
    Bytes by_null, by_zero, by_big, by_def, v1, v2;
    arixv_pack_encode_options zero = {};
    zero.struct_size = sizeof(zero);
    arixv_pack_encode_options def = opt(0, 0);
    CHECK(enc(nullptr, &by_null) == ARIXV_STATUS_OK);
    CHECK(enc(&zero, &by_zero) == ARIXV_STATUS_OK);
    CHECK(enc(&def, &by_def) == ARIXV_STATUS_OK);
    struct Big {
      arixv_pack_encode_options o;
      uint64_t tail[2];
    } big = {};
    big.o = def;
    big.o.struct_size = sizeof(big);
    CHECK(enc(&big.o, &by_big) == ARIXV_STATUS_OK);
    CHECK(by_null == by_zero && by_null == by_def && by_null == by_big);
    arixv_pack_encode_options o1 = opt(ARIXV_PACK_ENCODE_V1, 0);
    arixv_pack_encode_options o2 = opt(ARIXV_PACK_ENCODE_BULK_ONLY, 0);
    CHECK(enc(&o1, &v1) == ARIXV_STATUS_OK && enc(&o2, &v2) == ARIXV_STATUS_OK);
    CHECK(by_null == (v2.size() <= v1.size() ? v2 : v1));
    // A struct whose size is below the frozen prefix is still rejected.
    arixv_pack_encode_options bad = def;
    bad.struct_size = ARIXV_PACK_ENCODE_OPTIONS_V1_SIZE - 1;
    Bytes out;
    CHECK(enc(&bad, &out) == ARIXV_STATUS_INVALID_ARGUMENT);
  }
  // Conflicting targets: V1 with BULK or BULK_ONLY (in any mix, with or
  // without FAST_DECODE) is INVALID_ARGUMENT, and the bound returns 0. BULK
  // with BULK_ONLY stays valid (BULK_ONLY implies BULK) and means v2.
  for (uint32_t extra : {0u, uint32_t{ARIXV_PACK_ENCODE_FAST_DECODE}}) {
    for (uint32_t v2req :
         {uint32_t{ARIXV_PACK_ENCODE_BULK},
          uint32_t{ARIXV_PACK_ENCODE_BULK_ONLY},
          uint32_t{ARIXV_PACK_ENCODE_BULK | ARIXV_PACK_ENCODE_BULK_ONLY}}) {
      const arixv_pack_encode_options o =
          opt(extra | v2req | ARIXV_PACK_ENCODE_V1, 0);
      Bytes out(arixv_pack_encode_bound(sizes.data(), n, nullptr), 0x5a);
      size_t cap = out.size();
      CHECK(arixv_pack_encode_bound(sizes.data(), n, &o) == 0);
      CHECK(arixv_pack_encode(ptrs.data(), sizes.data(), n, out.data(), &cap,
                              &o) == ARIXV_STATUS_INVALID_ARGUMENT);
      CHECK(cap == out.size());
      for (uint8_t b : out) CHECK(b == 0x5a);
    }
  }
  {
    Bytes both, only;
    const arixv_pack_encode_options ob =
        opt(ARIXV_PACK_ENCODE_BULK | ARIXV_PACK_ENCODE_BULK_ONLY, 0);
    const arixv_pack_encode_options oo = opt(ARIXV_PACK_ENCODE_BULK_ONLY, 0);
    CHECK(enc(&ob, &both) == ARIXV_STATUS_OK && enc(&oo, &only) == ARIXV_STATUS_OK);
    CHECK(both == only && both[4] == pk::kVersionBulk);
  }
}

// Two families, each two debug variants (ShaderLikeDebug), renumbered
// copies of both and an exact copy of each. With stage-1 chains one variant
// is a stage-1 delta member of the other; stage-2 copies from it remap
// words that the full scan lists as IDs but its ID positions (§6.2) do not,
// and a stage-2 member duplicates it.
std::vector<Bytes> Stage1ChainInputs() {
  std::vector<Bytes> v;
  for (uint32_t seed : {0u, 1u}) {
    const Bytes s = ShaderLikeDebug(seed, 1);
    const Bytes x = ShaderLikeDebug(seed, 2);
    v.push_back(s);
    v.push_back(x);
    for (uint32_t d : {5u, 9u, 13u}) {
      v.push_back(Renumber(s, d));
      v.push_back(Renumber(x, d));
    }
    v.push_back(s);
    v.push_back(x);
  }
  return v;
}

// ShaderLike(seed, true) with an 8000-byte random OpSourceExtension string:
// ARX2 cannot shrink it, so a block holding only this module is stored.
Bytes NoisyShader(uint32_t seed) {
  const Bytes s = ShaderLike(seed, true);
  std::string text;
  uint64_t x = 0x9e3779b97f4a7c15ull ^ seed;
  for (int i = 0; i < 8000; ++i) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    const uint8_t c = static_cast<uint8_t>(x >> 32);
    text.push_back(static_cast<char>(c ? c : 1));  // no NUL
  }
  std::vector<uint32_t> str;
  AppendString(text, str);
  Bytes out(s.begin(), s.begin() + 20 + 4 * 2);  // after OpCapability
  AppendWord(Op(4, static_cast<uint16_t>(1 + str.size())), out);
  for (uint32_t w : str) AppendWord(w, out);
  out.insert(out.end(), s.begin() + 20 + 4 * 2, s.end());
  return out;
}

void CheckBlockProfile(const std::vector<const Bytes*>& inputs,
                       const pk::EncodeParams& params, const Bytes& expected) {
  const auto views = Views(inputs);
  std::vector<pk::bulk::BlockProfile> blocks;
  pk::EncodeStats totals;
  Bytes replay;
  CHECK(pk::bulk::Encode(views.data(), views.size(), params, &replay, &totals,
                         &blocks) == ARIXV_STATUS_OK);
  CHECK(replay == expected);
  const auto info = Inspect(replay);
  CHECK(blocks.size() == info.stage1_block_count + info.stage2_block_count);
  std::vector<uint32_t> counts(blocks.size());
  std::vector<uint64_t> raw(blocks.size());
  for (const auto& mod : Modules(replay, info.module_count)) {
    const auto index = mod.block_index +
        (mod.stage == ARIXV_PACK_STAGE_1 ? 0 : info.stage1_block_count);
    ++counts[index];
    raw[index] += mod.size;
  }
  uint64_t bytes = totals.header_bytes, patches = 0, copies = 0, residual = 0;
  for (size_t index = 0; index < blocks.size(); ++index) {
    const auto& block = blocks[index];
    const auto& stats = block.stats;
    CHECK(block.members == counts[index]);
    if (stats.stored_blocks) {
      CHECK(block.payload_bytes == raw[index]);
      CHECK(block.root_raw_bytes == 0 && stats.bulk_cmd_bytes == 0);
    } else {
      CHECK(block.root_raw_bytes + 4 * (stats.bulk_residual_words +
            stats.bulk_copied_words) + 20 * stats.bulk_delta <= raw[index]);
    }
    bytes += block.payload_bytes;
    patches += stats.bulk_patches;
    copies += stats.bulk_copied_words;
    residual += stats.bulk_residual_words;
  }
  CHECK(bytes == replay.size() && patches == totals.bulk_patches);
  CHECK(copies == totals.bulk_copied_words && residual == totals.bulk_residual_words);
}

void TestWorkPartition() {
  auto inputs = Stage1ChainInputs();
  for (uint32_t seed = 2; seed < 14; ++seed) {
    inputs.push_back(ShaderLike(seed, true));
  }
  std::vector<const Bytes*> modules;
  size_t largest = 0;
  for (const auto& input : inputs) {
    modules.push_back(&input);
    largest = std::max(largest, input.size());
  }
  for (uint32_t pct : {100u, 101u, 150u, 400u, 100000u}) {
    auto options = Bulk(8, pct);
    options.single_layout = true;
    pk::EncodeStats initial, selected;
    const auto original = MustEncode(modules, options, &initial);
    options.single_layout = false;
    const auto result = MustEncode(modules, options, &selected);
    MustRoundTrip(modules, result);
    CheckBlockProfile(modules, options, result);
    CHECK(result.size() <= original.size());
    CHECK(selected.largest_block_bytes <= 2 * initial.largest_block_bytes);
    CHECK(Inspect(result).scratch_size <= 2 * Inspect(original).scratch_size);
    if (pct == 100) CHECK(result == original);
    if (pct == 400) CHECK(result.size() < original.size());
  }
  // Force the cap below the uncut chain size, including the case where
  // a module itself cannot fit. Only singletons can exceed the cap.
  for (size_t cap : {largest, largest / 2}) {
    auto options = Bulk(8, 1000);
    options.max_block_bytes = cap;
    const auto pack = MustEncode(modules, options);
    MustRoundTrip(modules, pack);
    const auto info = Inspect(pack);
    std::vector<uint64_t> sizes(info.stage1_block_count + info.stage2_block_count);
    std::vector<uint32_t> counts(sizes.size());
    for (const auto& mod : Modules(pack, info.module_count)) {
      const auto index = mod.block_index +
          (mod.stage == ARIXV_PACK_STAGE_1 ? 0 : info.stage1_block_count);
      sizes[index] += mod.size;
      ++counts[index];
      CHECK(sizes[index] <= cap || counts[index] == 1);
    }
  }
  // Sweep overrides are independent of the requested decode width.
  auto sweep = Bulk(8, 400);
  sweep.hub_target = 0;
  sweep.stage2_target = 1;
  pk::EncodeStats stats;
  MustRoundTrip(modules, MustEncode(modules, sweep, &stats));
  CHECK(stats.stage1_blocks == 0 && stats.stage2_blocks == 1);
  sweep.hub_target = 2;
  sweep.stage1_chains = 1;
  sweep.stage2_target = 16;
  sweep.balance_stage2_work = true;
  const auto chained = MustEncode(modules, sweep, &stats);
  MustRoundTrip(modules, chained);
  CheckBlockProfile(modules, sweep, chained);
  CHECK(stats.stage1_blocks == 1 && stats.stage2_blocks > 1);
  for (bool capped : {false, true}) {
    auto params = Bulk(8, 400);
    params.single_layout = true;
    params.max_block_bytes = capped ? 2 * largest : 0;
    pk::EncodeStats before, after;
    const auto baseline = MustEncode(modules, params, &before);
    params.balance_stage2_work = true;
    const auto candidate = MustEncode(modules, params, &after);
    MustRoundTrip(modules, candidate);
    CheckBlockProfile(modules, params, candidate);
    CHECK(before.stage1_blocks && before.stage1_blocks == after.stage1_blocks);
    CHECK(before.stage1_bytes == after.stage1_bytes);
    if (capped) CHECK(after.largest_block_bytes <= params.max_block_bytes);
    else CHECK(candidate != baseline);
    std::vector<pk::bulk::BlockProfile> profile;
    const auto views = Views(modules);
    Bytes replay;
    CHECK(pk::bulk::Encode(views.data(), views.size(), params, &replay, nullptr,
                           &profile) == ARIXV_STATUS_OK);
    size_t length = 0;
    for (size_t index = 0; index < before.stage1_blocks; ++index) {
      length += profile[index].payload_bytes;
    }
    CHECK(before.header_bytes + length <= baseline.size());
    CHECK(after.header_bytes + length <= candidate.size());
    CHECK(std::memcmp(baseline.data() + before.header_bytes,
                      candidate.data() + after.header_bytes, length) == 0);
  }
}

// Regression test for the stage-1 publish mismatch
// (docs/development/pack-algorithm-next-steps.md): stage-2 blocks copied
// from stage-1 delta members with the positions of a full scan, while the
// decoder published the positions the members were decoded with. Packs
// decoded to the wrong bytes with status OK.
void TestStage1Chains() {
  const std::vector<Bytes> in = Stage1ChainInputs();
  std::vector<const Bytes*> ms;
  for (const Bytes& b : in) ms.push_back(&b);
  for (uint32_t chains : {1u, 2u}) {
    pk::EncodeParams p = Bulk(8, 400);
    p.stage1_chains = chains;
    pk::EncodeStats st;
    const Bytes pack = MustEncode(ms, p, &st);
    CHECK(st.stage1_blocks > 0 && st.stage1_blocks <= chains);
    CheckBlockProfile(ms, p, pack);
    std::vector<uint8_t> f;
    MustRoundTrip(ms, pack, &f);
#if ARIXV_PACK_FEATURES_ON
    // The layout the bug needed: a stage-1 delta member is a stage-2 base,
    // and the rule for its positions decides the output.
    CHECK(f[ft::kMemberStage1 + ft::kDelta]);
    CHECK(f[ft::kBaseShared + ft::kDelta]);
    CHECK(f[ft::kPositionsDecideShared]);
    CHECK(f[ft::kDupShared + ft::kDelta]);
#endif
  }
  // A stored stage-1 block whose module stage-2 members copy from.
  std::vector<Bytes> noisy;
  for (uint32_t seed : {0u, 1u}) {
    const Bytes n = NoisyShader(seed);
    noisy.push_back(n);
    for (uint32_t d : {3u, 6u, 9u}) noisy.push_back(Renumber(n, d));
  }
  std::vector<const Bytes*> nm;
  for (const Bytes& b : noisy) nm.push_back(&b);
  pk::EncodeStats st;
  const Bytes pack = MustEncode(nm, Bulk(4, 400), &st);
  CHECK(st.stage1_blocks > 0 && st.stored_blocks > 0);
  CheckBlockProfile(nm, Bulk(4, 400), pack);
  std::vector<uint8_t> f;
  MustRoundTrip(nm, pack, &f);
#if ARIXV_PACK_FEATURES_ON
  CHECK(f[ft::kMemberStage1 + ft::kStored]);
  CHECK(f[ft::kBaseShared + ft::kStored]);
#endif
}

// A duplicate's ID positions are the scan of its bytes, even when its
// source is a delta member whose derived positions differ (§6.2). Hand-made
// layout (our encoder never uses a duplicate as a base):
//   m0: ARX2 `a`;
//   m1: delta, a copy of m0 with one patch turning an instruction with IDs
//       into an unknown opcode, so m1 derives IDs its scan does not list;
//   m2: duplicate of m1;
//   m3: delta, a remapped (+5) copy of m2.
// Only m2's scan leaves that instruction's IDs unchanged in m3. Decoded
// directly, so the not-produced features it reaches stay unverified.
void TestDupOfDeltaBase(const std::vector<Bytes>& fx) {
  Bytes a;
  std::vector<uint32_t> scan;
  std::vector<bk::Frame> frames;
  for (const Bytes& m : fx) {
    std::vector<uint32_t> ids;
    std::vector<bk::Frame> fr;
    uint32_t mx = 0;
    if (m.size() >= 200 && bk::ScanIds(m.data(), m.size(), &ids, &mx, &fr) &&
        mx >= 8 && (a.empty() || m.size() < a.size())) {
      a = m;
      scan = ids;
      frames = fr;
    }
  }
  CHECK(!a.empty());
  const uint32_t w = static_cast<uint32_t>(a.size() / 4 - 5);
  // The first instruction with ID positions (not OpExtInstImport).
  uint32_t pf = kNone;
  for (const bk::Frame& f : frames) {
    const uint32_t op = Word(a, 20 + 4 * size_t{f.begin}) & 0xffffu;
    const auto id = std::lower_bound(scan.begin(), scan.end(), f.begin);
    if (op != 11 && id != scan.end() && *id < f.begin + f.nwords) {
      pf = f.begin;
      break;
    }
  }
  CHECK(pf != kNone);
  const uint32_t op = Word(a, 20 + 4 * size_t{pf}) & 0xffffu;
  const uint32_t delta = 0xfff0u - op;  // opcode 0xfff0: unknown, no IDs
  Bytes m1 = a;
  const uint32_t w0 = Word(a, 20 + 4 * size_t{pf}) + delta;
  std::memcpy(&m1[20 + 4 * size_t{pf}], &w0, 4);
  std::vector<uint32_t> s1;
  uint32_t s1max = 0;
  CHECK(bk::ScanIds(m1.data(), m1.size(), &s1, &s1max));
  CHECK(s1.size() < scan.size());  // derived (= scan of a) differs
  Bytes m3 = m1;
  for (uint32_t p : s1) {
    const uint32_t v = Word(m1, 20 + 4 * size_t{p}) + 5;
    std::memcpy(&m3[20 + 4 * size_t{p}], &v, 4);
  }
  CHECK(m3 != m1);
  Crafter c;
  c.mods = {a, m1, m1, m3};
  c.rc.EncodeBit(c.md.has_residual, 0);
  // m0: ARX2.
  c.rc.EncodeBit(c.md.delta, 0);
  const Bytes s0 = Arx2Encode(a);
  bk::EncGamma(c.rc, c.md.arx2_len, static_cast<uint32_t>(s0.size()));
  c.streams = s0;
  auto delta_head = [&](bool remap, uint32_t map_size) {
    c.rc.EncodeBit(c.md.dup, 0);
    c.rc.EncodeBit(c.md.delta, 1);
    bk::EncGamma(c.rc, c.md.num_bases, 1);
    bk::EncGamma(c.rc, c.md.base_dist, 1);
    c.rc.EncodeBit(c.md.same_hdr, 1);
    bk::EncFull(c.rc, c.md.bound_delta, 0);
    c.rc.EncodeBit(c.md.uses_remap, remap ? 1 : 0);
    if (remap) {
      bk::EncU32(c.rc, c.md.num_runs, 1);
      bk::EncU32(c.rc, c.md.run_skip, 0);
      bk::EncGamma(c.rc, c.md.run_count, map_size);
      bk::EncFull(c.rc, c.md.run_ddelta, bk::ZigZag(5));
      bk::EncU32(c.rc, c.md.num_overrides, 0);
    }
    c.rc.EncodeBit(c.md.span_is_copy[0], 1);
    bk::EncGamma(c.rc, c.md.span_len[1], w);
    c.rc.EncodeBit(c.md.src_is_expected, 1);
  };
  // m1: delta of m0 with the opcode patch.
  delta_head(false, 0);
  c.rc.EncodeBit(c.md.has_patches, 1);
  bk::EncGamma(c.rc, c.md.num_patches, 1);
  bk::EncU32(c.rc, c.md.patch_skip, pf);
  c.rc.EncodeBit(c.md.patch_same_delta, 0);
  bk::EncFull(c.rc, c.md.patch_delta,
              bk::ZigZag(static_cast<int32_t>(delta)));
  // m2: duplicate of m1.
  c.rc.EncodeBit(c.md.dup, 1);
  bk::EncGamma(c.rc, c.md.dup_dist, 1);
  // m3: remapped delta of m2; its map has m2's max_id + 1 entries.
  delta_head(true, s1max + 1);
  c.rc.EncodeBit(c.md.has_patches, 0);
  const Bytes pack = c.Finish();
  Bufs b = MakeBufs(pack);
  CHECK(arixv_pack_decode(pack.data(), pack.size(), &b.view, nullptr) ==
        ARIXV_STATUS_OK);
  CHECK(b.data[0] == a && b.data[1] == m1 && b.data[2] == m1);
  CHECK(b.data[3] == m3);
  DecodeAgree(pack);
}

// The §6.2 reference checks (src/pack_bulk.h) on hand-made coding
// histories: they accept the derived rule, reject a full scan where it
// differs, and skip instead of failing on bases they cannot trust.
void TestReferenceChecks(const std::vector<Bytes>& fx) {
  namespace ck = bk::check;
  using R = ck::Result;
#if ARIXV_PACK_FEATURES_ON
  CHECK(ck::kOn);  // pack_feature_gate runs every decode with the checks
#endif
  // A framed module with at least four ID positions.
  Bytes a;
  std::vector<uint32_t> scan;
  uint32_t smax = 0;
  for (const Bytes& m : fx) {
    std::vector<uint32_t> ids;
    uint32_t mx = 0;
    if (bk::ScanIds(m.data(), m.size(), &ids, &mx) && ids.size() >= 4 &&
        (a.empty() || m.size() < a.size())) {
      a = m;
      scan = ids;
      smax = mx;
    }
  }
  CHECK(!a.empty());
  const uint32_t bw = static_cast<uint32_t>(a.size() / 4 - 5);
  std::vector<uint32_t> words(a.size() / 4);
  std::memcpy(words.data(), a.data(), a.size());
  const uint8_t* body = reinterpret_cast<const uint8_t*>(words.data() + 5);
  auto max_at = [&](const std::vector<uint32_t>& ids) {
    uint32_t mx = 0;
    for (uint32_t p : ids) mx = std::max(mx, words[5 + p]);
    return mx;
  };
  auto verify = [&](const std::vector<ck::Span>& spans,
                    const std::vector<ck::Base>& bases,
                    const std::vector<uint32_t>& ids, uint32_t mx,
                    const uint8_t* b = nullptr) {
    return ck::VerifyDerived(b ? b : body, bw, spans.data(), spans.size(),
                             bases.data(), static_cast<uint32_t>(bases.size()),
                             ids.data(), static_cast<uint32_t>(ids.size()), mx);
  };
  const ck::Base whole{scan.data(), static_cast<uint32_t>(scan.size()), bw};
  // A literal span is a range scan; a copy inherits its base's positions.
  CHECK(verify({{bw, ck::kLiteral, 0}}, {}, scan, smax) == R::kOk);
  CHECK(verify({{bw, 0, 0}}, {whole}, scan, smax) == R::kOk);
  CHECK(verify({{bw, 0, 0}}, {whole}, scan, smax + 1) == R::kMismatch);
  std::vector<uint32_t> fewer(scan.begin() + 1, scan.end());
  CHECK(verify({{bw, 0, 0}}, {whole}, fewer, max_at(fewer)) == R::kMismatch);
  // A literal span from the middle of an instruction: the range walk, not
  // the full scan's positions.
  {
    std::vector<uint32_t> want;
    uint32_t mx = 0;
    if (scan[0] == 0) {
      want.push_back(0);
      mx = words[5];
    }
    bk::ScanRange(body, 1, bw - 1, &want, &mx);
    CHECK(verify({{1, 0, 0}, {bw - 1, ck::kLiteral, 0}}, {whole}, want, mx) ==
          R::kOk);
    if (want != scan) {
      CHECK(verify({{1, 0, 0}, {bw - 1, ck::kLiteral, 0}}, {whole}, scan,
                   smax) == R::kMismatch);
    }
  }
  // A base whose positions are not its scan (a delta member's): the copy
  // inherits exactly those, never the target's full scan.
  {
    std::vector<uint32_t> half;
    for (size_t i = 0; i < scan.size(); i += 2) half.push_back(scan[i]);
    const ck::Base hb{half.data(), static_cast<uint32_t>(half.size()), bw};
    CHECK(verify({{bw, 0, 0}}, {hb}, half, max_at(half)) == R::kOk);
    CHECK(verify({{bw, 0, 0}}, {hb}, scan, smax) == R::kMismatch);
    // Two slots and a source offset.
    const uint32_t cut = bw / 2;
    std::vector<uint32_t> want;
    for (uint32_t p : half) if (p < cut) want.push_back(p);
    for (uint32_t p : scan) if (p >= cut) want.push_back(p);
    CHECK(verify({{cut, 0, 0}, {bw - cut, 1, cut}}, {hb, whole}, want,
                 max_at(want)) == R::kOk);
  }
  // A word patched to kMaxMapId or more stops being an ID position.
  {
    std::vector<uint32_t> patched = words;
    patched[5 + scan[1]] = bk::kMaxMapId;
    const uint8_t* pb = reinterpret_cast<const uint8_t*>(patched.data() + 5);
    std::vector<uint32_t> want = scan;
    want.erase(want.begin() + 1);
    uint32_t mx = 0;
    for (uint32_t p : want) mx = std::max(mx, patched[5 + p]);
    CHECK(verify({{bw, 0, 0}}, {whole}, want, mx, pb) == R::kOk);
    CHECK(verify({{bw, 0, 0}}, {whole}, scan, smax, pb) == R::kMismatch);
  }
  // A history that does not tile the body, or names a bad slot or source.
  CHECK(verify({{bw - 1, ck::kLiteral, 0}}, {}, {}, 0) == R::kMismatch);
  CHECK(verify({{bw, ck::kLiteral, 0}, {1, ck::kLiteral, 0}}, {}, scan,
               smax) == R::kMismatch);
  CHECK(verify({{bw, 1, 0}}, {whole}, scan, smax) == R::kMismatch);
  CHECK(verify({{bw - 1, 0, 2}, {1, ck::kLiteral, 0}}, {whole}, scan, smax) ==
        R::kMismatch);
  // Untrusted bases: positions out of order, past the body, or in memory
  // that the member's output overwrites.
  {
    std::vector<uint32_t> swapped = scan;
    std::swap(swapped[0], swapped[1]);
    const ck::Base sb{swapped.data(), static_cast<uint32_t>(swapped.size()), bw};
    CHECK(verify({{bw, 0, 0}}, {sb}, {}, 0) == R::kSkipped);
    std::vector<uint32_t> past = scan;
    past.back() = bw;
    const ck::Base pb{past.data(), static_cast<uint32_t>(past.size()), bw};
    CHECK(verify({{bw, 0, 0}}, {pb}, {}, 0) == R::kSkipped);
    const ck::Base ab{words.data() + 5 + bw / 2, 1, bw};
    CHECK(verify({{bw, 0, 0}}, {ab}, {}, 0) == R::kSkipped);
  }
  // Non-delta members (including duplicates): the scan of their bytes.
  const uint8_t* ap = a.data();
  CHECK(ck::VerifyScanned(ap, a.size(), true, scan.data(),
                          static_cast<uint32_t>(scan.size()), smax) == R::kOk);
  CHECK(ck::VerifyScanned(ap, a.size(), true, fewer.data(),
                          static_cast<uint32_t>(fewer.size()), smax) ==
        R::kMismatch);
  CHECK(ck::VerifyScanned(ap, a.size(), true, scan.data(),
                          static_cast<uint32_t>(scan.size()), smax + 1) ==
        R::kMismatch);
  CHECK(ck::VerifyScanned(ap, a.size(), false, nullptr, 0, 0) ==
        R::kMismatch);
  const Bytes junk(a.size(), 0x41);
  CHECK(ck::VerifyScanned(junk.data(), junk.size(), false, nullptr, 0, 0) ==
        R::kOk);
  CHECK(ck::VerifyScanned(junk.data(), junk.size(), true, nullptr, 0, 0) ==
        R::kMismatch);
}

// Stage 2 against stage-1 scratch that a caller corrupted, entry by entry
// (descriptor, bytes and ID positions at the reference layout of §6.6):
// any status, but never a crash or a failed reference check. The pack has
// stage-1 delta members whose positions are not their scan.
void TestTamperedScratch() {
  const std::vector<Bytes> in = Stage1ChainInputs();
  std::vector<const Bytes*> ms;
  for (const Bytes& b : in) ms.push_back(&b);
  pk::EncodeParams p = Bulk(8, 400);
  p.stage1_chains = 1;
  const Bytes pack = MustEncode(ms, p);
  const arixv_pack_info info = Inspect(pack);
  CHECK(info.stage1_block_count > 0 && info.stage2_block_count > 0);
  const auto mi = Modules(pack, info.module_count);
  const size_t ss = static_cast<size_t>(info.scratch_size);
  // Two scratch buffers at 64-aligned addresses, where the decoder lays
  // out the slices: the clean stage-1 result, and a work copy to corrupt.
  auto aligned = [](Bytes& b) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(b.data());
    return b.data() + (((p + 63) & ~uintptr_t{63}) - p);
  };
  Bytes clean_buf(ss + 64), work_buf(ss + 64);
  uint8_t* const clean = aligned(clean_buf);
  uint8_t* const work = aligned(work_buf);
  {
    Bufs b = MakeBufs(pack);
    CHECK(arixv_pack_reset_scratch(pack.data(), pack.size(), clean, ss) ==
          ARIXV_STATUS_OK);
    for (uint32_t i = 0; i < info.stage1_block_count; ++i) {
      CHECK(Stage1(pack, i, &b.view, clean, ss) == ARIXV_STATUS_OK);
    }
  }
  // Stage 2 of every block on `work`: the number of blocks that got past
  // the record and descriptor checks, and whether all reproduced inputs.
  int reached = 0, wrong = 0;
  auto stage2_all = [&] {
    Bufs b = MakeBufs(pack);
    bool ok = true;
    for (uint32_t j = 0; j < info.stage2_block_count; ++j) {
      const arixv_status st = Stage2(pack, j, &b.view, work, ss);
      if (st != ARIXV_STATUS_DEPENDENCY_INCOMPLETE) ++reached;
      ok &= st == ARIXV_STATUS_OK;
    }
    for (size_t i = 0; ok && i < ms.size(); ++i) {
      if (mi[i].stage == ARIXV_PACK_STAGE_2 && b.data[i] != *ms[i]) ok = false;
    }
    return ok;
  };
  std::memcpy(work, clean, ss);
  CHECK(stage2_all());
  reached = 0;
  // Slice entries: a 24-byte descriptor (indexed, nids, size, max_id), the
  // bytes padded to 8, then the positions. Offsets from the aligned base.
  struct Entry {
    size_t desc, ids;
    uint32_t nids, body_words;
  };
  std::vector<Entry> entries;
  for (size_t i = 0; i < ms.size(); ++i) {
    const Bytes& m = *ms[i];
    if (mi[i].stage != ARIXV_PACK_STAGE_1 || m.size() < 20) continue;
    const uint8_t* it = std::search(clean, clean + ss, m.begin(), m.end());
    CHECK(it != clean + ss);
    const size_t at = static_cast<size_t>(it - clean);
    CHECK(at >= 24 && at % 8 == 0);
    uint32_t nids = 0;
    uint64_t size = 0;
    std::memcpy(&nids, clean + at - 20, 4);
    std::memcpy(&size, clean + at - 16, 8);
    CHECK(size == m.size() && nids >= 2);
    entries.push_back({at - 24, at + ((m.size() + 7) & ~size_t{7}), nids,
                       static_cast<uint32_t>(m.size() / 4 - 5)});
  }
  CHECK(!entries.empty());
  auto put = [&](size_t at, uint32_t v) { std::memcpy(work + at, &v, 4); };
  auto get = [&](size_t at) {
    uint32_t v;
    std::memcpy(&v, work + at, 4);
    return v;
  };
  int runs = 0;
  for (const Entry& e : entries) {
    const size_t id0 = e.ids, id1 = e.ids + 4, idl = e.ids + 4 * (e.nids - 1);
    const std::vector<std::function<void()>> edits = {
        [&] {  // out of order
          const uint32_t x = get(id0);
          put(id0, get(id1));
          put(id1, x);
        },
        [&] { put(id1, get(id0)); },          // repeated
        [&] { put(idl, 0xffffffffu); },        // past the body
        [&] { put(idl, e.body_words - 1); },   // the last word
        [&] { put(id0, get(id0) + 1); },       // shifted
        [&] { put(e.desc + 4, 0); },           // no IDs
        [&] { put(e.desc + 4, e.body_words); },  // one per body word
        [&] { put(e.desc + 16, 0); },          // max_id 0
        [&] { put(e.desc + 16, bk::kMaxMapId - 1); },
        [&] { put(e.desc, 0); },               // not indexed
        [&] {  // an ID word of the bytes
          put(e.desc + 24 + 20 + 4 * size_t{get(id0)}, 0x3ffffu);
        },
    };
    for (const auto& edit : edits) {
      std::memcpy(work, clean, ss);
      edit();
      wrong += stage2_all() ? 0 : 1;
      ++runs;
    }
    const size_t span = e.ids + 4 * size_t{e.nids} - e.desc;
    for (int r = 0; r < 200; ++r) {
      std::memcpy(work, clean, ss);
      work[e.desc + Rand() % span] ^= static_cast<uint8_t>(1 + Rand() % 255);
      wrong += stage2_all() ? 0 : 1;
      ++runs;
    }
  }
  // Most corruptions reach the block decoder, and some change the result.
  CHECK(reached > runs / 2 && wrong > 0);
}

// Targeted unit tests for the extracted post-remap span-planning helpers
// (ExtendCopySpanEdges, BridgeAndCoalesceSpans, CutDensePatchSpans) and the
// calibrated patch cost functions.
void TestSpanHelpers() {
  // 1. Calibrated patch cost monotonicity and boundaries.
  CHECK(pk::bulk::PatchPosBytesMbForTest(0) == 180);
  CHECK(pk::bulk::PatchPosBytesMbForTest(1) == 275);
  CHECK(pk::bulk::PatchPosBytesMbForTest(2) == 275);
  CHECK(pk::bulk::PatchPosBytesMbForTest(3) <
        pk::bulk::PatchPosBytesMbForTest(7));
  CHECK(pk::bulk::PatchPosBytesMbForTest(7) <
        pk::bulk::PatchPosBytesMbForTest(15));
  CHECK(pk::bulk::PatchPosBytesMbForTest(15) <
        pk::bulk::PatchPosBytesMbForTest(63));
  CHECK(pk::bulk::PatchPosBytesMbForTest(63) <
        pk::bulk::PatchPosBytesMbForTest(1024));
  CHECK(pk::bulk::PatchValBytesMbForTest(1, true) == 65);
  CHECK(pk::bulk::PatchValBytesMbForTest(1, true) <
        pk::bulk::PatchValBytesMbForTest(1, false));
  CHECK(pk::bulk::PatchValBytesMbForTest(1, false) <
        pk::bulk::PatchValBytesMbForTest(16, false));
  CHECK(pk::bulk::PatchValBytesMbForTest(16, false) <
        pk::bulk::PatchValBytesMbForTest(1000, false));
  CHECK(pk::bulk::PatchValBytesMbForTest(1000, false) <
        pk::bulk::PatchValBytesMbForTest(0x7fffffffu, false));
  CHECK(pk::bulk::PatchWorkForTest(1, true) <
        pk::bulk::PatchWorkForTest(1, false));
  CHECK(pk::bulk::PatchWorkForTest(1, false) <
        pk::bulk::PatchWorkForTest(0x10000u, false));

  // 2. ExtendCopySpanEdges: forward extension, backward true-skip tracking
  // (not hardcoded skip=1), and non-overlap clamping across adjacent spans.
  {
    // Forward extension across two 5-word frames with 1 cheap patch each.
    std::vector<uint32_t> base(14, 100), tgt = base;
    tgt[5] = 101;
    tgt[10] = 102;
    const pk::FrameSpan fr[] = {{0, 4}, {4, 5}, {9, 5}};
    const pk::bulk::SpanBaseInput b{base.data(), 14, nullptr, 0, nullptr, 0};
    pk::bulk::SpanStageOptions opts;
    opts.bpw = 500;
    opts.run_extend = true;
    const auto out = pk::bulk::RefineSpansForTest(
        tgt.data(), 14, fr, 3, &b, 1, {{0, 0, 4, 0, 0, 1}}, opts);
    CHECK(out.size() == 1);
    CHECK(out[0].tw == 0 && out[0].bw == 0 && out[0].len == 14 &&
          out[0].t_inst == 0 && out[0].t_len == 3);
  }
  {
    // Backward extension true-skip test (bpw=500 -> res_word_cost=625):
    // f0=[0..2) (2 words, res=1250) has patch delta=4 (val=800) at word 0.
    // f1=[2..22) (20 words) has patch delta=1 at word 21 (dist=0).
    // True inter-patch skip to word 0 is 20 (pos=1000 -> 1800 > 1250: reject).
    // A hardcoded skip=1 (pos=275 -> 1075 < 1250) would wrongly extend f0.
    std::vector<uint32_t> base(27, 100), tgt = base;
    tgt[0] = 104;
    tgt[21] = 101;
    const pk::FrameSpan fr[] = {{0, 2}, {2, 20}, {22, 5}};
    const pk::bulk::SpanBaseInput b{base.data(), 27, nullptr, 0, nullptr, 0};
    pk::bulk::SpanStageOptions opts;
    opts.bpw = 500;
    opts.run_extend = true;
    const auto out_far = pk::bulk::RefineSpansForTest(
        tgt.data(), 27, fr, 3, &b, 1, {{22, 22, 5, 0, 2, 1}}, opts);
    CHECK(out_far.size() == 1);
    CHECK(out_far[0].tw == 2 && out_far[0].bw == 2 && out_far[0].len == 25 &&
          out_far[0].t_inst == 1 && out_far[0].t_len == 2);

    // Control: moving the two patches adjacent (word 1 and word 2, skip=0 ->
    // 180 + 800 = 980 < 1250) extends backward into f0 as well.
    tgt = base;
    tgt[1] = 104;
    tgt[2] = 101;
    const auto out_near = pk::bulk::RefineSpansForTest(
        tgt.data(), 27, fr, 3, &b, 1, {{22, 22, 5, 0, 2, 1}}, opts);
    CHECK(out_near.size() == 1);
    CHECK(out_near[0].tw == 0 && out_near[0].bw == 0 && out_near[0].len == 27 &&
          out_near[0].t_inst == 0 && out_near[0].t_len == 3);
  }
  {
    // Non-overlap clamping between two adjacent spans on different bases.
    std::vector<uint32_t> b0(14, 10), b1(14, 10), tgt(14, 10);
    const pk::FrameSpan fr[] = {{0, 4}, {4, 3}, {7, 3}, {10, 4}};
    const pk::bulk::SpanBaseInput bs[] = {
        {b0.data(), 14, nullptr, 0, nullptr, 0},
        {b1.data(), 14, nullptr, 0, nullptr, 0},
    };
    pk::bulk::SpanStageOptions opts;
    opts.bpw = 500;
    opts.run_extend = true;
    const auto out = pk::bulk::RefineSpansForTest(
        tgt.data(), 14, fr, 4, bs, 2,
        {{0, 0, 4, 0, 0, 1}, {10, 10, 4, 1, 3, 1}}, opts);
    CHECK(out.size() == 2);
    CHECK(out[0].tw + out[0].len <= out[1].tw);
  }

  // 3. BridgeAndCoalesceSpans: touching coalesce, cheap gap bridge, expensive
  // gap reject, unequal-gap reject, and cross-slot reject.
  {
    std::vector<uint32_t> base(20, 50), tgt = base;
    const pk::FrameSpan fr[] = {{0, 4}, {4, 4}, {8, 4}, {12, 4}, {16, 4}};
    const pk::bulk::SpanBaseInput bs[] = {
        {base.data(), 20, nullptr, 0, nullptr, 0},
        {base.data(), 20, nullptr, 0, nullptr, 0},
    };
    pk::bulk::SpanStageOptions opts;
    opts.bpw = 500;
    opts.run_bridge = true;

    // Touching same-base spans coalesce.
    auto out = pk::bulk::RefineSpansForTest(
        tgt.data(), 20, fr, 5, bs, 2,
        {{0, 0, 4, 0, 0, 1}, {4, 4, 4, 0, 1, 1}}, opts);
    CHECK(out.size() == 1 && out[0].tw == 0 && out[0].len == 8 &&
          out[0].t_len == 2);

    // Equal-word gap [4..8) with 1 cheap patch bridges.
    tgt[5] = 51;
    out = pk::bulk::RefineSpansForTest(
        tgt.data(), 20, fr, 5, bs, 2,
        {{0, 0, 4, 0, 0, 1}, {8, 8, 4, 0, 2, 1}}, opts);
    CHECK(out.size() == 1 && out[0].tw == 0 && out[0].len == 12 &&
          out[0].t_len == 3);

    // Equal-word gap [4..8) with 4 huge distinct 32-bit patches does NOT bridge.
    for (uint32_t i = 0; i < 4; ++i) tgt[4 + i] = 0x10000000u * (i + 1);
    out = pk::bulk::RefineSpansForTest(
        tgt.data(), 20, fr, 5, bs, 2,
        {{0, 0, 4, 0, 0, 1}, {8, 8, 4, 0, 2, 1}}, opts);
    CHECK(out.size() == 2);

    // Unequal target vs base gap does NOT bridge even when words match.
    tgt = base;
    out = pk::bulk::RefineSpansForTest(
        tgt.data(), 20, fr, 5, bs, 2,
        {{0, 0, 4, 0, 0, 1}, {8, 10, 4, 0, 2, 1}}, opts);
    CHECK(out.size() == 2);

    // Different base slots do NOT coalesce or bridge.
    out = pk::bulk::RefineSpansForTest(
        tgt.data(), 20, fr, 5, bs, 2,
        {{0, 0, 4, 0, 0, 1}, {4, 4, 4, 1, 1, 1}}, opts);
    CHECK(out.size() == 2);
  }

  // 4. CutDensePatchSpans: interior cut, prefix/suffix/whole cuts, decoupled
  // patch state across cuts, fresh-span skip reset, and per-slot carryover.
  {
    auto fill_dense = [](std::vector<uint32_t>& tgt, uint32_t off, uint32_t n) {
      for (uint32_t i = 0; i < n; ++i) {
        tgt[off + i] = 0x11111111u * (i + 1) + 0x01020304u;
      }
    };
    pk::bulk::SpanStageOptions opts;
    opts.bpw = 500;
    opts.run_cut = true;

    // 4a. Interior cut (C -> I -> C).
    {
      std::vector<uint32_t> base(25, 10), tgt = base;
      fill_dense(tgt, 10, 5);
      const pk::FrameSpan fr[] = {{0, 10}, {10, 5}, {15, 10}};
      const pk::bulk::SpanBaseInput b{base.data(), 25, nullptr, 0, nullptr, 0};
      const auto out = pk::bulk::RefineSpansForTest(
          tgt.data(), 25, fr, 3, &b, 1, {{0, 0, 25, 0, 0, 3}}, opts);
      CHECK(out.size() == 2);
      CHECK(out[0].tw == 0 && out[0].len == 10 && out[1].tw == 15 &&
            out[1].len == 10);
    }

    // 4b. Prefix trim (P -> C), suffix trim (C -> I), whole-span cut (P -> P).
    {
      std::vector<uint32_t> base(15, 10), tgt = base;
      const pk::FrameSpan fr[] = {{0, 5}, {5, 10}};
      const pk::bulk::SpanBaseInput b{base.data(), 15, nullptr, 0, nullptr, 0};
      fill_dense(tgt, 0, 5);
      auto out = pk::bulk::RefineSpansForTest(
          tgt.data(), 15, fr, 2, &b, 1, {{0, 0, 15, 0, 0, 2}}, opts);
      CHECK(out.size() == 1 && out[0].tw == 5 && out[0].len == 10);

      tgt = base;
      fill_dense(tgt, 5, 10);
      out = pk::bulk::RefineSpansForTest(
          tgt.data(), 15, fr, 2, &b, 1, {{0, 0, 15, 0, 0, 2}}, opts);
      CHECK(out.size() == 1 && out[0].tw == 0 && out[0].len == 5);

      fill_dense(tgt, 0, 15);
      out = pk::bulk::RefineSpansForTest(
          tgt.data(), 15, fr, 2, &b, 1, {{0, 0, 15, 0, 0, 2}}, opts);
      CHECK(out.empty());
    }

    // 4c. Decoupled patch state: cut instruction f1 must NOT overwrite pdelta.
    // f0 sets pdelta=0x20000; f1 is dense and cut; f2=[15..17) (res=1250) has
    // delta=0x20000 at word 15; f3=[17..27) is clean. With decoupled pdelta,
    // f2 sees same_delta=true (180+65=245 < 1250 -> kept). If f1 contaminated
    // pdelta, f2 would pay 180+3050=3230 > 1250 and be cut.
    {
      std::vector<uint32_t> base(27, 10), tgt = base;
      tgt[9] = 10 + 0x20000u;
      fill_dense(tgt, 10, 5);
      tgt[15] = 10 + 0x20000u;
      const pk::FrameSpan fr[] = {{0, 10}, {10, 5}, {15, 2}, {17, 10}};
      const pk::bulk::SpanBaseInput b{base.data(), 27, nullptr, 0, nullptr, 0};
      const auto out = pk::bulk::RefineSpansForTest(
          tgt.data(), 27, fr, 4, &b, 1, {{0, 0, 27, 0, 0, 4}}, opts);
      CHECK(out.size() == 2);
      CHECK(out[0].tw == 0 && out[0].len == 10);
      CHECK(out[1].tw == 15 && out[1].len == 12);
    }

    // 4d. Fresh-span skip reset on I -> C: f0 patches word 0, f1=[10..15) is
    // cut, f2=[15..17) (res=1250) has delta=4 (val=800) at word 15, f3 clean.
    // Fresh skip=0 -> 180+800=980 < 1250 (kept); stale skip=14 -> 800+800=1600
    // > 1250 (would wrongly cut f2).
    {
      std::vector<uint32_t> base(27, 10), tgt = base;
      tgt[0] = 11;
      fill_dense(tgt, 10, 5);
      tgt[15] = 14;
      const pk::FrameSpan fr[] = {{0, 10}, {10, 5}, {15, 2}, {17, 10}};
      const pk::bulk::SpanBaseInput b{base.data(), 27, nullptr, 0, nullptr, 0};
      const auto out = pk::bulk::RefineSpansForTest(
          tgt.data(), 27, fr, 4, &b, 1, {{0, 0, 27, 0, 0, 4}}, opts);
      CHECK(out.size() == 2);
      CHECK(out[1].tw == 15 && out[1].len == 12);
    }

    // 4e. Per-slot pdelta carryover across separate spans of the same slot,
    // and isolation from a different base slot.
    {
      std::vector<uint32_t> b0(34, 10), b1(34, 10), tgt(34, 10);
      tgt[19] = 10 + 0x20000u;  // tail patch in span 0 (20 words -> kept)
      tgt[22] = 10 + 0x20000u;  // first word of span 1 (f2, 2 words, res=1250)
      const pk::FrameSpan fr[] = {{0, 20}, {20, 2}, {22, 2}, {24, 10}};
      const pk::bulk::SpanBaseInput bs[] = {
          {b0.data(), 34, nullptr, 0, nullptr, 0},
          {b1.data(), 34, nullptr, 0, nullptr, 0},
      };
      // Same slot (0 -> 0): carryover makes f2 cost 180+65=245 < 1250+1170 ->
      // keeps f2 (out[1].tw == 22).
      const auto same_slot = pk::bulk::RefineSpansForTest(
          tgt.data(), 34, fr, 4, bs, 2,
          {{0, 0, 20, 0, 0, 1}, {22, 22, 12, 0, 2, 2}}, opts);
      CHECK(same_slot.size() == 2 && same_slot[1].tw == 22 &&
            same_slot[1].len == 12);

      // Different slot (1 -> 0): no carryover -> f2 costs 180+3050=3230 >
      // 1250+1170=2420 -> trims f2 (out[1].tw == 24).
      const auto diff_slot = pk::bulk::RefineSpansForTest(
          tgt.data(), 34, fr, 4, bs, 2,
          {{0, 0, 20, 1, 0, 1}, {22, 22, 12, 0, 2, 2}}, opts);
      CHECK(diff_slot.size() == 2 && diff_slot[1].tw == 24 &&
            diff_slot[1].len == 10);
    }
  }
}

// Focused regression tests for ARXP v2 post-remap span planning:
//  1. Extending/bridging copy spans across consecutive literal-diff
//     instructions instead of cutting them into the ARX2 residual.
//  2. Cutting high-patch copy spans into the residual when dense patches
//     cost more than residual coding.
//  3. Shifting the copy/patch vs residual balance with latency_budget_pct.
//  4. Pruning base slots whose copy spans are all cut, and verifying
//     determinism and round trips across all internal span-plan modes.
void TestSpanPlanning(const std::vector<Bytes>& fx) {
  TestSpanHelpers();
  auto make_shader = [](const std::vector<uint32_t>& extra, uint32_t bound) {
    std::vector<uint32_t> b;
    b.insert(b.end(), {Op(17, 2), 1});
    b.push_back(Op(11, 6));
    b.push_back(1);
    AppendString("GLSL.std.450", b);
    b.insert(b.end(), {Op(14, 3), 0, 1});
    b.push_back(Op(15, 5));
    b.push_back(4);
    b.push_back(5);
    AppendString("main", b);
    b.insert(b.end(), {Op(16, 3), 5, 7});
    b.insert(b.end(), {Op(19, 2), 2});
    b.insert(b.end(), {Op(33, 3), 3, 2});
    b.insert(b.end(), {Op(22, 3), 6, 32});
    b.insert(b.end(), {Op(23, 4), 7, 6, 4});
    b.insert(b.end(), {Op(32, 4), 8, 3, 7});
    b.insert(b.end(), {Op(32, 4), 9, 1, 7});
    b.insert(b.end(), {Op(59, 4), 8, 10, 3});
    b.insert(b.end(), {Op(59, 4), 9, 11, 1});
    b.insert(b.end(), {Op(54, 5), 2, 5, 0, 3});
    b.insert(b.end(), {Op(248, 2), 14});
    b.insert(b.end(), {Op(61, 4), 7, 15, 11});
    for (uint32_t i = 0; i < 12; ++i) {
      b.insert(b.end(), {Op(129, 5), 7, 20 + i, 15, 15});  // OpFAdd prefix
    }
    b.insert(b.end(), extra.begin(), extra.end());
    for (uint32_t i = 0; i < 12; ++i) {
      b.insert(b.end(), {Op(133, 5), 7, 40 + i, 15, 20 + i});  // OpFMul suffix
    }
    b.insert(b.end(), {Op(62, 3), 10, 40});
    b.insert(b.end(), {Op(253, 1), Op(56, 1)});
    return Module(b, 0x00010300u, (8u << 16) | 11u, bound);
  };

  // 1. Extending/bridging across consecutive 1-literal-diff instructions.
  {
    std::vector<uint32_t> eb, ev;
    for (uint32_t i = 0; i < 8; ++i) {
      // OpVectorShuffle (9 words): 2 ID operands + 4 literal component indices.
      eb.insert(eb.end(), {Op(79, 9), 7, 60 + i, 15, 20 + i, 0, 1, 2, 3});
      ev.insert(ev.end(), {Op(79, 9), 7, 60 + i, 15, 20 + i, 0, 1, 2, 2});
    }
    const Bytes base = make_shader(eb, 100);
    const Bytes var = make_shader(ev, 100);
    std::vector<const Bytes*> ms = {&base, &var};
    pk::EncodeParams pl = Bulk(1);
    pl.span_plan = pk::kSpanPlanLegacy;
    pk::EncodeStats stl, sta;
    const Bytes pack_l = MustEncode(ms, pl, &stl);
    const Bytes pack_a = MustEncode(ms, Bulk(1), &sta);
    MustRoundTrip(ms, pack_l);
    MustRoundTrip(ms, pack_a);
    CheckBlockProfile(ms, Bulk(1), pack_a);
    CHECK(sta.bulk_delta == 1 && stl.bulk_delta == 1);
    CHECK(sta.bulk_residual_words < stl.bulk_residual_words);
    CHECK(sta.bulk_copied_words > stl.bulk_copied_words);
    CHECK(sta.bulk_patches > stl.bulk_patches);
  }

  // 2. Cutting dense-patch copy regions into the residual.
  {
    std::vector<uint32_t> eb, ev;
    for (uint32_t i = 0; i < 16; ++i) {
      // Same opcode & masks (SameStrict matches), but each base ID maps to
      // many conflicting large target IDs so remap cannot cover them.
      eb.insert(eb.end(), {Op(129, 5), 7, 60, 15, 20});
      ev.insert(ev.end(), {Op(129, 5), 7, 500 + 97 * i, 4000 + 131 * i,
                           9000 + 173 * i});
    }
    const Bytes base = make_shader(eb, 16000);
    const Bytes var = make_shader(ev, 16000);
    std::vector<const Bytes*> ms = {&base, &var};
    pk::EncodeParams pl = Bulk(1);
    pl.span_plan = pk::kSpanPlanLegacy;
    pk::EncodeParams ps = Bulk(1);
    ps.span_plan = pk::kSpanPlanSize;
    pk::EncodeStats stl, sts;
    const Bytes pack_l = MustEncode(ms, pl, &stl);
    const Bytes pack_s = MustEncode(ms, ps, &sts);
    MustRoundTrip(ms, pack_l);
    MustRoundTrip(ms, pack_s);
    CHECK(sts.bulk_delta == 1 && stl.bulk_delta == 1);
    CHECK(sts.bulk_patches < stl.bulk_patches);
    CHECK(sts.bulk_residual_words > stl.bulk_residual_words);
  }

  // 3. latency_budget_pct shifts the copy+patch vs residual balance.
  // Default budget (150%) and above use byte-only refinement (time_w = 0);
  // tighter budgets (< 150%) trade bytes for lower decode work.
  {
    std::vector<uint32_t> eb, ev;
    for (uint32_t i = 0; i < 16; ++i) {
      // Two distinct ~7-9 bit ID patches per 5-word instruction:
      // byte-only (budget >= 150) cuts to residual; low-latency (budget 100)
      // keeps them as copied words with patches.
      eb.insert(eb.end(), {Op(129, 5), 7, 60, 15, 20});
      ev.insert(ev.end(), {Op(129, 5), 7, 60, 70 + 7 * i, 90 + 9 * i});
    }
    const Bytes base = make_shader(eb, 400);
    const Bytes var = make_shader(ev, 400);
    std::vector<const Bytes*> ms = {&base, &var};
    pk::EncodeStats st100, st150, st200;
    const Bytes p100 = MustEncode(ms, Bulk(1, 100), &st100);
    const Bytes p150 = MustEncode(ms, Bulk(1, 150), &st150);
    const Bytes p200 = MustEncode(ms, Bulk(1, 200), &st200);
    MustRoundTrip(ms, p100);
    MustRoundTrip(ms, p150);
    MustRoundTrip(ms, p200);
    CHECK(p100 == MustEncode(ms, Bulk(1, 100)));
    CHECK(p150 == MustEncode(ms, Bulk(1, 150)));
    CHECK(p150 == p200);  // default 150% matches pure byte-cost >= 150%
    CHECK(st100.bulk_copied_words > st150.bulk_copied_words);
    CHECK(st100.bulk_residual_words < st150.bulk_residual_words);
    CHECK(st100.bulk_patches > st150.bulk_patches);
  }

  // 4. Base-slot pruning: a two-base target where one base's only span has
  // dense unremappable patches, so Cut DP drops that base's spans cleanly.
  {
    std::vector<uint32_t> e0, e1, et;
    for (uint32_t i = 0; i < 10; ++i) {
      e0.insert(e0.end(), {Op(131, 5), 7, 80 + i, 15, 20 + i});  // OpFSub
      e1.insert(e1.end(), {Op(136, 5), 7, 60, 15, 20});          // OpFDiv
      et.insert(et.end(), {Op(136, 5), 7, 500 + 97 * i, 4000 + 131 * i,
                           9000 + 173 * i});
    }
    // b0 matches prefix/suffix + e0; b1 only matches e1 (different prefix).
    const Bytes b0 = make_shader(e0, 16000);
    std::vector<uint32_t> b1_body;
    b1_body.insert(b1_body.end(), {Op(17, 2), 1});
    b1_body.insert(b1_body.end(), {Op(14, 3), 0, 1});
    b1_body.insert(b1_body.end(), {Op(19, 2), 2, Op(22, 3), 6, 32,
                                   Op(23, 4), 7, 6, 4});
    b1_body.insert(b1_body.end(), e1.begin(), e1.end());
    b1_body.insert(b1_body.end(), {Op(253, 1), Op(56, 1)});
    const Bytes b1 = Module(b1_body, 0x00010300u, (8u << 16) | 11u, 16000);
    const Bytes target = make_shader(et, 16000);
    std::vector<const Bytes*> ms = {&b0, &b1, &target};
    pk::EncodeParams ps = Bulk(1);
    ps.span_plan = pk::kSpanPlanSize;
    const Bytes pack = MustEncode(ms, ps);
    MustRoundTrip(ms, pack);
    CheckBlockProfile(ms, ps, pack);
  }

  // 4. All internal span-plan modes round-trip deterministically across
  // single-stage, two-stage, and chained layouts (including base pruning).
  const std::vector<Bytes> mods = ApiModules(fx);
  std::vector<const Bytes*> ms;
  for (const Bytes& m : mods) ms.push_back(&m);
  for (uint8_t mode : {pk::kSpanPlanAuto, pk::kSpanPlanLegacy,
                       pk::kSpanPlanSize, pk::kSpanPlanTw4,
                       pk::kSpanPlanFast, pk::kSpanPlanFastAccept}) {
    for (uint32_t par : {1u, 8u}) {
      pk::EncodeParams p = Bulk(par, 150);
      p.span_plan = mode;
      const Bytes enc = MustEncode(ms, p);
      CHECK(enc == MustEncode(ms, p));
      MustRoundTrip(ms, enc);
      CheckBlockProfile(ms, p, enc);
    }
  }
}

void TestBulk(const std::vector<Bytes>& fx) {
  TestScanEquivalence(fx);
  const std::vector<Bytes> mods = ApiModules(fx);
  TestScanEquivalence(mods);
  std::vector<const Bytes*> ms;
  std::vector<size_t> sizes;
  for (const Bytes& m : mods) {
    ms.push_back(&m);
    sizes.push_back(m.size());
  }
  const uint32_t n = static_cast<uint32_t>(ms.size());
  const size_t bound = arixv_pack_encode_bound(sizes.data(), n, nullptr);
  Bytes two_stage;
  for (uint32_t par : {1u, 2u, 4u, 8u, 0u}) {
    for (uint64_t cap : {uint64_t{0}, uint64_t{4096}}) {
      for (uint32_t budget : {0u, 100u, 400u}) {
       for (uint32_t chains : {0u, 1u, 2u}) {
        pk::EncodeParams p = Bulk(par, budget);
        p.max_block_bytes = cap;
        p.stage1_chains = chains;
        pk::EncodeStats st;
        const Bytes pack = MustEncode(ms, p, &st);
        CHECK(pack[4] == pk::kVersionBulk && st.version == pk::kVersionBulk);
        CHECK(pack[6] == 0);  // no codec flags in v2
        CHECK(pack.size() <= bound);
        if (par == 1 && cap == 0) {
          CHECK(st.stage1_blocks == 0 && st.stage2_blocks == 1);
        }
        if (budget == 100) CHECK(st.stage1_blocks == 0);
        MustRoundTrip(ms, pack);
        if (st.stage1_blocks > 0 && two_stage.empty()) two_stage = pack;
       }
      }
    }
  }
  CHECK(!two_stage.empty());
  {
    pk::EncodeStats st;
    (void)MustEncode(ms, Bulk(1), &st);
    CHECK(st.bulk_delta > 0 && st.bulk_remap_bases > 0 && st.bulk_dup > 0 &&
          st.bulk_arx2 > 0);
  }
  TestInspection(two_stage);
  TestDecodeContract(fx, two_stage);
  TestHostile(two_stage);
  // Version policy: auto emits the smaller of v1 and v2 (v2 on ties);
  // FAST_DECODE and the other options still shape the v1 candidate.
  for (uint32_t par : {1u, 4u}) {
    for (bool fast : {false, true}) {
      pk::EncodeParams p1 = Par(par);
      if (fast) p1.codec_flags |= pk::kCodecFastDecode;
      const Bytes v1 = MustEncode(ms, p1);
      pk::EncodeParams p2 = p1;
      p2.bulk = pk::kBulkOnly;
      const Bytes v2 = MustEncode(ms, p2);
      pk::EncodeParams pa = p1;
      pa.bulk = pk::kBulkAuto;
      pk::EncodeStats st;
      const Bytes au = MustEncode(ms, pa, &st);
      CHECK(au == (v2.size() <= v1.size() ? v2 : v1));
      CHECK(st.version == au[4]);
      CHECK(v1[4] == pk::kVersion && v2[4] == pk::kVersionBulk);
    }
  }
  TestVersionPolicy(ms);
  // Edge sets: stored noise, empties, one module, all duplicates, non-SPIR-V
  // and byte-swapped modules, header-only modules, many tiny modules.
  {
    std::vector<Bytes> noise;
    for (int i = 0; i < 6; ++i) {
      Bytes r(3000 + 7 * i);
      for (auto& c : r) c = static_cast<uint8_t>(Rand());
      noise.push_back(r);
    }
    std::vector<const Bytes*> nm;
    for (const Bytes& r : noise) nm.push_back(&r);
    pk::EncodeStats st;
    MustRoundTrip(nm, MustEncode(nm, Bulk(4), &st));
    CHECK(st.stored_blocks > 0);
    const Bytes empty;
    std::vector<const Bytes*> empties(5, &empty);
    MustRoundTrip(empties, MustEncode(empties, Bulk(4)));
    std::vector<const Bytes*> one(1, &mods[0]);
    MustRoundTrip(one, MustEncode(one, Bulk(0)));
    std::vector<const Bytes*> dups(10, &mods[0]);
    MustRoundTrip(dups, MustEncode(dups, Bulk(4)));
    const Bytes sw = Swapped(ShaderLike(3)), ho = HeaderOnly();
    const Bytes text = {'h', 'e', 'l', 'l', 'o'};
    std::vector<const Bytes*> odd = {&sw, &ho, &ho, &text, &mods[0], &sw};
    MustRoundTrip(odd, MustEncode(odd, Bulk(4)));
    std::vector<Bytes> tiny;
    for (uint32_t i = 0; i < 300; ++i) tiny.push_back(Renumber(ShaderLike(i % 5), i % 13));
    std::vector<const Bytes*> tm;
    for (const Bytes& t : tiny) tm.push_back(&t);
    MustRoundTrip(tm, MustEncode(tm, Bulk(16)));
    MustRoundTrip(ms, MustEncode(ms, Bulk(0xffffffffu)));
  }
  // Conformance: v2 codec flags must be 0; version 3 is unknown; a v1
  // payload under a v2 header (and the reverse) fails cleanly.
  {
    arixv_pack_info info = {};
    info.struct_size = sizeof info;
    const size_t hl = pk::HeaderBytes(two_stage.data(), two_stage.size());
    Bytes c = two_stage;
    c[6] = 1;
    Resign(c, hl);
    CHECK(arixv_pack_inspect(c.data(), c.size(), &info) ==
          ARIXV_STATUS_BAD_CONTAINER);
    Bytes v = two_stage;
    v[4] = 3;
    CHECK(arixv_pack_inspect(v.data(), v.size(), &info) ==
          ARIXV_STATUS_UNSUPPORTED_FORMAT);
    pk::EncodeParams cold = Par(4);
    cold.codec_flags = 0;
    Bytes as_v2 = MustEncode(ms, cold);
    as_v2[4] = pk::kVersionBulk;
    const size_t hl1 = [&] {
      Bytes t = as_v2;
      t[4] = pk::kVersion;
      return pk::HeaderBytes(t.data(), t.size());
    }();
    Resign(as_v2, hl1);
    CHECK(arixv_pack_inspect(as_v2.data(), as_v2.size(), &info) ==
          ARIXV_STATUS_OK);
    CHECK(DecodeStatus(as_v2) != ARIXV_STATUS_OK);
    Bytes as_v1 = two_stage;
    as_v1[4] = pk::kVersion;
    Resign(as_v1, hl);
    CHECK(DecodeStatus(as_v1) != ARIXV_STATUS_OK);
  }
  // Every byte of a small v2 pack's payloads, flipped: never a crash, and
  // both decode paths agree.
  {
    std::vector<const Bytes*> few(ms.begin(), ms.begin() + 6);
    const Bytes p = MustEncode(few, Bulk(4));
    const size_t hl = pk::HeaderBytes(p.data(), p.size());
    for (size_t at = hl; at < p.size(); ++at) {
      Bytes t = p;
      t[at] ^= static_cast<uint8_t>(1u << (at % 8));
      DecodeAgree(t);
    }
  }
  // Concurrent single-call decodes of one pack (stateless API).
  {
    std::atomic<int> bad{0};
    std::vector<std::thread> th;
    for (int t = 0; t < 4; ++t) {
      th.emplace_back([&] {
        for (int r = 0; r < 4; ++r) {
          Bufs b = MakeBufs(two_stage);
          if (arixv_pack_decode(two_stage.data(), two_stage.size(), &b.view,
                                nullptr) != ARIXV_STATUS_OK) {
            ++bad;
            continue;
          }
          for (size_t i = 0; i < mods.size(); ++i) {
            if (b.data[i] != mods[i]) ++bad;
          }
        }
      });
    }
    for (auto& x : th) x.join();
    CHECK(bad == 0);
  }
  TestBulkMalformed(fx);
  TestStage1Chains();
  TestWorkPartition();
  TestSpanPlanning(fx);
  TestDupOfDeltaBase(fx);
  TestReferenceChecks(fx);
  TestTamperedScratch();
}

// ---- ARXP v1 golden vectors (tests/golden/pack, docs/format-arxp.md) ----
// Inputs are generated deterministically from in-tree material: the decoded
// ARX2 golden modules, ShaderLike shaders and their renumbered variants, and
// a fixed xorshift stream for incompressible data. Each case's encoding must
// equal the committed file byte for byte, and the committed file must decode
// to the inputs.
struct PackGoldenCase {
  const char* file;
  // 0: ARX2 goldens; 1: variant families; 2: mixed; 3: noise; 4: bulk
  // coverage; 5: stage-1 chains (Stage1ChainInputs)
  int inputs;
  uint32_t parallelism, budget;
  bool reverse, warm, fast;
  // Expected: file size, FNV-1a 64 of the file and of the concatenated
  // inputs, module count, stage block counts, stored-block count.
  size_t size;
  uint64_t file_fnv, input_fnv;
  uint32_t modules, s1, s2, stored;
  bool bulk = false;  // ARXP v2 (EncodeParams::bulk = kBulkOnly)
  uint32_t stage1_chains = 0;  // EncodeParams::stage1_chains (v2)
};

constexpr PackGoldenCase kPackGoldens[] = {
#include "golden/pack/expected.inc"
};

std::vector<Bytes> PackGoldenInputs(int which, const std::vector<Bytes>& g) {
  std::vector<Bytes> v;
  if (which == 0) return g;
  if (which == 5) return Stage1ChainInputs();
  // g: [empty, random, bytes, minimal, swapped, rich, unknown, large]
  for (uint32_t seed = 0; seed < 4; ++seed) {
    const Bytes base = ShaderLike(seed);
    v.push_back(base);
    for (uint32_t d : {3u, 7u, 11u}) v.push_back(Renumber(base, d));
  }
  v.push_back(g[5]);
  v.push_back(g[7]);
  v.push_back(Renumber(g[5], 5));
  v.push_back(Renumber(g[7], 9));
  if (which == 1) return v;
  std::vector<Bytes> noise;
  uint64_t x = 0x9e3779b97f4a7c15ull;
  for (int i = 0; i < 4; ++i) {
    Bytes r(2000 + 64 * i);
    for (auto& c : r) {
      x ^= x << 13;
      x ^= x >> 7;
      x ^= x << 17;
      c = static_cast<uint8_t>(x >> 32);
    }
    noise.push_back(r);
  }
  if (which == 3) return noise;
  if (which == 4) {
    // Bulk coverage from the framed golden modules: renumbered variants
    // (ID remap), word edits (patches), a two-base splice, duplicates and
    // standalone members, plus one stored-worthy noise module.
    const Bytes& rich = g[5];
    const Bytes& large = g[7];
    std::vector<Bytes> b = {rich, large, Renumber(rich, 5), Renumber(large, 9)};
    Bytes edit = large;
    for (size_t at = 40; at + 4 <= edit.size(); at += 404) edit[at] ^= 0x10;
    b.push_back(edit);
    // Spliced bodies: X = rich + large and Y = shader + large share the
    // large body, so the similarity order codes them before T = rich +
    // shader, which then copies from both.
    auto splice = [](const Bytes& x, const Bytes& y) {
      Bytes s = x;
      s.insert(s.end(), y.begin() + 20, y.end());
      return s;
    };
    const Bytes shader = ShaderLike(1, true);
    b.push_back(shader);
    b.push_back(splice(rich, large));
    b.push_back(splice(shader, large));
    b.push_back(splice(rich, shader));
    b.push_back(rich);
    b.push_back(Renumber(large, 9));
    b.push_back(g[3]);
    b.push_back(g[4]);
    b.push_back(noise[0]);
    b.push_back({});
    return b;
  }
  std::vector<Bytes> m(noise.begin(), noise.begin() + 3);
  for (const Bytes& b : g) m.push_back(b);
  m.push_back(g[5]);
  m.push_back(g[5]);
  m.push_back(HeaderOnly());
  m.push_back(HeaderOnly());
  m.push_back(v[1]);
  m.push_back(v[0]);
  return m;
}

// Research-only v1 encoder choices (EncodeParams::v1_tuning,
// docs/development/arxp-v15a.md): default knobs reproduce the locked v1
// encoder; every lever writes a deterministic v1 pack with the requested
// codec flags that the unchanged decoder reproduces; per-block alternatives
// never lose to any of their single knob sets.
void TestV15aResearch(const std::vector<Bytes>& g) {
  std::vector<std::vector<Bytes>> sets;
  if (g.size() >= 8) {
    sets.push_back(PackGoldenInputs(1, g));
    sets.push_back(PackGoldenInputs(2, g));
    sets.push_back(PackGoldenInputs(4, g));
  }
  {
    std::vector<Bytes> v;
    for (uint32_t seed = 0; seed < 6; ++seed) {
      v.push_back(ShaderLike(seed, seed & 1));
      v.push_back(Renumber(ShaderLike(seed, seed & 1), 3 + seed));
    }
    v.push_back(v[2]);
    v.push_back(Swapped(ShaderLike(9)));
    sets.push_back(v);
  }
  auto enc = [](const std::vector<const Bytes*>& ms, pk::EncodeParams p,
                const pk::V1Tuning* tu) {
    p.v1_tuning = tu;
    const auto v = Views(ms);
    Bytes out, again;
    CHECK(pk::Encode(v.data(), v.size(), p, &out, nullptr) == ARIXV_STATUS_OK);
    CHECK(pk::Encode(v.data(), v.size(), p, &again, nullptr) ==
          ARIXV_STATUS_OK);
    CHECK(again == out);
    CHECK(out.size() > 7 && out[4] == pk::kVersion &&
          out[6] == p.codec_flags);
    return out;
  };
  pk::V1PlanKnobs warm_cost;
  warm_cost.cost = 1;
  pk::V1PlanKnobs cheap;
  cheap.lit_pm = 700;
  pk::V1PlanKnobs strict;
  strict.bias_q16 = 8 << 16;
  pk::V1PlanKnobs deep;
  deep.depth = 32;
  for (const auto& set : sets) {
    std::vector<const Bytes*> ms;
    for (const Bytes& b : set) ms.push_back(&b);
    for (uint32_t par : {1u, 2u, 4u, 8u}) {
      for (uint8_t codec : {pk::kCodecWarm, uint8_t{0}}) {
        pk::EncodeParams p = Par(par);
        p.codec_flags = codec;
        const Bytes prod = enc(ms, p, nullptr);
        const pk::V1Tuning defaults;
        CHECK(enc(ms, p, &defaults) == prod);
        size_t best_single = SIZE_MAX;
        for (const pk::V1PlanKnobs* k : {&warm_cost, &cheap, &strict, &deep}) {
          pk::V1Tuning tu;
          tu.plan = *k;
          const Bytes b = enc(ms, p, &tu);
          MustRoundTrip(ms, b);
          best_single = std::min(best_single, b.size());
        }
        best_single = std::min(best_single, prod.size());
        std::vector<uint32_t> wins;
        pk::V1Tuning multi;
        multi.alternatives = {warm_cost, cheap, strict, deep};
        multi.wins = &wins;
        const Bytes m = enc(ms, p, &multi);
        MustRoundTrip(ms, m);
        CHECK(m.size() <= best_single);
        for (uint32_t w : wins) CHECK(w <= multi.alternatives.size());
        for (uint8_t order : {0, 1}) {
          for (uint8_t coding : {0, 1}) {
            pk::V1Tuning tu;
            tu.order = order;
            tu.coding = coding;
            const Bytes b = enc(ms, p, &tu);
            MustRoundTrip(ms, b);
            if (!coding) CHECK(b[5] & pk::kPackImplicitOrder);
            // Grouping keeps the production block structure.
            const arixv_pack_info a = Inspect(b), q = Inspect(prod);
            CHECK(a.stage1_block_count == q.stage1_block_count);
            if (par == 1) CHECK(a.stage2_block_count == 1);
          }
        }
      }
    }
  }
}

pk::EncodeParams PackGoldenParams(const PackGoldenCase& c) {
  pk::EncodeParams p = Par(c.parallelism, c.budget);
  p.reverse_coding_order = c.reverse;
  p.codec_flags = static_cast<uint8_t>((c.warm ? pk::kCodecWarm : 0) |
                                       (c.fast ? pk::kCodecFastDecode : 0));
  if (c.bulk) p.bulk = pk::kBulkOnly;
  p.stage1_chains = c.stage1_chains;
  return p;
}

// With `write`, regenerates the files into dir/pack and prints the
// expectation table; otherwise checks every case.
void TestPackGoldens(const std::string& golden_dir, bool write) {
  const std::vector<Bytes> g = AllGoldenArx2(golden_dir);
  CHECK(g.size() == 8);
  const std::filesystem::path pack_dir =
      std::filesystem::path(golden_dir) / "pack";
  if (write) {
    std::printf(
        "    // Generated by pack_test --golden-dir tests/golden "
        "--write-pack-goldens.\n"
        "    // file, inputs, parallelism, budget, reverse, warm, fast, size, "
        "file FNV-1a,\n"
        "    // input FNV-1a, modules, stage-1 blocks, stage-2 blocks, stored "
        "blocks,\n    // bulk (ARXP v2), stage-1 chains\n");
  }
  struct {
    uint64_t delta = 0, dup = 0, arx2 = 0, multi_base = 0, remap = 0,
             patches = 0, residual = 0, stored = 0, two_stage = 0;
  } bulk_seen;
  for (const PackGoldenCase& c : kPackGoldens) {
    const std::vector<Bytes> in = PackGoldenInputs(c.inputs, g);
    std::vector<const Bytes*> ms;
    uint64_t in_fnv = 0xcbf29ce484222325ull;
    for (const Bytes& b : in) {
      ms.push_back(&b);
      in_fnv = pk::Fnv1a(b.data(), b.size(), in_fnv);
    }
    pk::EncodeStats st;
    const Bytes enc = MustEncode(ms, PackGoldenParams(c), &st);
    const arixv_pack_info info = Inspect(enc);
    if (write) {
      std::filesystem::create_directories(pack_dir);
      std::ofstream f(pack_dir / c.file, std::ios::binary);
      f.write(reinterpret_cast<const char*>(enc.data()),
              static_cast<std::streamsize>(enc.size()));
      std::printf(
          "    {\"%s\", %d, %u, %u, %s, %s, %s, %zu, 0x%016llxull, "
          "0x%016llxull, %u, %u, %u, %u, %s, %u},\n",
          c.file, c.inputs, c.parallelism, c.budget,
          c.reverse ? "true" : "false", c.warm ? "true" : "false",
          c.fast ? "true" : "false", enc.size(),
          static_cast<unsigned long long>(pk::Fnv1a(enc.data(), enc.size())),
          static_cast<unsigned long long>(in_fnv), info.module_count,
          info.stage1_block_count, info.stage2_block_count, st.stored_blocks,
          c.bulk ? "true" : "false", c.stage1_chains);
      std::fprintf(stderr,
                   "%s: v%u delta %u dup %u arx2 %u multi-base %u remap %u "
                   "patches %llu residual words %llu\n",
                   c.file, st.version, st.bulk_delta, st.bulk_dup,
                   st.bulk_arx2, st.bulk_multi_base, st.bulk_remap_bases,
                   static_cast<unsigned long long>(st.bulk_patches),
                   static_cast<unsigned long long>(st.bulk_residual_words));
      continue;
    }
    // Inputs and encoder are unchanged, and the committed file decodes.
    CHECK(in_fnv == c.input_fnv);
    Bytes file;
    CHECK(ReadFile(pack_dir / c.file, &file));
    CHECK(file.size() == c.size);
    CHECK(pk::Fnv1a(file.data(), file.size()) == c.file_fnv);
    if (enc != file) {
      std::fprintf(stderr, "golden %s: encoder output differs\n", c.file);
      CHECK(false);
    }
    CHECK(info.module_count == c.modules && info.stage1_block_count == c.s1 &&
          info.stage2_block_count == c.s2 && st.stored_blocks == c.stored);
    CHECK((file[4] == pk::kVersionBulk) == c.bulk);
    MustRoundTrip(ms, file);
    if (c.bulk) {
      bulk_seen.delta += st.bulk_delta;
      bulk_seen.dup += st.bulk_dup;
      bulk_seen.arx2 += st.bulk_arx2;
      bulk_seen.multi_base += st.bulk_multi_base;
      bulk_seen.remap += st.bulk_remap_bases;
      bulk_seen.patches += st.bulk_patches;
      bulk_seen.residual += st.bulk_residual_words;
      bulk_seen.stored += st.stored_blocks;
      bulk_seen.two_stage += info.stage1_block_count > 0;
    }
  }
  if (!write) {
    // The v2 vectors cover every member kind and command feature.
    CHECK(bulk_seen.delta && bulk_seen.dup && bulk_seen.arx2 &&
          bulk_seen.multi_base && bulk_seen.remap && bulk_seen.patches &&
          bulk_seen.residual && bulk_seen.stored && bulk_seen.two_stage);
    std::printf("pack_test: %zu ARXP golden vectors ok\n",
                sizeof(kPackGoldens) / sizeof(kPackGoldens[0]));
  }
}

#if ARIXV_PACK_FEATURES_ON
// ---- Format-feature gate (docs/development/pack-feature-coverage.md) -----
// Every v2 format feature must have round-tripped somewhere in this suite,
// except the ones listed here with the reason. The lists are checked too:
// a listed feature that shows up means the list is out of date.
struct Excluded {
  uint32_t feature;
  const char* why;
};

// Layouts the format rules out (the decoder rejects or never reaches them).
const Excluded kImpossible[] = {
    {ft::kBaseInBlock + ft::kEmpty, "an empty member's scan fails (§6.2)"},
    {ft::kBaseShared + ft::kEmpty, "an empty member's scan fails (§6.2)"},
    {ft::kDupInBlock + ft::kEmpty, "an empty member is never coded (§6.3)"},
    {ft::kDupShared + ft::kEmpty, "an empty member is never coded (§6.3)"},
    {ft::kBaseInBlock + ft::kStored, "a stored block has no commands"},
    {ft::kDupInBlock + ft::kStored, "a stored block has no commands"},
};

// Valid layouts that our encoder never emits. The decoder must still get
// them right, but only hostile-decode fuzzing exercises them.
const Excluded kNotProduced[] = {
    {ft::kMemberStage1 + ft::kEmpty,
     "stage 1 holds only most-copied-from modules, which scan"},
    {ft::kMemberStage1 + ft::kDup,
     "an exact duplicate stays out of the similarity forest, so nothing "
     "copies from it and it is never a stage-1 module"},
    {ft::kBaseInBlock + ft::kDup,
     "the encoder offers a duplicate's source as the base, not the duplicate"},
    {ft::kBaseShared + ft::kDup, "stage 1 has no duplicates"},
    {ft::kDupInBlock + ft::kDup,
     "duplicates always name the first occurrence"},
    {ft::kDupShared + ft::kDup, "stage 1 has no duplicates"},
    {ft::kRepeatedBase, "the planner gives each base one slot"},
};

void CheckFeatureGate() {
  std::vector<uint8_t> excluded(ft::kCount, 0);
  int bad = 0;
  for (const Excluded& e : kImpossible) excluded[e.feature] = 1;
  for (const Excluded& e : kNotProduced) excluded[e.feature] = 2;
  uint32_t covered = 0;
  for (uint32_t f = 0; f < ft::kCount; ++f) {
    if (g_verified[f] && excluded[f]) {
      std::fprintf(stderr, "feature gate: %s round-tripped but is listed as %s\n",
                   ft::Name(f),
                   excluded[f] == 1 ? "impossible" : "not produced");
      ++bad;
    } else if (!g_verified[f] && !excluded[f]) {
      std::fprintf(stderr, "feature gate: %s never round-tripped\n",
                   ft::Name(f));
      ++bad;
    }
    covered += g_verified[f];
  }
  CHECK(bad == 0);
  std::printf("pack_test: feature gate ok (%u of %u v2 features covered)\n",
              covered, static_cast<uint32_t>(ft::kCount));
}
#endif

}  // namespace

int main(int argc, char** argv) {
  std::string golden_dir;
  int fuzz_iters = 200;
  bool write_pack_goldens = false;
  std::string scan_list;  // optional: check the ID scan on a module list
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--golden-dir" && i + 1 < argc) golden_dir = argv[++i];
    else if (a == "--write-pack-goldens") write_pack_goldens = true;
    else if (a == "--fuzz-iters" && i + 1 < argc) fuzz_iters = std::atoi(argv[++i]);
    else if (a == "--scan-list" && i + 1 < argc) scan_list = argv[++i];
  }
  if (!scan_list.empty()) {
    std::ifstream list(scan_list);
    std::vector<Bytes> mods;
    for (std::string line; std::getline(list, line);) {
      if (line.empty()) continue;
      mods.emplace_back();
      CHECK(ReadFile(line, &mods.back()));
    }
    TestScanEquivalence(mods);
    std::printf("pack_test: ID scan fast path ok on %zu modules\n",
                mods.size());
    return 0;
  }
  if (write_pack_goldens) {
    CHECK(!golden_dir.empty());
    TestPackGoldens(golden_dir, true);
    return 0;
  }
  std::vector<Bytes> fx;
  for (const Bytes& m : AllGoldenArx2(golden_dir)) {
    if (arixv::IsSpirvModelEligible(m.data(), m.size())) fx.push_back(m);
  }
  if (!golden_dir.empty()) CHECK(fx.size() >= 4);
  fx.push_back(ShaderLike(0));
  fx.push_back(ShaderLike(1));
  fx.push_back(ShaderLike(2));
  fx.push_back(Swapped(ShaderLike(4)));
  std::printf("pack_test: %zu fixture modules\n", fx.size());

  Bytes two_stage;
  TestLayouts(fx, &two_stage);
  TestInspection(two_stage);
  TestDecodeContract(fx, two_stage);
  TestConformance(fx);
  TestLog2Q16();
  TestHostile(two_stage);
  TestBulk(fx);
  if (!golden_dir.empty()) TestPackGoldens(golden_dir, false);
  TestV15aResearch(AllGoldenArx2(golden_dir));
  Fuzz(fx, fuzz_iters);
#if ARIXV_PACK_FEATURES_ON
  CheckFeatureGate();
#endif
  std::printf("pack_test: ok (%d fuzz iterations)\n", fuzz_iters);
  return 0;
}
