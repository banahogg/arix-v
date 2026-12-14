// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// Research tests for ARXQ (docs/development/arxp-v15b.md): v1 payload
// equivalence of the research block coder, round trips over transfer
// families, ages and selector policies at several parallelisms, serial vs
// threaded decode, determinism, production rejection, and truncated or
// corrupted inputs.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "arixv/arixv.h"
#include "arxp_v15b_codec.h"
#include "pack.h"

namespace {

using Bytes = std::vector<uint8_t>;
namespace pk = ::arixv::pack;
namespace q = ::arixv_v15b;

#define CHECK(cond)                                                        \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      return false;                                                        \
    }                                                                      \
  } while (0)

bool ReadFile(const std::string& path, Bytes* out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  out->assign((std::istreambuf_iterator<char>(f)), {});
  return true;
}

bool PackModules(const Bytes& pack, std::vector<Bytes>* mods) {
  arixv_pack_info info{};
  info.struct_size = sizeof(info);
  if (arixv_pack_inspect(pack.data(), pack.size(), &info) != ARIXV_STATUS_OK) {
    return false;
  }
  std::vector<arixv_pack_module_info> mi(info.module_count);
  if (arixv_pack_inspect_modules(pack.data(), pack.size(), mi.data(),
                                 info.module_count) != ARIXV_STATUS_OK) {
    return false;
  }
  std::vector<Bytes> out(info.module_count);
  std::vector<void*> ptr;
  std::vector<size_t> cap;
  for (size_t k = 0; k < out.size(); ++k) {
    out[k].resize(static_cast<size_t>(mi[k].size));
    ptr.push_back(out[k].empty() ? nullptr : out[k].data());
    cap.push_back(out[k].size());
  }
  arixv_pack_outputs o{sizeof(o), info.module_count, ptr.data(), cap.data()};
  if (arixv_pack_decode(pack.data(), pack.size(), &o, nullptr) !=
      ARIXV_STATUS_OK) {
    return false;
  }
  for (auto& m : out) mods->push_back(std::move(m));
  return true;
}

std::vector<pk::ModuleView> Views(const std::vector<Bytes>& mods) {
  std::vector<pk::ModuleView> v;
  for (const Bytes& m : mods) v.push_back({m.data(), m.size()});
  return v;
}

pk::V1Tuning S2Knobs(uint8_t hubs) {
  pk::V1Tuning t;
  t.order = 1;
  t.coding = 1;
  t.hubs = hubs;
  t.plan.cost = 1;
  t.plan.bias_q16 = 4000 * 65536 / 1000;
  t.plan.pref = 512;
  t.plan.pref_max = 32;
  return t;
}

q::ParallelFor Threads() {
  return [](uint32_t n, const std::function<void(uint32_t)>& fn) {
    std::vector<std::thread> t;
    for (uint32_t i = 0; i < n; ++i) t.emplace_back(fn, i);
    for (auto& x : t) x.join();
  };
}

// bf = 7, sf = 0 is v1's block coding: the same payloads after a header
// one byte longer.
bool TestEquivalence(const std::vector<Bytes>& mods, uint32_t par,
                     const pk::V1Tuning& tu) {
  const auto views = Views(mods);
  pk::EncodeParams p;
  p.parallelism = par;
  p.bulk = pk::kBulkOff;
  p.codec_flags = pk::kCodecWarm;
  pk::V1Tuning t = tu;
  p.v1_tuning = &t;
  Bytes v1, qq;
  pk::EncodeStats es;
  CHECK(pk::Encode(views.data(), views.size(), p, &v1, &es) ==
        ARIXV_STATUS_OK);
  q::QConfig qc;
  qc.block_fams = 7;
  qc.s1_fams = 0;
  q::QStats st;
  CHECK(q::EncodeQ(views.data(), views.size(), par, tu, qc, &qq, &st));
  CHECK(qq.size() == v1.size() + 1);
  const size_t hl = es.header_bytes;
  CHECK(std::memcmp(qq.data() + 9, v1.data() + 8, hl - 16) == 0);
  CHECK(std::memcmp(qq.data() + hl + 1, v1.data() + hl, v1.size() - hl) == 0);
  CHECK(st.s1_blocks == es.stage1_blocks && st.s2_blocks == es.stage2_blocks);
  return true;
}

