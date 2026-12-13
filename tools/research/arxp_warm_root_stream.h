// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY: Warm-root coding primitives for ARXP v2 root-sharing
// experiments. Compiled with model.cpp in its own translation unit (like
// arxp_stream.cpp) so production libraries and formats stay untouched.
#ifndef ARIXV_TOOLS_RESEARCH_ARXP_WARM_ROOT_STREAM_H_
#define ARIXV_TOOLS_RESEARCH_ARXP_WARM_ROOT_STREAM_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "arxp_stream.h"
#include "pack.h"

namespace arixv {
inline namespace v1 {
namespace warm_root {

// ModelState transfer family bitmask.
inline constexpr uint32_t kFamNone = 0;
inline constexpr uint32_t kFamOpcode = 1u << 0;      // v1 opcode models
inline constexpr uint32_t kFamCount = 1u << 1;       // v1 count models
inline constexpr uint32_t kFamEnum = 1u << 2;        // v1 value/bit enum models
inline constexpr uint32_t kFamHeader = 1u << 3;      // header / generator models
inline constexpr uint32_t kFamIdProbs = 1u << 4;     // result/type/id-slot probs
inline constexpr uint32_t kFamLiterals = 1u << 5;    // int/float/ext-inst models
inline constexpr uint32_t kFamStrings = 1u << 6;     // string prob models
inline constexpr uint32_t kFamStringHist = 1u << 7;  // string history + MTF

inline constexpr uint32_t kFamV1 = kFamOpcode | kFamCount | kFamEnum;
inline constexpr uint32_t kFamExtProbs =
    kFamV1 | kFamHeader | kFamIdProbs | kFamLiterals | kFamStrings;
inline constexpr uint32_t kFamExtAll = kFamExtProbs | kFamStringHist;

enum class AgePolicy : uint8_t {
  kCarry = 0,
  kReset = 1,
  kMid = 2,
};

enum class RootCodecMode : uint8_t {
  kIndependent = 0,  // baseline standalone ARX2 streams
  kContCold = 1,     // continuous dual stream, fresh model per root, no copies
  kWarmStat = 2,     // continuous dual stream, warm stats, no copies
  kV1 = 3,           // continuous dual stream, warm stats + v1 copies (adapt)
  kV1Fast = 4,       // continuous dual stream, warm stats + v1 copies (no-adapt)
};

struct RootCodecConfig {
  RootCodecMode mode = RootCodecMode::kIndependent;
  uint32_t families = kFamV1;
  AgePolicy age = AgePolicy::kCarry;
  bool allow_dup = false;  // true only for global oracle (v2 handles dups)
};

// Read-only published ModelState snapshot (e.g. from Stage 1 to Stage 2).
class WarmModelSnapshot {
 public:
  struct Impl;
  WarmModelSnapshot();
  explicit WarmModelSnapshot(std::unique_ptr<Impl> impl);
  ~WarmModelSnapshot();
  WarmModelSnapshot(WarmModelSnapshot&&) noexcept;
  WarmModelSnapshot& operator=(WarmModelSnapshot&&) noexcept;

  bool Valid() const;
  size_t MemoryBytes() const;
  const Impl* Get() const { return impl_.get(); }

 private:
  std::unique_ptr<Impl> impl_;
};

// Read-only published v1 copy-source view of a decoded Stage-1 member.
// `words` points either into caller-owned decoded output (when `owned_words`
// is empty) or into `owned_words`.
struct V1SharedBase {
  bool valid = false;
  const uint32_t* words = nullptr;
  size_t nwords = 0;
  std::vector<uint32_t> owned_words;
  std::vector<uint32_t> starts;  // nframes + 1
  std::vector<uint8_t> mask;     // per body word: 0 other, 1 def, 2 use

  size_t MemoryBytes() const {
    return owned_words.size() * sizeof(uint32_t) +
           starts.size() * sizeof(uint32_t) + mask.size() * sizeof(uint8_t);
  }
  pack::SharedMember View() const {
    pack::SharedMember s{};
    const uint32_t* w = owned_words.empty() ? words : owned_words.data();
    s.bytes = reinterpret_cast<const uint8_t*>(w);
    s.size = nwords * 4;
    s.valid = valid && w != nullptr && starts.size() >= 2;
    s.words = w;
    s.nwords = nwords;
    s.starts = starts.empty() ? nullptr : starts.data();
    s.nframes = starts.size() >= 2 ? starts.size() - 1 : 0;
    s.mask = mask.empty() ? nullptr : mask.data();
    return s;
  }
};

struct RootEncodeStats {
  uint32_t structural_roots = 0;
  uint32_t byte_roots = 0;
  uint64_t total_insts = 0;
  uint64_t copied_insts = 0;
  uint64_t num_copies = 0;
  double plan_ms = 0.0;
  double encode_ms = 0.0;
};

// Build a V1SharedBase for an already-decoded module (e.g. a Stage-1 delta
// member in the optional s1-delta-bases ablation). Copies words if `copy_words`.
bool BuildV1BaseFromModule(const uint8_t* data, size_t size, bool copy_words,
                           V1SharedBase* out);

// Decode a single standalone ARX2 blob (unchanged wire format) into `out`,
// optionally exporting its final ModelState and/or V1SharedBase in one pass
// (no extra decode pass when mode == kModeSpirv).
bool DecodeSingleArx2WithPublish(const uint8_t* data, size_t len, uint8_t* out,
                                 size_t out_size, bool need_model,
                                 uint32_t model_families, bool need_base,
                                 WarmModelSnapshot* out_model,
                                 V1SharedBase* out_base);

// Encode a single standalone ARX2 blob (or capture its final ModelState and
// V1SharedBase on the encoder side, matching DecodeSingleArx2WithPublish).
bool AnalyzeSingleArx2ForPublish(const uint8_t* arx2_data, size_t arx2_len,
                                 size_t raw_size, bool need_model,
                                 uint32_t model_families, bool need_base,
                                 WarmModelSnapshot* out_model,
                                 V1SharedBase* out_base);

// Encode a block's ARX2 roots into one continuous payload according to `cfg`.
// Optional `init_model` warms the first structural root (e.g. from Stage 1).
// Optional `shared_bases[0..ns)` provide read-only Stage-1 copy sources (used
// when cfg.mode is kV1 or kV1Fast).
bool EncodeWarmRootStream(const pack::ModuleView* roots, size_t count,
                          const RootCodecConfig& cfg,
                          const WarmModelSnapshot* init_model,
                          const V1SharedBase* shared_bases, size_t ns,
                          std::vector<uint8_t>* payload,
                          WarmModelSnapshot* out_final_model = nullptr,
                          std::vector<V1SharedBase>* out_bases = nullptr,
                          RootEncodeStats* stats = nullptr);

// Streaming decoder for one block's warm-root payload, called on-demand as
// each ARX2 root member is encountered in coding order.
class WarmRootDecoder {
 public:
  WarmRootDecoder(const uint8_t* data, size_t len, const RootCodecConfig& cfg,
                  const WarmModelSnapshot* init_model,
                  const V1SharedBase* shared_bases, size_t ns,
                  bool publish_model, uint32_t publish_model_families,
                  bool publish_bases);
  ~WarmRootDecoder();

  // In v1/v1-fast modes (or when `publish_bases` is true), `out` must remain
  // valid until `Finish()` (and while any `TakeOwnBases()` views are read).
  bool DecodeNext(uint8_t* out, size_t size);
  bool Finish();
  WarmModelSnapshot SnapshotCurrentModel(uint32_t families) const;
  WarmModelSnapshot TakeFinalModel();
  std::vector<V1SharedBase> TakeOwnBases();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Optional warm-initialized ResidualStream (for Root -> Residual warming
// ablation). Identical to ResidualStream when `init_model == nullptr`.
class WarmResidualStream {
 public:
  WarmResidualStream(std::vector<uint32_t>& words,
                     std::vector<uint8_t>& encoded,
                     const WarmModelSnapshot* init_model, uint32_t families,
                     AgePolicy age);
  WarmResidualStream(std::vector<uint32_t>& words, const uint8_t* data,
                     size_t len, const WarmModelSnapshot* init_model,
                     uint32_t families, AgePolicy age);
  ~WarmResidualStream();
  using ObserveSpan = ResidualStream::ObserveSpan;
  void ObserveBatch(const ObserveSpan* spans, size_t count);
  void Observe(const uint32_t* instruction, uint32_t count);
  bool Through(size_t body_end);
  bool Finish();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Exact decode-verified global root oracle (breaks block/stage parallelism).
bool RunGlobalRootOracle(const pack::ModuleView* roots, size_t count,
                         const RootCodecConfig& cfg, size_t* out_bytes,
                         RootEncodeStats* stats = nullptr);

}  // namespace warm_root
}  // namespace v1
}  // namespace arixv

#endif  // ARIXV_TOOLS_RESEARCH_ARXP_WARM_ROOT_STREAM_H_
