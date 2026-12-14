// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
//
// RESEARCH ONLY (docs/development/arxp-v15c.md): the v1 block hook with
// configurable ID restoration for copied instructions. Included by
// arxp_v15b_codec.cpp inside arixv::v1::v15b_impl. With id mode 0 it codes
// exactly what pack_codec::Hook codes (the v1 restoration).
//
// v1 restoration, per ID word of a copied instruction (role 1 def, 2 use),
// with base word b, the block's per-(target, base) correspondence table and
// the running delta d of the (target, base) pair:
//   [has an entry m for b] map-hit bit (t == m)
//   delta-hit bit (t == b + d), context `has`
//   explicit: gamma(zigzag(t - (b + d)))
// then m := t, d := t - b.
//
// Mode bits (all decoder-available, causal within the member; the target's
// own state is reset per member):
//   kIdSkip   no delta bit when the map entry equals b + d (a map miss
//             then implies a delta miss).
//   kIdAgree  map-hit context: whether m == b + d.
//   kIdHist   map-hit and delta-hit contexts: the previous restoration
//             outcome of the same role in this member (map / delta / other).
//   kIdFresh  for defs, after the map and delta: a bit for t == F, the
//             member's next fresh ID (1 + the largest ID word so far),
//             skipped when F equals a candidate already rejected.
//   kIdNear   after the map and delta (and fresh): a bit for t == N, the
//             neighbour prediction m(b - 1) + 1 (else m(b + 1) - 1), when
//             such an entry exists and N is a new candidate.
//   kIdNearWide   kIdNear searches m(b - j) + j for j = 1..4, then
//             m(b + j) - j for j = 1..2, taking the first entry found.
//   kIdExplCtx    explicit-residual gamma context: whether b had a map
//             entry (the map then missed).
//   kIdDefDelta   defs predict with a running delta updated by defs only
//             (per target and base); uses keep the shared delta.

enum : uint8_t {
  kIdSkip = 1,
  kIdAgree = 2,
  kIdHist = 4,
  kIdFresh = 8,
  kIdNear = 16,
  kIdNearWide = 32,
  kIdExplCtx = 64,
  kIdDefDelta = 128,
};

// Per (target, base) role deltas (kIdDefDelta), stamped with
// the target like pack_codec::CopyMap.
struct RoleDeltas {
  uint32_t stamp = 0;
  uint32_t d[3] = {0, 0, 0};
};

using ::arixv_v15b::IdStats;

struct SigC {
  Prob map_hit[3][2][3];
  Prob delta_hit[3][2][3];
  Prob fresh[3];
  Prob near[3];
  pack_codec::GammaModel explicit_id[3];
  pack_codec::GammaModel explicit_has[3];
  std::vector<RoleDeltas> rd;  // per member of the block's global space
};

inline int64_t BitCost(const Prob& p, bool bit) {
  using namespace pack_codec;
  const uint32_t v = p.value();
  const uint32_t c = bit ? kProbScale - v : v;
  return Log2Q16(kProbScale) - Log2Q16(c);
}
inline int64_t GammaCost(const pack_codec::GammaModel& g, uint32_t v) {
  using namespace pack_codec;
  GammaModel copy = g;
  CostBits cb;
  CodeGamma(cb, copy, v);
  return cb.total;
}

template <class Bits>
struct HookC : pack_codec::Hook<Bits> {
  using Base_ = pack_codec::Hook<Bits>;
  uint8_t mode = 0;
  SigC* sc = nullptr;
  IdStats* st = nullptr;  // encoder analysis only
  // Member state (reset per member: the hook lives for one member).
  uint32_t max_id = 0;
  uint32_t last_def = 0;
  uint8_t last_out[3] = {0, 0, 0};  // 0 map, 1 delta, 2 other

  void Track(size_t start, size_t end) {
    for (size_t i = start; i < end; ++i) {
      const uint8_t r = this->roles[i];
      if (!r) continue;
      const uint32_t w = this->target[5 + i];
      if (w > max_id) max_id = w;
      if (r == 1) last_def = w;
    }
  }

  void AfterInstruction(size_t start, size_t end) {
    Base_::AfterInstruction(start, end);
    Track(start, end);
  }

  template <class Gm>
  uint32_t Gamma(Bits& bits, Gm& g, uint32_t v, int role, int slot) {
    if constexpr (Bits::kEncoding) {
      if (st) st->bits[role][slot] += GammaCost(g, v);
    }
    return pack_codec::CodeGamma(bits, g, v);
  }
  bool Bit(Bits& bits, Prob& p, bool b, int role, int slot) {
    if constexpr (Bits::kEncoding) {
      if (st) st->bits[role][slot] += BitCost(p, b);
    }
    return bits.CodeBit(p, b);
  }