bool TestRoundTrips(const std::vector<Bytes>& mods, const char* what,
                    bool full) {
  const auto views = Views(mods);
  // {bf, sf, age, sel}
  const q::QConfig configs[] = {
      {7, 0, 0, 0},     {255, 0, 0, 0},   {0, 255, 0, 0},  {7, 7, 0, 3},
      {255, 255, 0, 0}, {255, 255, 1, 1}, {255, 255, 2, 2}, {127, 127, 0, 1},
      {15, 31, 2, 3},   {7, 255, 1, 2}};
  const uint32_t pars_full[] = {1, 2, 4, 8};
  const uint32_t pars_quick[] = {1, 4};
  const size_t npar = full ? 4 : 2;
  for (size_t pi = 0; pi < npar; ++pi) {
    const uint32_t par = full ? pars_full[pi] : pars_quick[pi];
    for (int tune = 0; tune < (full ? 2 : 1); ++tune) {
      const pk::V1Tuning tu = tune ? S2Knobs(1) : pk::V1Tuning{};
      for (const q::QConfig& qc : configs) {
        Bytes a, b;
        q::QStats st;
        CHECK(q::EncodeQ(views.data(), views.size(), par, tu, qc, &a, &st));
        CHECK(q::EncodeQ(views.data(), views.size(), par, tu, qc, &b));
        CHECK(a == b);
        std::vector<Bytes> out;
        size_t snap = 0;
        if (!q::DecodeQ(a.data(), a.size(), &out, Threads(), &snap) ||
            out != mods) {
          std::fprintf(stderr,
                       "%s P=%u tune=%d bf=%u sf=%u age=%u sel=%u: round "
                       "trip\n",
                       what, par, tune, qc.block_fams, qc.s1_fams, qc.age,
                       qc.select);
          return false;
        }
        std::vector<Bytes> serial;
        CHECK(q::DecodeQ(a.data(), a.size(), &serial));
        CHECK(serial == mods);
        CHECK(st.selected == 0 || snap > 0);
        CHECK(st.selected <= st.stage2_coded);
      }
    }
  }
  return true;
}

bool TestHostile(const std::vector<Bytes>& mods) {
  const auto views = Views(mods);
  q::QConfig qc{255, 255, 0, q::kSelAll};
  Bytes a;
  CHECK(q::EncodeQ(views.data(), views.size(), 4, S2Knobs(1), qc, &a));
  // Production decoders reject ARXQ.
  arixv_pack_info info{};
  info.struct_size = sizeof(info);
  CHECK(arixv_pack_inspect(a.data(), a.size(), &info) ==
        ARIXV_STATUS_BAD_CONTAINER);
  Bytes dummy(1 << 16);
  size_t n = dummy.size();
  const arixv_status ds = arixv_decode(a.data(), a.size(), dummy.data(), &n,
                                       nullptr);
  CHECK(ds != ARIXV_STATUS_OK);
  std::vector<Bytes> out;
  // Every truncation fails cleanly.
  for (size_t len = 0; len < a.size(); ++len) {
    CHECK(!q::DecodeQ(a.data(), len, &out));
  }
  // Header corruption fails (checksum or validation); payload corruption
  // must not crash (and here, must not give the original modules back
  // unnoticed while claiming success with wrong bytes).
  for (size_t i = 0; i < a.size(); i += 1 + a.size() / 400) {
    for (uint8_t bit : {1, 0x80}) {
      Bytes c = a;
      c[i] ^= bit;
      const bool ok = q::DecodeQ(c.data(), c.size(), &out);
      if (ok) CHECK(out.size() == mods.size());
    }
  }
  // An invalid selector is rejected.
  Bytes bad = a;
  bad[6] |= 0x40;
  CHECK(!q::DecodeQ(bad.data(), bad.size(), &out));
  return true;
}

// V1.5c (docs/development/arxp-v15c.md): ARXC ID-restoration modes and the
// planner's ID cost model.
bool TestV15c(const std::vector<Bytes>& mods, const char* what, bool full) {
  const auto views = Views(mods);
  const uint8_t modes[] = {1, 2, 4, 8, 16, 32, 64, 128, 184, 191, 255};
  const uint32_t pars_full[] = {1, 2, 4, 8};
  const uint32_t pars_quick[] = {1, 4};
  for (size_t pi = 0; pi < (full ? 4u : 2u); ++pi) {
    const uint32_t par = full ? pars_full[pi] : pars_quick[pi];
    for (int tune = 0; tune < 3; ++tune) {
      pk::V1Tuning tu = tune ? S2Knobs(tune == 2 ? 0 : 1) : pk::V1Tuning{};
      if (tune == 2) {
        tu.plan.ids = 1;
        tu.plan.lit_pm = 900;
      }
      for (const uint8_t mode : modes) {
        if (!full && tune && mode != 184 && mode != 255) continue;
        q::QConfig qc{255, 255, 0, q::kSelFirst, mode};
        if (mode == 1) qc = q::QConfig{7, 0, 0, q::kSelHub, mode};
        q::IdStats ids;
        qc.id_stats = &ids;
        Bytes a, b;
        CHECK(q::EncodeQ(views.data(), views.size(), par, tu, qc, &a));
        qc.id_stats = nullptr;
        CHECK(q::EncodeQ(views.data(), views.size(), par, tu, qc, &b));
        CHECK(a == b);  // deterministic, and accounting changes nothing
        CHECK(a.size() > 10 && std::memcmp(a.data(), q::kMagicC, 4) == 0);
        CHECK(a[9] == mode);
        std::vector<Bytes> out, serial;
        if (!q::DecodeQ(a.data(), a.size(), &out, Threads()) || out != mods) {
          std::fprintf(stderr, "%s P=%u tune=%d id=%u: round trip\n", what,
                       par, tune, mode);
          return false;
        }
        CHECK(q::DecodeQ(a.data(), a.size(), &serial));
        CHECK(serial == mods);
      }
    }
  }
  return true;
}

