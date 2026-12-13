// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// Research tests for the warm-root prototype: goldens, determinism, fallback,
// non-SPIR-V/empty/duplicate/swapped edge cases, production-decoder rejection,
// rich-local parity, transfer-family round trips, and global oracle checks.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "arixv/arixv.h"
#include "arxp_live.h"
#include "arxp_trace.h"
#include "arxp_warm_root.h"

namespace {

using Bytes = std::vector<uint8_t>;
namespace wr = arixv_trace::warm_root;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      return false;                                                            \
    }                                                                          \
  } while (0)

bool ReadFile(const std::string& path, Bytes* out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  out->assign((std::istreambuf_iterator<char>(f)), {});
  return true;
}

// Minimal valid structural SPIR-V module generator for synthetic tests.
Bytes MakeSpirv(uint32_t seed, uint32_t extra_consts) {
  std::vector<uint32_t> w;
  w.push_back(0x07230203u);
  w.push_back(0x00010000u);
  w.push_back(0x0008000bu);
  w.push_back(0u);  // bound patched below
  w.push_back(0u);
  // OpCapability Shader
  w.push_back((2u << 16) | 17u);
  w.push_back(1u);
  // OpMemoryModel Logical GLSL450
  w.push_back((3u << 16) | 14u);
  w.push_back(0u);
  w.push_back(1u);
  // OpTypeVoid %1
  w.push_back((2u << 16) | 19u);
  w.push_back(1u);
  // OpTypeFunction %2 %1
  w.push_back((3u << 16) | 33u);
  w.push_back(2u);
  w.push_back(1u);
  // OpTypeInt %3 32 0
  w.push_back((4u << 16) | 21u);
  w.push_back(3u);
  w.push_back(32u);
  w.push_back(0u);
  uint32_t next_id = 4;
  for (uint32_t i = 0; i < extra_consts; ++i) {
    // OpConstant %3 %id val
    w.push_back((4u << 16) | 43u);
    w.push_back(3u);
    w.push_back(next_id++);
    w.push_back(seed * 97u + i * 7u);
  }
  // OpFunction %1 %fn None %2
  const uint32_t fn = next_id++;
  w.push_back((5u << 16) | 54u);
  w.push_back(1u);
  w.push_back(fn);
  w.push_back(0u);
  w.push_back(2u);
  // OpLabel %lbl
  w.push_back((2u << 16) | 248u);
  w.push_back(next_id++);
  // Several OpIAdd instructions to make distinct yet partially similar roots.
  uint32_t prev = 4;
  for (uint32_t i = 0; i + 1 < extra_consts; ++i) {
    const uint32_t res = next_id++;
    w.push_back((5u << 16) | 128u);  // OpIAdd
    w.push_back(3u);
    w.push_back(res);
    w.push_back(prev);
    w.push_back(4u + ((i + seed) % extra_consts));
    prev = res;
  }
  // OpReturn, OpFunctionEnd
  w.push_back((1u << 16) | 253u);
  w.push_back((1u << 16) | 56u);
  w[3] = next_id;
  Bytes b(w.size() * 4);
  std::memcpy(b.data(), w.data(), b.size());
  return b;
}

bool TestGoldens(const std::string& golden_dir) {
  const char* files[] = {
      "09_bulk_solid.arxp",   "10_bulk_two_stage.arxp",
      "11_bulk_mixed.arxp",   "12_bulk_stored_noise.arxp",
      "13_bulk_stage1_chains.arxp",
  };
  const auto policies = wr::AllPolicies();
  for (const char* name : files) {
    Bytes raw_pack;
    CHECK(ReadFile(golden_dir + "/pack/" + name, &raw_pack));
    arixv_trace::Trace orig, refit;
    std::string err;
    CHECK(arixv_trace::ParsePack(raw_pack.data(), raw_pack.size(), &orig, &err));
    CHECK(arixv_trace::RefitOverrides(orig, &refit));

    // Check rich-local exact parity with arxp_live::Bake.
    Bytes live_rich;
    unsigned live_fb = 0;
    CHECK(arixv_trace::joint::Bake(refit, arixv_trace::joint::MakeStream,
                                   arixv_trace::joint::modes[3], live_rich,
                                   live_fb));
    wr::Policy rich_pol;
    CHECK(wr::FindPolicy("rich-local", &rich_pol));
    Bytes warm_rich;
    wr::BakeReport rich_rep;
    CHECK(wr::BakeWarmPack(refit, rich_pol, &warm_rich, &rich_rep));
    CHECK(warm_rich == live_rich);
    CHECK(rich_rep.block_fallbacks_to_v2 == live_fb);

    // Check global oracle round-trip.
    wr::OracleReport orep;
    CHECK(wr::EvaluateGlobalOracles(refit, &orep));

    // Check every policy: determinism, no size regression vs v2, round-trip
    // with 1 and 4 workers, and production decoder rejects ARXW.
    for (const auto& pol : policies) {
      Bytes baked, again;
      wr::BakeReport rep;
      CHECK(wr::BakeWarmPack(refit, pol, &baked, &rep));
      CHECK(wr::BakeWarmPack(refit, pol, &again, nullptr));
      CHECK(baked == again);
      CHECK(baked.size() <= orig.pack.size());

      if (baked.size() >= 4 && baked[3] == 'W') {
        arixv_pack_info info{};
        info.struct_size = sizeof(info);
        CHECK(arixv_pack_inspect(baked.data(), baked.size(), &info) ==
              ARIXV_STATUS_BAD_CONTAINER);
      }

      for (unsigned workers : {1u, 4u}) {
        std::vector<Bytes> decoded(orig.modules.size());
        for (size_t i = 0; i < orig.modules.size(); ++i) {
          decoded[i].resize(orig.modules[i].size());
        }
        CHECK(wr::DecodeWarmPack(baked, workers, decoded));
        CHECK(decoded == orig.modules);
      }
    }
  }
  return true;
}