  uint32_t RestoreId(Bits& bits, uint32_t base, pack_codec::CopyMap& cm,
                     int role, uint32_t b, uint32_t t_enc) {
    using namespace pack_codec;
    uint32_t mapped = 0;
    size_t at = 0;
    IdTable& tab = (*this->ids)[base];
    const uint32_t stamp = this->k + 1;
    const bool has = tab.Find(b, stamp, &mapped, &at);
    const bool enc = Bits::kEncoding;
    RoleDeltas& rdl = sc->rd[base];
    if (rdl.stamp != stamp) rdl = RoleDeltas{stamp, {0, 0, 0}};
    uint32_t& dref = (mode & kIdDefDelta) && role == 1 ? rdl.d[role]
                                                        : cm.delta;
    const uint32_t dp = b + dref;
    const bool agree = has && mapped == dp;
    const int hist = (mode & kIdHist) ? last_out[role] : 0;
    int outcome = 4;
    uint32_t t = 0;
    if (enc && st) {
      if (has) {
        ++st->has_entry[role];
        if (agree) {
          ++st->agree[role];
          if (mapped == t_enc) ++st->agree_hit[role];
        }
      }
    }
    Prob& pm = mode ? sc->map_hit[role][(mode & kIdAgree) && agree][hist]
                    : this->sig->map_hit[role];
    if (has && Bit(bits, pm, enc && mapped == t_enc, role, 0)) {
      t = mapped;
      outcome = 0;
    } else {
      const bool skip = (mode & kIdSkip) && agree;
      if (enc && st && agree && !(mode & kIdSkip)) {
        st->wasted_delta[role] +=
            BitCost(this->sig->delta_hit[role][has ? 1 : 0], false);
      }
      Prob& pd = mode ? sc->delta_hit[role][has ? 1 : 0][hist]
                      : this->sig->delta_hit[role][has ? 1 : 0];
      if (!skip && Bit(bits, pd, enc && dp == t_enc, role, 1)) {
        t = dp;
        outcome = 1;
      } else {
        // Rejected so far: m (if has), b + d.
        auto rejected = [&](uint32_t v) {
          return (has && v == mapped) || v == dp;
        };
        const uint32_t fresh = max_id + 1;
        bool done = false;
        if ((mode & kIdFresh) && role == 1 && !rejected(fresh)) {
          if (Bit(bits, sc->fresh[role], enc && fresh == t_enc, role, 2)) {
            t = fresh;
            outcome = 2;
            done = true;
          }
        }
        if (!done && (mode & kIdNear)) {
          uint32_t near = 0, v = 0;
          size_t a2 = 0;
          bool hn = false;
          const uint32_t below = (mode & kIdNearWide) ? 4 : 1;
          const uint32_t above = (mode & kIdNearWide) ? 2 : 1;
          for (uint32_t j = 1; j <= below && !hn; ++j) {
            if (tab.Find(b - j, stamp, &v, &a2)) {
              hn = true;
              near = v + j;
            }
          }
          for (uint32_t j = 1; j <= above && !hn; ++j) {
            if (tab.Find(b + j, stamp, &v, &a2)) {
              hn = true;
              near = v - j;
            }
          }
          const bool fresh_tried = (mode & kIdFresh) && role == 1;
          if (hn && !rejected(near) && !(fresh_tried && near == fresh)) {
            if (Bit(bits, sc->near[role], enc && near == t_enc, role, 3)) {
              t = near;
              outcome = 3;
              done = true;
            }
          }
        }
        if (!done) {
          const uint32_t ref = dp;
          GammaModel& g = !mode ? this->sig->explicit_id[role]
                          : (mode & kIdExplCtx) && has ? sc->explicit_has[role]
                                                       : sc->explicit_id[role];
          const uint32_t z = Gamma(bits, g, enc ? ZigZag(t_enc - ref) : 0u,
                                   role, 4);
          t = ref + UnZigZag(z);
          if (enc && st) {
            uint32_t v = 0;
            size_t a2 = 0;
            if (t_enc == fresh) ++st->would[role][0];
            if (tab.Find(b - 1, stamp, &v, &a2) && v + 1 == t_enc) {
              ++st->would[role][1];
            }
            if (tab.Find(b + 1, stamp, &v, &a2) && v - 1 == t_enc) {
              ++st->would[role][2];
            }
            if (b + rdl.d[role] == t_enc) ++st->would[role][3];
            if (last_def + 1 == t_enc) ++st->would[role][4];
            const int32_t r = static_cast<int32_t>(t_enc - ref);
            if (r >= -2 && r <= 2) ++st->explicit_small[role];
          }
        }
      }
    }
    if (enc && st) ++st->n[role][outcome];
    tab.Set(at, b, stamp, t);
    cm.delta = t - b;
    rdl.d[role] = t - b;
    last_out[role] = outcome == 0 ? 0 : outcome == 1 ? 1 : 2;
    if (t > max_id) max_id = t;
    if (role == 1) last_def = t;
    return t;
  }

