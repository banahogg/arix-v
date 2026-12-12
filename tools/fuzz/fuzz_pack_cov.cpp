// Coverage-guided ARXP shader-pack harness (libFuzzer entry point). Build
// with clang++ -fsanitize=fuzzer[,address,undefined]. One source, two modes:
//
// ARIXV_PACK_FUZZ_RT (round trip): the input is split at 4-byte-aligned
//   SPIR-V magic words into modules (any bytes: non-SPIR-V segments are
//   modules too); the last input byte picks the layout options. Checks that
//   encoding is deterministic, fits the public bound, and that the
//   single-call and two-stage decodes both reproduce every module.
//
// ARIXV_PACK_FUZZ_DEC (hostile decode): arbitrary bytes as a pack. Checks
//   that nothing crashes or writes outside its outputs, that inspection and
//   decode agree, and that the single-call and two-stage paths accept the
//   same packs and produce the same bytes. The fuzz library skips the header
//   checksum (ARIXV_FUZZ_NO_PACK_CHECKSUM) so mutations reach the structural
//   validation and the block decoder behind it.
//
// Both modes then run stage 2 once more against a copy of the stage-1
// scratch with a few bytes changed (picked from the input), as a caller
// with corrupt scratch would: it must not crash, and the ARXP v2 reference
// checks (ARIXV_PACK_CHECKS, on in the fuzz library) must not fire.
//
// With ARIXV_PACK_FEATURES (the CMake fuzz library sets it), the v2 format
// features of each decode that succeeded (RT: reproduced the modules) are
// also libFuzzer extra counters, so inputs that reach a new combination of
// layout choices are kept (docs/development/pack-feature-coverage.md).

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

#include "arixv/arixv.h"
#include "pack.h"
#include "pack_features.h"

namespace {

using Bytes = std::vector<uint8_t>;
namespace pk = arixv::pack;

#if ARIXV_PACK_FEATURES_ON
namespace ft = arixv::pack::features;
__attribute__((used, section("__libfuzzer_extra_counters")))
uint8_t g_feature_counters[ft::kCount];
// Features since the last call: kept as counters, or dropped.
void TakeFeatures(bool keep) {
  ft::Take(keep ? g_feature_counters : nullptr);
}
#else
void TakeFeatures(bool) {}
#endif

constexpr uint64_t kMaxOutput = uint64_t{1} << 24;

[[noreturn]] void Fail(const char* what, arixv_status st) {
  std::fprintf(stderr, "FAIL: %s (status=%s)\n", what,
               arixv_status_string(st));
  std::abort();
}

struct Outputs {
  std::vector<Bytes> data;
  std::vector<void*> ptrs;
  std::vector<size_t> caps;
  arixv_pack_outputs view{};
};

Outputs Make(const std::vector<arixv_pack_module_info>& mi) {
  Outputs o;
  o.data.resize(mi.size());
  for (size_t i = 0; i < mi.size(); ++i) {
    o.data[i].assign(static_cast<size_t>(mi[i].size), 0xA5);
    o.ptrs.push_back(o.data[i].data());
    o.caps.push_back(o.data[i].size());
  }
  o.view = {sizeof(arixv_pack_outputs), static_cast<uint32_t>(mi.size()),
            o.ptrs.data(), o.caps.data()};
  return o;
}

// Decodes through both paths. Returns false if the pack is out of budget
// or invalid; on success `single` holds the modules. `scratch_out` (if
// set) receives the scratch from its 64-aligned base (where the decoder
// lays it out) after every stage-1 block succeeded, else stays empty.
bool DecodeBoth(const uint8_t* data, size_t size, Outputs* single,
                arixv_status* st_single, arixv_status* st_staged,
                Bytes* scratch_out = nullptr) {
  arixv_pack_info info{};
  info.struct_size = sizeof(info);
  if (arixv_pack_inspect(data, size, &info) != ARIXV_STATUS_OK) return false;
  if (info.total_output_size > kMaxOutput ||
      info.scratch_size > 4 * kMaxOutput + (uint64_t{64} << 20)) {
    return false;
  }
  std::vector<arixv_pack_module_info> mi(info.module_count);
  if (arixv_pack_inspect_modules(data, size, mi.data(), info.module_count) !=
      ARIXV_STATUS_OK) {
    Fail("inspect_modules failed after inspect succeeded", ARIXV_STATUS_OK);
  }
  uint64_t sum = 0;
  for (const auto& m : mi) sum += m.size;
  if (sum != info.total_output_size) Fail("module sizes != total", 0);
  *single = Make(mi);
  *st_single = arixv_pack_decode(data, size, &single->view, nullptr);
  Outputs staged = Make(mi);
  Bytes scratch(static_cast<size_t>(info.scratch_size) + 3);
  void* sp = info.scratch_size ? scratch.data() + 3 : nullptr;
  const size_t ss = static_cast<size_t>(info.scratch_size);
  arixv_status st = arixv_pack_reset_scratch(data, size, sp, ss);
  for (uint32_t b = 0; st == ARIXV_STATUS_OK && b < info.stage1_block_count;
       ++b) {
    st = arixv_pack_decode_stage1(data, size, b, &staged.view, sp, ss, nullptr);
  }
  if (scratch_out && st == ARIXV_STATUS_OK && ss) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(sp);
    const size_t skip = static_cast<size_t>(((p + 63) & ~uintptr_t{63}) - p);
    if (skip < ss) {
      scratch_out->assign(scratch.begin() + 3 + skip, scratch.end());
    }
  }
  for (uint32_t b = info.stage2_block_count;
       st == ARIXV_STATUS_OK && b-- > 0;) {
    st = arixv_pack_decode_stage2(data, size, b, &staged.view, sp, ss, nullptr);
  }
  if (st == ARIXV_STATUS_DEPENDENCY_INCOMPLETE) {
    Fail("dependency incomplete after every stage-1 block succeeded", st);
  }
  *st_staged = st;
  if ((*st_single == ARIXV_STATUS_OK) != (st == ARIXV_STATUS_OK)) {
    Fail("single-call and two-stage decode disagree", *st_single);
  }
  if (st == ARIXV_STATUS_OK && staged.data != single->data) {
    Fail("single-call and two-stage outputs differ", st);
  }
  return true;
}