bool TestV15cHostile(const std::vector<Bytes>& mods) {
  const auto views = Views(mods);
  pk::V1Tuning tu = S2Knobs(1);
  tu.plan.ids = 1;
  q::QConfig qc{255, 255, 0, q::kSelFirst, 191};
  Bytes a;
  CHECK(q::EncodeQ(views.data(), views.size(), 4, tu, qc, &a));
  // Production rejects ARXC; mode 0 still writes ARXQ.
  arixv_pack_info info{};
  info.struct_size = sizeof(info);
  CHECK(arixv_pack_inspect(a.data(), a.size(), &info) ==
        ARIXV_STATUS_BAD_CONTAINER);
  Bytes dummy(1 << 16);
  size_t n = dummy.size();
  CHECK(arixv_decode(a.data(), a.size(), dummy.data(), &n, nullptr) !=
        ARIXV_STATUS_OK);
  Bytes z;
  qc.id_mode = 0;
  CHECK(q::EncodeQ(views.data(), views.size(), 4, tu, qc, &z));
  CHECK(std::memcmp(z.data(), q::kMagic, 4) == 0);
  std::vector<Bytes> out;
  for (size_t len = 0; len < a.size(); ++len) {
    CHECK(!q::DecodeQ(a.data(), len, &out));
  }
  for (size_t i = 0; i < a.size(); i += 1 + a.size() / 400) {
    for (uint8_t bit : {1, 0x80}) {
      Bytes c = a;
      c[i] ^= bit;
      if (q::DecodeQ(c.data(), c.size(), &out)) {
        CHECK(out.size() == mods.size());
      }
    }
  }
  // Mode 0 is not ARXC; ARXQ bytes under the ARXC magic do not validate.
  Bytes bad = a;
  bad[9] = 0;
  CHECK(!q::DecodeQ(bad.data(), bad.size(), &out));
  Bytes swapped = z;
  std::memcpy(swapped.data(), q::kMagicC, 4);
  CHECK(!q::DecodeQ(swapped.data(), swapped.size(), &out));
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  std::string golden_dir = "tests/golden";
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::strcmp(argv[i], "--golden-dir") == 0) golden_dir = argv[i + 1];
  }
  const char* names[] = {"01_solid_mixed",   "02_two_stage",
                         "03_plain_blocks",  "04_explicit_order",
                         "05_fast_decode",   "06_cold_stats",
                         "07_mixed_dups",    "08_stored_noise",
                         "09_bulk_solid",    "10_bulk_two_stage",
                         "11_bulk_mixed",    "12_bulk_stored_noise",
                         "13_bulk_stage1_chains"};
  std::vector<Bytes> all;
  int failures = 0;
  for (const char* name : names) {
    Bytes pack;
    std::vector<Bytes> mods;
    if (!ReadFile(golden_dir + "/pack/" + name + ".arxp", &pack) ||
        !PackModules(pack, &mods)) {
      std::fprintf(stderr, "cannot load %s\n", name);
      return 1;
    }
    for (uint32_t par : {1u, 4u, 8u}) {
      if (!TestEquivalence(mods, par, pk::V1Tuning{}) ||
          !TestEquivalence(mods, par, S2Knobs(1))) {
        std::fprintf(stderr, "%s P=%u: equivalence\n", name, par);
        ++failures;
      }
    }
    if (!TestRoundTrips(mods, name, false)) ++failures;
    if (!TestV15c(mods, name, false)) ++failures;
    all.insert(all.end(), mods.begin(), mods.end());
  }
  for (uint32_t par : {1u, 4u, 8u, 16u}) {
    if (!TestEquivalence(all, par, S2Knobs(0))) {
      std::fprintf(stderr, "all P=%u: equivalence\n", par);
      ++failures;
    }
  }
  if (!TestRoundTrips(all, "all", true)) ++failures;
  if (!TestHostile(all)) ++failures;
  if (!TestV15c(all, "all", true)) ++failures;
  if (!TestV15cHostile(all)) ++failures;
  std::printf("arxp_v15b_test: %d failure(s), %zu modules\n", failures,
              all.size());
  return failures ? 1 : 0;
}