bool TestSyntheticEdgeCases() {
  // Build a multi-module pack with: distinct roots, near-variants, duplicate,
  // empty module, non-SPIR-V text, incompressible noise, and byte-swapped SPIR-V.
  std::vector<Bytes> mods;
  for (uint32_t i = 0; i < 12; ++i) {
    mods.push_back(MakeSpirv(i + 1, 10 + (i % 5) * 4));
  }
  mods.push_back(mods[0]);  // exact duplicate
  mods.push_back({});       // empty module
  mods.push_back({'n', 'o', 't', '-', 's', 'p', 'i', 'r', 'v', '!'});
  Bytes noise(256);
  uint32_t rng = 0x12345678u;
  for (uint8_t& b : noise) {
    rng = rng * 1664525u + 1013904223u;
    b = static_cast<uint8_t>(rng >> 24);
  }
  mods.push_back(noise);
  // Byte-swapped SPIR-V module.
  Bytes swapped = MakeSpirv(99, 8);
  for (size_t i = 0; i < swapped.size(); i += 4) {
    std::swap(swapped[i], swapped[i + 3]);
    std::swap(swapped[i + 1], swapped[i + 2]);
  }
  mods.push_back(swapped);

  std::vector<const void*> ptrs;
  std::vector<size_t> sizes;
  for (const auto& m : mods) {
    ptrs.push_back(m.empty() ? nullptr : m.data());
    sizes.push_back(m.size());
  }

  for (uint32_t par : {1u, 4u}) {
    arixv_pack_encode_options opts{};
    opts.struct_size = sizeof(opts);
    opts.flags = ARIXV_PACK_ENCODE_BULK_ONLY;
    opts.parallelism = par;
    const size_t bound =
        arixv_pack_encode_bound(sizes.data(), sizes.size(), &opts);
    CHECK(bound > 0);
    Bytes pack(bound);
    size_t pack_size = bound;
    CHECK(arixv_pack_encode(ptrs.data(), sizes.data(), sizes.size(),
                            pack.data(), &pack_size, &opts) == ARIXV_STATUS_OK);
    pack.resize(pack_size);

    arixv_trace::Trace orig, refit;
    std::string err;
    CHECK(arixv_trace::ParsePack(pack.data(), pack.size(), &orig, &err));
    CHECK(arixv_trace::RefitOverrides(orig, &refit));

    wr::OracleReport orep;
    CHECK(wr::EvaluateGlobalOracles(refit, &orep));

    for (const auto& pol : wr::AllPolicies()) {
      Bytes baked;
      wr::BakeReport rep;
      CHECK(wr::BakeWarmPack(refit, pol, &baked, &rep));
      CHECK(baked.size() <= orig.pack.size());
      std::vector<Bytes> decoded(mods.size());
      for (size_t i = 0; i < mods.size(); ++i) decoded[i].resize(mods[i].size());
      CHECK(wr::DecodeWarmPack(baked, par, decoded));
      CHECK(decoded == mods);
    }
  }
  // Additional regression case: two-stage pack with many roots and tiny
  // residuals so cold resumable-residual fallback interacts with warm roots
  // and Stage-1 v1 bases + warm residual (caught on skia-p16).
  {
    std::vector<Bytes> rmods;
    for (uint32_t i = 0; i < 16; ++i) {
      rmods.push_back(MakeSpirv(i * 13u + 1u, 6 + (i % 4) * 3));
      // Add a near-copy with 1 extra constant so it becomes a delta with a tiny
      // literal residual alongside roots in the same Stage-2 block.
      rmods.push_back(MakeSpirv(i * 13u + 1u, 7 + (i % 4) * 3));
    }
    std::vector<const void*> rptrs;
    std::vector<size_t> rsizes;
    for (const auto& m : rmods) {
      rptrs.push_back(m.data());
      rsizes.push_back(m.size());
    }
    arixv_pack_encode_options ropts{};
    ropts.struct_size = sizeof(ropts);
    ropts.flags = ARIXV_PACK_ENCODE_BULK_ONLY;
    ropts.parallelism = 8;
    const size_t rbound =
        arixv_pack_encode_bound(rsizes.data(), rsizes.size(), &ropts);
    CHECK(rbound > 0);
    Bytes rpack(rbound);
    size_t rpack_size = rbound;
    CHECK(arixv_pack_encode(rptrs.data(), rsizes.data(), rsizes.size(),
                            rpack.data(), &rpack_size,
                            &ropts) == ARIXV_STATUS_OK);
    rpack.resize(rpack_size);
    arixv_trace::Trace orig, refit;
    std::string err;
    CHECK(arixv_trace::ParsePack(rpack.data(), rpack.size(), &orig, &err));
    CHECK(arixv_trace::RefitOverrides(orig, &refit));
    for (const auto& pol : wr::AllPolicies()) {
      Bytes baked, again;
      CHECK(wr::BakeWarmPack(refit, pol, &baked, nullptr));
      CHECK(wr::BakeWarmPack(refit, pol, &again, nullptr));
      CHECK(baked == again);
      std::vector<Bytes> decoded(rmods.size());
      for (size_t i = 0; i < rmods.size(); ++i) decoded[i].resize(rmods[i].size());
      CHECK(wr::DecodeWarmPack(baked, 4, decoded));
      CHECK(decoded == rmods);
    }
  }
  return true;
}