  // pack_codec::Hook::BeforeInstruction with RestoreId above (and
  // signalling accounting).
  template <class IO>
  ARIXV_NOINLINE int BeforeInstruction(ModelState& model, Bits& bits, IO& io,
                                       size_t body_words, size_t& body_pos,
                                       InstructionCarry& c) {
    using namespace pack_codec;
    if (!this->copies_allowed) return 0;
    const Copy* want = nullptr;
    if constexpr (Bits::kEncoding) {
      if (this->next < this->plan_count &&
          this->plan[this->next].at == this->inst_index) {
        want = &this->plan[this->next];
      }
      if (this->next < this->plan_count &&
          this->plan[this->next].at < this->inst_index) {
        return -1;
      }
      if (st) {
        st->copy_bits[0] +=
            BitCost(this->sig->start[this->prev_copied], want != nullptr);
      }
    }
    if (!bits.CodeBit(this->sig->start[this->prev_copied], want != nullptr)) {
      return 0;
    }
    std::vector<pack_codec::Base>& bs = *this->bases;
    const bool rep_ok =
        this->rep_valid && this->rep_pos < bs[this->rep_base].nframes;
    bool is_rep = false;
    if (rep_ok) {
      const bool v = Bits::kEncoding && want &&
                     want->base == this->rep_base &&
                     want->pos == this->rep_pos;
      if constexpr (Bits::kEncoding) {
        if (st) st->copy_bits[1] += BitCost(this->sig->rep, v);
      }
      is_rep = bits.CodeBit(this->sig->rep, v);
    }
    uint32_t base, pos;
    const uint32_t k = this->k;
    if (is_rep) {
      base = this->rep_base;
      pos = this->rep_pos;
    } else {
      if constexpr (Bits::kEncoding) {
        if (want->base >= k || !bs[want->base].valid) return -1;
        if (st) {
          st->copy_bits[2] += GammaCost(this->sig->base_dist, k - want->base);
          st->copy_bits[3] += int64_t{static_cast<int>(
                                  pack_codec::BitWidth(bs[want->base].nframes - 1))}
                              << 16;
        }
      }
      const uint32_t d = CodeGamma(bits, this->sig->base_dist,
                                   Bits::kEncoding ? k - want->base : 0);
      if (d == 0 || d > k) return -1;
      base = k - d;
      if (!bs[base].valid || bs[base].nframes == 0) return -1;
      const uint32_t n = bs[base].nframes;
      const int nb = static_cast<int>(pack_codec::BitWidth(n - 1));
      pos = bits.CodeBitsDirect(Bits::kEncoding ? want->pos : 0u, nb);
      if (pos >= n) return -1;
    }
    const pack_codec::Base& B = bs[base];
    const uint32_t n = B.nframes;
    GammaModel& lm = is_rep ? this->sig->len_rep : this->sig->len_new;
    if constexpr (Bits::kEncoding) {
      if (st) {
        st->copy_bits[4] += GammaCost(lm, want->len);
        ++st->copies;
        st->copied_insts += want->len;
      }
    }
    const uint32_t len = CodeGamma(bits, lm, Bits::kEncoding ? want->len : 0u);
    if (len == 0 || len > n - pos) return -1;
    TrainBits train;
    TrainIO tio(this->target);
    CopyMap& cm = (*this->maps)[base];
    if (cm.stamp != k + 1) cm = CopyMap{k + 1, 0};
    for (uint32_t j = 0; j < len; ++j) {
      const uint32_t fb = B.starts[pos + j], fe = B.starts[pos + j + 1];
      if (fe < fb || fe > B.nwords - 5) return -1;
      const Frame f{fb, fe - fb};
      if (f.nwords > body_words - body_pos) return -1;
      this->restored.resize(f.nwords);
      for (uint32_t wi = 0; wi < f.nwords; ++wi) {
        const uint32_t bw = B.words[5 + f.begin + wi];
        const uint8_t role = B.mask[f.begin + wi];
        if (role > 2) return -1;
        uint32_t tw = 0;
        if constexpr (Bits::kEncoding) {
          tw = this->target[5 + body_pos + wi];
          if (role == 0 && tw != bw) return -1;
          if (st && role) ++st->copied_words;
        }
        this->restored[wi] =
            role == 0 ? bw : RestoreId(bits, base, cm, role, bw, tw);
      }
      for (uint32_t wi = 0; wi < f.nwords; ++wi) {
        io.EmitBodyWord(this->restored[wi]);
      }
      const size_t start = body_pos;
      if (this->adapt) {
        CodeInstruction(model, train, tio, body_words, body_pos, c, *this);
      } else {
        TrackInstruction(model, this->target, body_words, body_pos, c,
                         this->roles.data());
      }
      if (body_pos != start + f.nwords) return -1;
      this->frames.push_back({static_cast<uint32_t>(start), f.nwords});
      ++this->inst_index;
    }
    if constexpr (Bits::kEncoding) {
      if (want->len != len || want->pos != pos || want->base != base) {
        return -1;
      }
      ++this->next;
    }
    this->rep_valid = true;
    this->rep_base = base;
    this->rep_pos = pos + len;
    this->prev_copied = 1;
    return 1;
  }
};

// pack_codec::CodeModuleStructural for HookC (that one takes the base hook
// type, which would bypass the overrides above).
template <class Bits, class IO>
arixv_status CodeModuleStructuralC(ModelState& model, Bits& bits, IO& io,
                                   size_t word_count, HookC<Bits>& hook) {
  hook.roles.assign(word_count - 5, 0);
  return CodeModule(model, bits, io, word_count, hook);
}
