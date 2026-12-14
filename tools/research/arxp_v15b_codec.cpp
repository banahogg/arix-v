// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY (docs/development/arxp-v15b.md): ARXQ encoder and decoder.
// Compiles the model (through arxp_warm_root_stream.cpp, which includes
// model.cpp) in this translation unit to reuse the v1 block hook and the
// extended ModelState transfer of the warm-root research. Production
// libraries and formats are untouched.
#include "arxp_v15b_codec.h"

#include <atomic>
#include <memory>

#include "arxp_warm_root_stream.cpp"

namespace arixv {
inline namespace v1 {
namespace v15b_impl {

namespace pk = ::arixv::pack;
using ::arixv_v15b::kStrCap;

#include "arxp_v15c_ids.inc"

// String-history transfer counters (StrStats; research accounting).
struct StrCounters {
  std::atomic<uint64_t> transfers{0}, hist_copied{0}, hist_moved{0},
      pool_copied{0}, trims{0}, pool_drops{0}, max_hist{0}, max_pool{0};
};
StrCounters g_str;

void AtomicMax(std::atomic<uint64_t>& a, uint64_t v) {
  uint64_t c = a.load(std::memory_order_relaxed);
  while (v > c && !a.compare_exchange_weak(c, v, std::memory_order_relaxed)) {
  }
}

uint64_t PoolBytes(const ModelState& s) {
  uint64_t n = 0;
  for (uint32_t i = 0; i < s.recent_string_count; ++i) {
    n += s.recent_string_pool[s.recent_string_order[i]].size();
  }
  return n;
}

// The capped string-history family (ARXQ/ARXC codec flag kCodecStrCap):
//   - match history: the newest kStrCap bytes of the source's history.
//     Match-table positions into the dropped bytes become 0 (none);
//     positions after them move down by the dropped count; primer
//     positions are kept. (Lookup verifies its two context bytes, so a
//     position is a prediction only, never trusted.)
//   - recent-string pool: the most recent strings, in rank order, while
//     their total size stays <= kStrCap; renumbered so slot i has rank i.
// Below both caps the result codes exactly as the uncapped family does.
// `steal`: the source is dead afterwards (the previous member of a block),
// so its buffers are moved, not copied.
void CarryStringsCapped(ModelState& d, ModelState& s, bool steal) {
  StringModel& dm = *d.strings;
  StringModel& sm = *s.strings;
  const size_t n = sm.history.size();
  const size_t drop = n > kStrCap ? n - kStrCap : 0;
  if (steal) {
    dm.history = std::move(sm.history);
    if (drop) {
      dm.history.erase(dm.history.begin(),
                       dm.history.begin() + static_cast<ptrdiff_t>(drop));
      g_str.hist_moved.fetch_add(kStrCap, std::memory_order_relaxed);
    }
  } else {
    dm.history.assign(sm.history.begin() + static_cast<ptrdiff_t>(drop),
                      sm.history.end());
    g_str.hist_copied.fetch_add(n - drop, std::memory_order_relaxed);
  }
  if (drop) g_str.trims.fetch_add(1, std::memory_order_relaxed);
  if (sm.match) {
    dm.match.Make(dm.bytes.arena);
    const uint64_t primer = GetStringPrimer().size();
    for (size_t i = 0; i < sm.match->pos.size(); ++i) {
      const uint32_t v = sm.match->pos[i];
      dm.match->pos[i] = drop == 0 || v < primer            ? v
                         : v >= primer + drop ? static_cast<uint32_t>(v - drop)
                                              : 0u;
    }
  }
  d.recent_string_pool.clear();
  uint64_t bytes = 0;
  uint8_t cnt = 0;
  for (uint32_t i = 0; i < s.recent_string_count; ++i) {
    std::string& str = s.recent_string_pool[s.recent_string_order[i]];
    if (bytes + str.size() > kStrCap) {
      g_str.pool_drops.fetch_add(s.recent_string_count - i,
                                 std::memory_order_relaxed);
      break;
    }
    bytes += str.size();
    if (steal) {
      d.recent_string_pool.push_back(std::move(str));
    } else {
      d.recent_string_pool.push_back(str);
      g_str.pool_copied.fetch_add(str.size(), std::memory_order_relaxed);
    }
    d.recent_string_order[cnt] = cnt;
    ++cnt;
  }
  d.recent_string_count = cnt;
  AtomicMax(g_str.max_hist, dm.history.size());
  AtomicMax(g_str.max_pool, bytes);
}

// The model that follows `src` through `fams`. `cap`: kCodecStrCap
// semantics for the string history; `steal` (only with cap): `src` is dead
// afterwards and gives up its buffers.
std::unique_ptr<ModelState> Next(ModelState* src, uint32_t fams, uint8_t age,
                                 bool cap, bool steal) {
  const bool hist = (fams & warm_root::kFamStringHist) != 0;
  if (src && hist) g_str.transfers.fetch_add(1, std::memory_order_relaxed);
  if (!(src && hist && cap)) {
    if (src && hist) {  // the uncapped reference: deep copies
      g_str.hist_copied.fetch_add(src->strings->history.size(),
                                  std::memory_order_relaxed);
      g_str.pool_copied.fetch_add(PoolBytes(*src), std::memory_order_relaxed);
      AtomicMax(g_str.max_hist, src->strings->history.size());
      AtomicMax(g_str.max_pool, PoolBytes(*src));
    }
    return ext_transfer::NextModel(src, fams,
                                   static_cast<warm_root::AgePolicy>(age));
  }
  auto model = ext_transfer::NextModel(
      src, fams & ~warm_root::kFamStringHist,
      static_cast<warm_root::AgePolicy>(age));
  CarryStringsCapped(*model, *src, steal);
  return model;
}

// A published stage-1 snapshot: a clean model holding only `fams` (values
// and ages); no tracker, ID or module-local state. Immutable once built
// (stage-2 blocks copy from it concurrently).
std::unique_ptr<ModelState> Strip(ModelState* m, uint32_t fams, bool cap) {
  return Next(m, fams, 0 /* carry: ages are capped when it is used */, cap,
              false);
}

// The model a structural member starts from: the previous structural member
// of the block through `fams`, else `init` (a snapshot) through
// `init_fams`, else fresh.
std::unique_ptr<ModelState> Start(const std::unique_ptr<ModelState>& prev,
                                  uint32_t fams, uint8_t age,
                                  const ModelState* init, uint32_t init_fams,
                                  bool cap) {
  if (prev) return Next(prev.get(), fams, age, cap, cap);
  // The snapshot is shared: copy (never steal) from it.
  if (init && init_fams) {
    return Next(const_cast<ModelState*>(init), init_fams, age, cap, false);
  }
  return std::make_unique<ModelState>();
}

// pack::EncodeBlock (src/pack_block.inc) with the member-to-member transfer
// replaced; fams = 7, age = carry and no `init` give the v1 bytes exactly.
bool EncodeBlockQ(const pk::ModuleView* modules, size_t count,
                  const pk::Plan& plan, const pk::SharedMember* shared,
                  size_t ns, uint32_t fams, uint8_t age, const ModelState* init,
                  uint32_t init_fams, std::vector<uint8_t>* payload,
                  std::unique_ptr<ModelState>* last, uint8_t id_mode,
                  IdStats* id_stats, bool cap) {
  using namespace pack_codec;
  payload->clear();
  if (!pk::HostIsLittleEndian() || count == 0) return false;
  RangeEncoder range(*payload);
  BitEncoder bits(range);
  SignalModels sig;
  SigC sc;
  sc.rd.resize(ns + count);
  std::vector<Base> bases(ns + count);
  std::vector<std::vector<uint32_t>> own_starts(count);
  std::vector<std::vector<uint8_t>> own_masks(count);
  std::vector<IdTable> ids(bases.size());
  std::vector<CopyMap> maps(bases.size());
  for (size_t j = 0; j < ns; ++j) SharedBase(shared[j], &bases[j]);
  bool any_candidate = false;
  for (size_t j = 0; j < ns; ++j) any_candidate |= bases[j].candidate;
  std::vector<std::vector<uint32_t>> all_words(count);
  std::unique_ptr<ModelState> prev;
  for (size_t k = 0; k < count; ++k) {
    const size_t g = ns + k;
    const pk::ModuleView& m = modules[k];
    const std::vector<pk::Copy>* copies = k < plan.size() ? &plan[k] : nullptr;
    size_t dup_of = g;
    for (size_t j = 0; j < g; ++j) {
      const uint8_t* d = j < ns ? shared[j].bytes : modules[j - ns].data;
      const size_t n = j < ns ? shared[j].size : modules[j - ns].size;
      if (n == m.size && (n == 0 || std::memcmp(d, m.data, n) == 0)) {
        dup_of = j;
        break;
      }
    }
    if (g > 0 && bits.CodeBit(sig.dup, dup_of != g)) {
      CodeGamma(bits, sig.dup_dist, static_cast<uint32_t>(g - dup_of));
      continue;
    }
    const bool eligible = IsSpirvModelEligible(m.data, m.size);
    if (!bits.CodeBit(sig.structural, eligible)) {
      ByteModel bm;
      CodeBytePayload(bits, bm, m.data, m.size, [](uint8_t) {});
      continue;
    }
    auto model = Start(prev, fams, age, init, init_fams, cap);
    model->tracker.Reserve(m.size / 4);
    std::vector<uint32_t>& words = all_words[k];
    words.resize(m.size / 4);
    std::memcpy(words.data(), m.data, words.size() * 4);
    EncodeIO io(m.data, m.size);
    HookC<BitEncoder> hook;
    hook.mode = id_mode;
    hook.sc = &sc;
    hook.st = id_stats;
    hook.ids = &ids;
    hook.maps = &maps;
    hook.sig = &sig;
    hook.bases = &bases;
    hook.k = static_cast<uint32_t>(g);
    hook.signal = true;
    hook.adapt = true;
    hook.any_candidate = any_candidate;
    hook.target = words.data();
    hook.plan = copies ? copies->data() : nullptr;
    hook.plan_count = copies ? copies->size() : 0;
    const bool swapped = io.SwappedHint();
    if (swapped && hook.plan_count) return false;
    if (CodeModuleStructuralC(*model, bits, io, m.size / 4, hook) !=
        ARIXV_STATUS_OK) {
      return false;
    }
    if (hook.next != hook.plan_count) return false;
    own_masks[k] = std::move(hook.roles);
    own_starts[k] = StartsOf(hook.frames);
    MakeBase(words.data(), words.size(), swapped, own_starts[k].data(),
             own_starts[k].empty() ? 0 : own_starts[k].size() - 1,
             own_masks[k].data(), &bases[g]);
    any_candidate |= bases[g].candidate;
    prev = std::move(model);
  }
  bits.Flush();
  if (last) *last = std::move(prev);
  return true;
}

// pack::DecodeBlock with the same transfer.
bool DecodeBlockQ(const uint8_t* payload, size_t payload_size,
                  const uint64_t* sizes, uint32_t count,
                  const pk::SharedMember* shared, size_t ns_in, uint32_t fams,
                  uint8_t age, const ModelState* init, uint32_t init_fams,
                  std::vector<pk::DecodedMember>* out,
                  std::unique_ptr<ModelState>* last, uint8_t id_mode,
                  bool cap) {
  using namespace pack_codec;
  out->clear();
  if (!pk::HostIsLittleEndian() || count == 0 || count > pk::kMaxModules ||
      ns_in > pk::kMaxModules) {
    return false;
  }
  const uint32_t ns = static_cast<uint32_t>(ns_in);
  RangeDecoder range(payload, payload_size);
  BitDecoder bits(range);
  SignalModels sig;
  SigC sc;
  sc.rd.resize(size_t{ns} + count);
  std::vector<Base> bases(size_t{ns} + count);
  std::vector<IdTable> ids(bases.size());
  std::vector<CopyMap> maps(bases.size());
  for (uint32_t j = 0; j < ns; ++j) SharedBase(shared[j], &bases[j]);
  bool any_candidate = false;
  for (uint32_t j = 0; j < ns; ++j) any_candidate |= bases[j].candidate;
  std::unique_ptr<ModelState> prev;
  out->resize(count);
  std::vector<pk::DecodedMember>& mods = *out;
  for (uint32_t k = 0; k < count; ++k) {
    const uint32_t g = ns + k;
    const size_t size = static_cast<size_t>(sizes[k]);
    pk::DecodedMember& m = mods[k];
    if (g > 0 && bits.CodeBit(sig.dup, false)) {
      const uint32_t d = CodeGamma(bits, sig.dup_dist, 0u);
      if (d == 0 || d > g) return false;
      const uint32_t j = g - d;
      const uint8_t* src = j < ns ? shared[j].bytes : mods[j - ns].data();
      const size_t n = j < ns ? shared[j].size : mods[j - ns].size();
      if (n != size) return false;
      m.bytes.assign(src, src + n);
      continue;
    }
    if (!bits.CodeBit(sig.structural, false)) {
      ByteModel bm;
      std::vector<uint8_t>& o = m.bytes;
      o.reserve(CappedDecodeReserve(payload_size, size));
      CodeBytePayload(bits, bm, nullptr, size,
                      [&o](uint8_t b) { o.push_back(b); });
      if (bits.exhausted() || o.size() != size) return false;
      continue;
    }
    if (size < 20 || size % 4 != 0) return false;
    auto model = Start(prev, fams, age, init, init_fams, cap);
    model->tracker.Reserve(CappedDecodeReserve(payload_size, size) / 4);
    m.structural = true;
    m.words.assign(size / 4, 0u);
    DecodeIO io(reinterpret_cast<uint8_t*>(m.words.data()), size);
    HookC<BitDecoder> hook;
    hook.mode = id_mode;
    hook.sc = &sc;
    hook.ids = &ids;
    hook.maps = &maps;
    hook.sig = &sig;
    hook.bases = &bases;
    hook.k = g;
    hook.signal = true;
    hook.adapt = true;
    hook.any_candidate = any_candidate;
    hook.target = m.words.data();
    if (CodeModuleStructuralC(*model, bits, io, size / 4, hook) !=
            ARIXV_STATUS_OK ||
        !io.Complete()) {
      return false;
    }
    const bool swapped = m.words[0] == kSpirvMagicSwapped;
    m.starts = StartsOf(hook.frames);
    m.mask = std::move(hook.roles);
    MakeBase(m.words.data(), m.words.size(), swapped, m.starts.data(),
             m.starts.empty() ? 0 : m.starts.size() - 1, m.mask.data(),
             &bases[g]);
    m.valid = bases[g].valid;
    if (!m.valid) {
      m.starts.clear();
      m.mask.clear();
    }
    any_candidate |= bases[g].candidate;
    prev = std::move(model);
  }
  if (!bits.ConsumedExactly()) return false;
  if (last) *last = std::move(prev);
  return true;
}

void SharedViews(const std::vector<std::vector<pk::DecodedMember>>& s1,
                 std::vector<pk::SharedMember>* shared) {
  shared->clear();
  for (const auto& dec : s1) {
    for (const pk::DecodedMember& d : dec) {
      pk::SharedMember m;
      m.bytes = d.data();
      m.size = d.size();
      if (d.valid) {
        m.valid = true;
        m.words = d.words.data();
        m.nwords = d.words.size();
        m.starts = d.starts.data();
        m.nframes = d.starts.size() - 1;
        m.mask = d.mask.data();
      }
      shared->push_back(m);
    }
  }
}

void PutVar(std::vector<uint8_t>& out, uint64_t v) {
  while (v >= 0x80) {
    out.push_back(static_cast<uint8_t>(v | 0x80));
    v >>= 7;
  }
  out.push_back(static_cast<uint8_t>(v));
}

void PutLe64(std::vector<uint8_t>& out, uint64_t v) {
  for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

bool GetVar(const uint8_t* in, size_t size, size_t* pos, uint64_t* v) {
  *v = 0;
  for (int shift = 0; shift < 64; shift += 7) {
    if (*pos >= size) return false;
    const uint8_t c = in[(*pos)++];
    *v |= uint64_t{c & 0x7fu} << shift;
    if (!(c & 0x80)) return true;
  }
  return false;
}


// The research block coder inside EncodeV1's layout policy.
class Coder final : public pk::V1BlockCoder {
 public:
  Coder(const arixv_v15b::QConfig& q, arixv_v15b::QStats* st)
      : q_(q), st_(st) {}

  bool Encode(uint32_t stage, uint32_t index, const pk::ModuleView* m,
              size_t count, const pk::Plan& plan,
              const pk::SharedMember* shared, size_t ns,
              std::vector<uint8_t>* payload) override {
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = EncodeTimed(stage, index, m, count, plan, shared, ns,
                                payload);
    st_->code_ms += std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    return ok;
  }

  bool EncodeTimed(uint32_t stage, uint32_t index, const pk::ModuleView* m,
                   size_t count, const pk::Plan& plan,
                   const pk::SharedMember* shared, size_t ns,
                   std::vector<uint8_t>* payload) {
    ++st_->block_encodes;
    if (stage == 1) {
      std::unique_ptr<ModelState> last;
      if (!EncodeBlockQ(m, count, plan, shared, ns, q_.block_fams, q_.age,
                        nullptr, 0, payload, &last, q_.id_mode,
                        q_.id_stats, q_.str_cap != 0)) {
        return false;
      }
      if (snaps_.size() <= index) {
        snaps_.resize(index + 1);
        s1_count_of_.resize(index + 1);
      }
      // The final model is the same for every plan (copies train the model
      // exactly as coding does), so the snapshot is plan-independent.
      snaps_[index] = q_.s1_fams && last
                          ? Strip(last.get(), q_.s1_fams, q_.str_cap != 0)
                          : nullptr;
      return true;
    }
    if (!(q_.s1_fams && s1_blocks_ > 0)) {
      return EncodeBlockQ(m, count, plan, shared, ns, q_.block_fams, q_.age,
                          nullptr, 0, payload, nullptr, q_.id_mode,
                          q_.id_stats, q_.str_cap != 0);
    }
    // Candidates: selector values in preference order (ties keep earlier).
    std::vector<uint32_t> cands;
    const uint32_t hub = Hub(plan, ns);
    switch (q_.select) {
      case arixv_v15b::kSelHub:
        cands = {hub};
        break;
      case arixv_v15b::kSelHubNone:
        cands = {hub};
        if (hub) cands.push_back(0);
        break;
      case arixv_v15b::kSelFirst:
        cands = {Valid(0) ? 1u : 0u};
        break;
      default:  // kSelAll
        cands.push_back(0);
        for (uint32_t i = 0; i < snaps_.size(); ++i) {
          if (Valid(i)) cands.push_back(i + 1);
        }
        break;
    }
    payload->clear();
    std::vector<uint8_t> body;
    for (size_t c = 0; c < cands.size(); ++c) {
      if (c) ++st_->block_encodes;
      const uint32_t sel = cands[c];
      const ModelState* init = sel ? snaps_[sel - 1].get() : nullptr;
      // Accounting follows the first candidate only.
      if (!EncodeBlockQ(m, count, plan, shared, ns, q_.block_fams, q_.age,
                        init, q_.s1_fams, &body, nullptr, q_.id_mode,
                        c == 0 ? q_.id_stats : nullptr, q_.str_cap != 0)) {
        return false;
      }
      std::vector<uint8_t> head;
      PutVar(head, sel);
      if (c == 0 || body.size() + head.size() < payload->size()) {
        *payload = std::move(head);
        payload->insert(payload->end(), body.begin(), body.end());
        last_sel_ = sel;
      }
    }
    return true;
  }

  void Commit(uint32_t stage, uint32_t index, bool stored,
              size_t count) override {
    if (stage == 1) {
      ++s1_blocks_;
      if (snaps_.size() <= index) {  // never coded: stored outright
        snaps_.resize(index + 1);
        s1_count_of_.resize(index + 1);
      }
      s1_count_of_[index] = static_cast<uint32_t>(count);
      if (stored) snaps_[index] = nullptr;
      if (snaps_[index]) ++st_->snapshots;
      return;
    }
    if (!stored) {
      ++st_->stage2_coded;
      if (q_.s1_fams && s1_blocks_ > 0 && last_sel_) ++st_->selected;
    }
  }

  bool DecodeStage1(uint32_t index, const std::vector<uint8_t>& payload,
                    const uint64_t* sizes, uint32_t count,
                    std::vector<pk::DecodedMember>* out) override {
    (void)index;
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = DecodeBlockQ(payload.data(), payload.size(), sizes, count, nullptr,
                        0, q_.block_fams, q_.age, nullptr, 0, out, nullptr,
                        q_.id_mode, q_.str_cap != 0);
    st_->s1_decode_ms += std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    return ok;
  }

 private:
  bool Valid(uint32_t i) const { return i < snaps_.size() && snaps_[i]; }

  // The stage-1 block whose members the plan copies most instructions
  // from (lowest on ties); with no copies, the first valid snapshot.
  uint32_t Hub(const pk::Plan& plan, size_t ns) const {
    std::vector<uint32_t> block_of;
    for (uint32_t i = 0; i < s1_count_of_.size(); ++i) {
      block_of.insert(block_of.end(), s1_count_of_[i], i);
    }
    std::vector<uint64_t> credit(snaps_.size(), 0);
    for (const auto& member : plan) {
      for (const pk::Copy& c : member) {
        if (c.base < ns && c.base < block_of.size()) {
          credit[block_of[c.base]] += c.len;
        }
      }
    }
    uint32_t best = 0;
    uint64_t best_v = 0;
    for (uint32_t i = 0; i < credit.size(); ++i) {
      if (Valid(i) && credit[i] > best_v) {
        best_v = credit[i];
        best = i + 1;
      }
    }
    if (best) return best;
    for (uint32_t i = 0; i < snaps_.size(); ++i) {
      if (Valid(i)) return i + 1;
    }
    return 0;
  }

  arixv_v15b::QConfig q_;
  arixv_v15b::QStats* st_;
  std::vector<std::unique_ptr<ModelState>> snaps_;
  std::vector<uint32_t> s1_count_of_;
  uint32_t s1_blocks_ = 0;
  uint32_t last_sel_ = 0;
};

}  // namespace v15b_impl
}  // namespace v1
}  // namespace arixv

namespace arixv_v15b {
namespace pk = ::arixv::pack;
using namespace ::arixv::v15b_impl;
using ::arixv::ModelState;

bool EncodeQ(const pk::ModuleView* modules, size_t count, uint32_t par,
             const pk::V1Tuning& tuning, const QConfig& q,
             std::vector<uint8_t>* out, QStats* stats) {
  QStats local;
  QStats& st = stats ? *stats : local;
  st = QStats{};
  if (q.age > 2) return false;
  Coder coder(q, &st);
  pk::V1Tuning tu = tuning;
  tu.coder = &coder;
  tu.wins = nullptr;
  pk::EncodeParams p;
  p.parallelism = par;
  p.bulk = pk::kBulkOff;
  p.codec_flags = pk::kCodecWarm;
  p.v1_tuning = &tu;
  pk::EncodeStats es;
  std::vector<uint8_t> v1;
  if (pk::Encode(modules, count, p, &v1, &es) != ARIXV_STATUS_OK) return false;
  st.s1_blocks = es.stage1_blocks;
  st.s2_blocks = es.stage2_blocks;
  st.stored_blocks = es.stored_blocks;
  const size_t hl = es.header_bytes;
  if (hl < 16 || hl > v1.size()) return false;
  const bool sel = q.s1_fams && es.stage1_blocks > 0;
  out->clear();
  const uint8_t* magic = q.id_mode ? kMagicC : kMagic;
  out->insert(out->end(), magic, magic + 4);
  out->push_back(1);
  out->push_back(v1[5]);
  out->push_back(static_cast<uint8_t>(pk::kCodecWarm | (sel ? 4 : 0) |
                                      (q.str_cap ? kCodecStrCap : 0) |
                                      (q.age << 4)));
  out->push_back(q.block_fams);
  out->push_back(sel ? q.s1_fams : 0);
  if (q.id_mode) out->push_back(q.id_mode);
  out->insert(out->end(), v1.begin() + 8, v1.begin() + (hl - 8));
  PutLe64(*out, pk::Fnv1a(out->data(), out->size()));
  out->insert(out->end(), v1.begin() + hl, v1.end());
  return true;
}

bool DecodeQ(const uint8_t* in, size_t size,
             std::vector<std::vector<uint8_t>>* outs, const ParallelFor& pf,
             size_t* snapshot_bytes) {
  if (snapshot_bytes) *snapshot_bytes = 0;
  if (!in || size < 10 || in[4] != 1) return false;
  const bool is_c = std::memcmp(in, kMagicC, 4) == 0;
  if (!is_c && std::memcmp(in, kMagic, 4) != 0) return false;
  const uint8_t id_mode = is_c ? in[9] : 0;
  if (is_c && id_mode == 0) return false;
  const uint8_t pack_flags = in[5], codec = in[6];
  const uint32_t block_fams = in[7], s1_fams = in[8];
  const uint8_t age = static_cast<uint8_t>((codec >> 4) & 3);
  if ((pack_flags & ~pk::kPackImplicitOrder) || !(codec & pk::kCodecWarm) ||
      (codec & ~(0x35u | kCodecStrCap)) || age > 2) {
    return false;
  }
  const bool sel_on = (codec & 4) != 0;
  const bool cap = (codec & kCodecStrCap) != 0;
  if (sel_on != (s1_fams != 0)) return false;
  size_t pos = is_c ? 10 : 9;
  uint64_t m = 0, s1 = 0, s2 = 0;
  if (!GetVar(in, size, &pos, &m) || !GetVar(in, size, &pos, &s1) ||
      !GetVar(in, size, &pos, &s2)) {
    return false;
  }
  if (m == 0 || m > pk::kMaxModules || s2 == 0 || s1 + s2 > m) return false;
  if (sel_on && s1 == 0) return false;
  std::vector<uint64_t> msize(m), mblock(m), mpos(m);
  for (uint64_t k = 0; k < m; ++k) {
    if (!GetVar(in, size, &pos, &msize[k]) ||
        !GetVar(in, size, &pos, &mblock[k]) || mblock[k] >= s1 + s2 ||
        msize[k] > UINT32_MAX) {
      return false;
    }
  }
  const uint64_t nb = s1 + s2;
  std::vector<std::vector<uint32_t>> members(nb);
  if (pack_flags & pk::kPackImplicitOrder) {
    for (uint32_t k = 0; k < m; ++k) members[mblock[k]].push_back(k);
  } else {
    for (uint64_t k = 0; k < m; ++k) {
      if (!GetVar(in, size, &pos, &mpos[k])) return false;
    }
    std::vector<uint32_t> cnt(nb, 0);
    for (uint64_t k = 0; k < m; ++k) ++cnt[mblock[k]];
    for (uint64_t b = 0; b < nb; ++b) members[b].assign(cnt[b], UINT32_MAX);
    for (uint32_t k = 0; k < m; ++k) {
      auto& mb = members[mblock[k]];
      if (mpos[k] >= mb.size() || mb[mpos[k]] != UINT32_MAX) return false;
      mb[mpos[k]] = k;
    }
  }
  std::vector<uint64_t> len(nb), stored(nb);
  for (uint64_t b = 0; b < nb; ++b) {
    uint64_t v = 0;
    if (!GetVar(in, size, &pos, &v)) return false;
    len[b] = v >> 1;
    stored[b] = v & 1;
    if (members[b].empty()) return false;
  }
  if (pos + 8 > size) return false;
  uint64_t sum = 0;
  for (int i = 0; i < 8; ++i) sum |= uint64_t{in[pos + i]} << (8 * i);
  if (sum != pk::Fnv1a(in, pos)) return false;
  pos += 8;
  std::vector<uint64_t> off(nb);
  for (uint64_t b = 0; b < nb; ++b) {
    if (len[b] > size - pos) return false;
    off[b] = pos;
    pos += len[b];
  }
  if (pos != size) return false;
  bool reuse = outs->size() == m;
  for (uint64_t k = 0; k < m && reuse; ++k) {
    reuse = (*outs)[k].size() == msize[k];
  }
  if (!reuse) {
    outs->assign(m, {});
    for (uint64_t k = 0; k < m; ++k) (*outs)[k].resize(msize[k]);
  }

  // Only the snapshots some stage-2 selector names are built (a stage-1
  // block's final model is otherwise dropped, as in v1).
  std::vector<uint8_t> needed(s1, 0);
  if (sel_on) {
    for (uint64_t b = s1; b < nb; ++b) {
      if (stored[b]) continue;
      size_t sp = 0;
      uint64_t sel = 0;
      if (!GetVar(in + off[b], len[b], &sp, &sel) || sel > s1) return false;
      if (sel) needed[sel - 1] = 1;
    }
  }
  std::atomic<bool> ok{true};
  std::vector<std::vector<pk::DecodedMember>> s1_dec(s1);
  std::vector<std::unique_ptr<ModelState>> snaps(s1);
  auto run_block = [&](uint64_t b, const pk::SharedMember* shared, size_t ns,
                       std::vector<pk::DecodedMember>* dec,
                       std::unique_ptr<ModelState>* snap) {
    const auto& mb = members[b];
    const uint8_t* p = in + off[b];
    size_t n = len[b];
    if (stored[b]) {
      uint64_t need = 0;
      for (uint32_t k : mb) need += msize[k];
      if (need != n) return false;
      dec->assign(mb.size(), {});
      for (size_t j = 0; j < mb.size(); ++j) {
        (*dec)[j].bytes.assign(p, p + msize[mb[j]]);
        p += msize[mb[j]];
      }
    } else {
      const ModelState* init = nullptr;
      if (b >= s1 && sel_on) {
        size_t sp = 0;
        uint64_t sel = 0;
        if (!GetVar(p, n, &sp, &sel)) return false;
        p += sp;
        n -= sp;
        if (sel > s1 || (sel && !snaps[sel - 1])) return false;
        init = sel ? snaps[sel - 1].get() : nullptr;
      }
      std::vector<uint64_t> sizes;
      for (uint32_t k : mb) sizes.push_back(msize[k]);
      std::unique_ptr<ModelState> last;
      if (!DecodeBlockQ(p, n, sizes.data(), static_cast<uint32_t>(mb.size()),
                        shared, ns, block_fams, age, init, s1_fams, dec,
                        b < s1 && needed[b] ? &last : nullptr, id_mode,
                        cap)) {
        return false;
      }
      if (snap && last) *snap = Strip(last.get(), s1_fams, cap);
    }
    for (size_t j = 0; j < mb.size(); ++j) {
      const pk::DecodedMember& d = (*dec)[j];
      if (d.size() != msize[mb[j]]) return false;
      if (d.size()) std::memcpy((*outs)[mb[j]].data(), d.data(), d.size());
    }
    return true;
  };
  pf(static_cast<uint32_t>(s1), [&](uint32_t b) {
    if (!run_block(b, nullptr, 0, &s1_dec[b], &snaps[b])) ok = false;
  });
  if (!ok) return false;
  std::vector<pk::SharedMember> shared;
  SharedViews(s1_dec, &shared);
  if (snapshot_bytes) {
    for (const auto& s : snaps) {
      if (s) *snapshot_bytes += ::arixv::ext_transfer::EstimateModelBytes(*s);
    }
  }
  pf(static_cast<uint32_t>(s2), [&](uint32_t i) {
    std::vector<pk::DecodedMember> dec;
    if (!run_block(s1 + i, shared.data(), shared.size(), &dec, nullptr)) {
      ok = false;
    }
  });
  return ok;
}

StrStats GetStrStats() {
  StrStats r;
  r.transfers = g_str.transfers.load();
  r.hist_copied = g_str.hist_copied.load();
  r.hist_moved = g_str.hist_moved.load();
  r.pool_copied = g_str.pool_copied.load();
  r.trims = g_str.trims.load();
  r.pool_drops = g_str.pool_drops.load();
  r.max_hist = g_str.max_hist.load();
  r.max_pool = g_str.max_pool.load();
  return r;
}

void ResetStrStats() {
  for (auto* a : {&g_str.transfers, &g_str.hist_copied, &g_str.hist_moved,
                  &g_str.pool_copied, &g_str.trims, &g_str.pool_drops,
                  &g_str.max_hist, &g_str.max_pool}) {
    a->store(0);
  }
}

bool DecodeQ(const uint8_t* in, size_t size,
             std::vector<std::vector<uint8_t>>* outs) {
  return DecodeQ(in, size, outs,
                 [](uint32_t n, const std::function<void(uint32_t)>& fn) {
                   for (uint32_t i = 0; i < n; ++i) fn(i);
                 });
}

}  // namespace arixv_v15b