bool TestTransferFamilyRoundTrips() {
  using namespace ::arixv::warm_root;
  std::vector<Bytes> mods;
  for (uint32_t i = 0; i < 6; ++i) {
    mods.push_back(MakeSpirv(i + 1, 14 + i * 2));
  }
  std::vector<arixv::pack::ModuleView> views;
  for (const auto& m : mods) views.push_back({m.data(), m.size()});

  const uint32_t masks[] = {
      kFamNone,
      kFamV1,
      kFamV1 | kFamHeader,
      kFamV1 | kFamIdProbs,
      kFamV1 | kFamLiterals,
      kFamV1 | kFamStrings,
      kFamExtProbs,
      kFamExtAll,
  };
  const AgePolicy ages[] = {AgePolicy::kCarry, AgePolicy::kReset,
                            AgePolicy::kMid};
  const RootCodecMode modes[] = {RootCodecMode::kContCold,
                                 RootCodecMode::kWarmStat,
                                 RootCodecMode::kV1, RootCodecMode::kV1Fast};

  for (auto mode : modes) {
    for (uint32_t mask : masks) {
      for (auto age : ages) {
        RootCodecConfig cfg{mode, mask, age, false};
        Bytes payload;
        WarmModelSnapshot snap;
        std::vector<V1SharedBase> bases;
        CHECK(EncodeWarmRootStream(views.data(), views.size(), cfg, nullptr,
                                   nullptr, 0, &payload, &snap, &bases));
        CHECK(snap.Valid());
        CHECK(snap.MemoryBytes() > 0);
        WarmRootDecoder dec(payload.data(), payload.size(), cfg, nullptr,
                            nullptr, 0, true, mask ? mask : kFamExtAll, true);
        // Output buffers must outlive `dec` (and `dec2` via `dec_bases`), matching
        // pack decode where all module outputs live in the caller's output buffer.
        std::vector<Bytes> outs1(views.size());
        for (size_t i = 0; i < views.size(); ++i) {
          outs1[i].resize(views[i].size);
          CHECK(dec.DecodeNext(outs1[i].data(), outs1[i].size()));
          CHECK(outs1[i] == mods[i]);
        }
        CHECK(dec.Finish());
        // Now encode a second sequence warmed from `snap` and `bases`.
        Bytes payload2;
        CHECK(EncodeWarmRootStream(views.data(), 2, cfg, &snap, bases.data(),
                                   bases.size(), &payload2));
        auto dec_snap = dec.TakeFinalModel();
        auto dec_bases = dec.TakeOwnBases();
        WarmRootDecoder dec2(payload2.data(), payload2.size(), cfg, &dec_snap,
                             dec_bases.data(), dec_bases.size(), false,
                             kFamNone, false);
        std::vector<Bytes> outs2(2);
        for (size_t i = 0; i < 2; ++i) {
          outs2[i].resize(views[i].size);
          CHECK(dec2.DecodeNext(outs2[i].data(), outs2[i].size()));
          CHECK(outs2[i] == mods[i]);
        }
        CHECK(dec2.Finish());
      }
    }
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  std::string golden_dir = "tests/golden";
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::strcmp(argv[i], "--golden-dir") == 0) {
      golden_dir = argv[i + 1];
    }
  }
  if (!TestTransferFamilyRoundTrips()) return 1;
  if (!TestSyntheticEdgeCases()) return 1;
  if (!TestGoldens(golden_dir)) return 1;
  std::puts("arxp_warm_root_test: OK");
  return 0;
}