// Stage 2 of every block against `scratch` (a stage-1 result of this pack,
// from its aligned base) with 1 to 4 bytes changed at offsets drawn from
// `data`. Any status is fine; crashes and check failures are not.
void TamperedStage2(const uint8_t* pack, size_t pack_size, Bytes scratch,
                    const uint8_t* data, size_t size) {
  if (scratch.empty()) return;
  arixv_pack_info info{};
  info.struct_size = sizeof(info);
  if (arixv_pack_inspect(pack, pack_size, &info) != ARIXV_STATUS_OK) return;
  std::vector<arixv_pack_module_info> mi(info.module_count);
  if (arixv_pack_inspect_modules(pack, pack_size, mi.data(),
                                 info.module_count) != ARIXV_STATUS_OK) {
    return;
  }
  uint64_t h = 0xcbf29ce484222325ull;  // FNV-1a of the input
  for (size_t i = 0; i < size; ++i) h = (h ^ data[i]) * 0x100000001b3ull;
  const int n = 1 + static_cast<int>(h & 3);
  for (int k = 0; k < n; ++k) {
    h = h * 6364136223846793005ull + 1442695040888963407ull;
    const size_t at = static_cast<size_t>((h >> 16) % scratch.size());
    scratch[at] ^= static_cast<uint8_t>(1 + ((h >> 56) % 255));
  }
  // At a 64-aligned address, so the decoder finds the same layout.
  const size_t ss = static_cast<size_t>(info.scratch_size);
  if (scratch.size() > ss) return;
  Bytes buf(ss + 64);
  const uintptr_t p = reinterpret_cast<uintptr_t>(buf.data());
  uint8_t* sp = buf.data() + (((p + 63) & ~uintptr_t{63}) - p);
  std::memcpy(sp, scratch.data(), scratch.size());
  Outputs out = Make(mi);
  for (uint32_t b = 0; b < info.stage2_block_count; ++b) {
    (void)arixv_pack_decode_stage2(pack, pack_size, b, &out.view, sp, ss,
                                   nullptr);
  }
}

}  // namespace

#if defined(ARIXV_PACK_FUZZ_RT)
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size == 0) return 0;
  const uint8_t sel = data[size - 1];
  std::vector<Bytes> mods;
  size_t start = 0;
  for (size_t i = 4; i + 4 <= size - 1 && mods.size() < 15; i += 4) {
    const uint32_t w = data[i] | (data[i + 1] << 8) | (data[i + 2] << 16) |
                       (static_cast<uint32_t>(data[i + 3]) << 24);
    if (w == 0x07230203u || w == 0x03022307u) {
      mods.emplace_back(data + start, data + i);
      start = i;
    }
  }
  mods.emplace_back(data + start, data + size - 1);
  if (sel & 0x80) mods.push_back(mods[0]);  // an exact duplicate
  std::vector<pk::ModuleView> views;
  for (const Bytes& m : mods) views.push_back({m.data(), m.size()});
  pk::EncodeParams p;
  p.parallelism = sel & 7;
  p.latency_budget_pct = (sel & 8) ? 100 + 50u * ((sel >> 4) & 7) : 0;
  p.max_block_bytes = (sel & 0x40) ? 1024 : 0;
  if (sel & 0x10) p.codec_flags |= pk::kCodecFastDecode;
  if ((sel & 0x24) == 0x24) p.codec_flags &= ~pk::kCodecWarm;
  p.reverse_coding_order = (sel & 0x21) == 0x21;
  // Version policy from the input length (every selector bit is taken):
  // v1, auto (smaller of v1 and v2) or always v2; then the stage-1 chain
  // knob.
  p.bulk = static_cast<uint8_t>(size % 3);
  p.stage1_chains = static_cast<uint32_t>((size / 3) % 3);
  p.span_plan = static_cast<uint8_t>((size / 9) % 5);
  Bytes pack, again;
  arixv_status st = pk::Encode(views.data(), views.size(), p, &pack, nullptr);
  if (st != ARIXV_STATUS_OK) Fail("encode failed", st);
  std::vector<size_t> sizes;
  for (const Bytes& m : mods) sizes.push_back(m.size());
  const size_t bound = arixv_pack_encode_bound(
      sizes.data(), static_cast<uint32_t>(sizes.size()), nullptr);
  if (pack.size() > bound) Fail("pack exceeds arixv_pack_encode_bound", st);
  if ((sel & 3) == 0) {
    st = pk::Encode(views.data(), views.size(), p, &again, nullptr);
    if (st != ARIXV_STATUS_OK || again != pack) Fail("encode not deterministic", st);
  }
  TakeFeatures(false);
  Outputs out;
  arixv_status s1 = ARIXV_STATUS_OK, s2 = ARIXV_STATUS_OK;
  Bytes scratch;
  if (!DecodeBoth(pack.data(), pack.size(), &out, &s1, &s2, &scratch)) {
    Fail("encoded pack rejected by inspection", ARIXV_STATUS_OK);
  }
  if (s1 != ARIXV_STATUS_OK) Fail("round-trip decode failed", s1);
  if (out.data != mods) Fail("round trip changed the modules", s1);
  TakeFeatures(true);
  // Its features are dropped by the next input's TakeFeatures(false).
  TamperedStage2(pack.data(), pack.size(), std::move(scratch), data, size);
  return 0;
}
#elif defined(ARIXV_PACK_FUZZ_DEC)
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  TakeFeatures(false);
  Outputs out;
  arixv_status s1 = ARIXV_STATUS_OK, s2 = ARIXV_STATUS_OK;
  Bytes scratch;
  const bool decoded = DecodeBoth(data, size, &out, &s1, &s2, &scratch);
  TakeFeatures(decoded && s1 == ARIXV_STATUS_OK);
  TamperedStage2(data, size, std::move(scratch), data, size);
  return 0;
}
#else
#error "define ARIXV_PACK_FUZZ_RT or ARIXV_PACK_FUZZ_DEC"
#endif
