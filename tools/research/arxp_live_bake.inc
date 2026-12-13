// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
#include "arxp_live.h"
namespace arixv_trace::joint {
bool Inspect(const Bytes& p, Directory& d) {
  Header h;
  std::string err;
  if (!ParseHeader(p.data(), p.size(), &h, &err, p[3] == 'K')) return false;
  d.s1 = h.s1;
  d.offset = h.header_bytes;
  d.sizes = std::move(h.size);
  d.lengths = std::move(h.payload_len);
  d.stored = std::move(h.stored);
  d.order.resize(d.lengths.size());
  for (uint32_t i = 0; i < h.m; ++i) d.order[h.block[i]].push_back(i);
  if (!(h.pack_flags & 1))
    for (auto& o : d.order) {
      Words by_pos(o.size());
      for (auto i : o) by_pos[h.position[i]] = i;
      o.swap(by_pos);
    }
  return true;
}
Context::Context(unsigned window)
    : policy(
          rctx::MakePolicy(window == 4 ? "bwindow4" : "decl-dedup+bwindow8")) {}
void Context::Add(uint32_t before, const uint32_t* words, uint32_t n) {
  entries.push_back({before, words, n});
}
bool Context::MemberData(arixv::ResidualStream& stream,
                         const rctx::MemberView& v, size_t& cursor) {
  entries.clear();
  policy->Context(v, *this);
  size_t next = 0;
  for (size_t j = 0; j < v.num_spans; ++j) {
    auto& sp = v.spans[j];
    if (sp.copy) continue;
    while (next < entries.size() && entries[next].before <= j) {
      auto& e = entries[next++];
      stream.Observe(e.words, e.n);
    }
    cursor += sp.len;
    if (!stream.Through(cursor)) return false;
  }
  return true;
}
static bool Residual(const Trace& t, const Block& b, unsigned window,
                     Bytes& bytes) {
  Context context(window);
  Words w(b.residual_words + 5);
  size_t n = w.size() * 4;
  if (arixv_decode(t.pack.data() + b.payload_off + b.varint_bytes + b.cmd_bytes,
                   b.residual_bytes, w.data(), &n, nullptr) != ARIXV_STATUS_OK)
    return false;
  arixv::ResidualStream stream(w, bytes);
  size_t cursor = 0;
  for (uint32_t mi = b.first_member; mi < b.first_member + b.num_members;
       ++mi) {
    auto& m = t.members[mi];
    if (!m.literal_words) continue;
    rctx::MemberView v;
    v.block = b.index;
    v.member = mi;
    v.order = rctx::Order::kMember;
    auto data = reinterpret_cast<const uint32_t*>(t.modules[m.module].data());
    std::memcpy(v.header, data, 20);
    v.body_words = m.size / 4 - 5;
    std::vector<rctx::BaseView> bases;
    for (uint32_t i = 0; i < m.num_bases; ++i) {
      auto key = t.bases[m.first_base + i].member;
      auto& bm = t.members[key];
      bases.push_back(
          {key, key < b.ns, true,
           reinterpret_cast<const uint32_t*>(t.modules[bm.module].data()) + 5,
           uint32_t(bm.size / 4 - 5), bm.ids.data(), uint32_t(bm.ids.size())});
    }
    std::vector<rctx::SpanView> spans;
    for (uint32_t i = 0; i < m.num_spans; ++i) {
      auto& sp = t.spans[m.first_span + i];
      spans.push_back({sp.copy, sp.copy, sp.at, sp.len, sp.slot, sp.src,
                       sp.copy ? data + 5 + sp.at : nullptr});
    }
    v.bases = bases.data();
    v.num_bases = bases.size();
    v.spans = spans.data();
    v.num_spans = spans.size();
    if (!context.MemberData(stream, v, cursor)) return false;
  }
  return stream.Finish();
}
bool Bake(const Trace& t, Factory factory, Mode mode, Bytes& result,
          unsigned& fallbacks, Factory alt, unsigned* alt_blocks) {
  if (alt_blocks) *alt_blocks = 0;
  Bytes* out = &result;
  fallbacks = 0;
  std::vector<rm::Stage1SnapshotPtr> parts;
  rm::Stage1SnapshotPtr snapshot;
  namespace pk = ::arixv::pack;
  std::vector<pk::ModuleView> views;
  for (const auto& m : t.modules) views.push_back({m.data(), m.size()});
  std::vector<std::vector<uint32_t>> layout;
  std::vector<uint8_t> stored;
  std::vector<Bytes> payloads;
  for (const Block& b : t.blocks) {
    layout.emplace_back();
    for (uint32_t j = 0; j < b.num_members; ++j)
      layout.back().push_back(t.members[b.first_member + j].module);
    stored.push_back(b.stored);
    const auto start = t.pack.begin() + b.payload_off;
    if (b.stored) {
      payloads.emplace_back(start, start + b.payload_bytes);
      continue;
    }
    if (mode.graph && b.stage == 2 && !snapshot)
      snapshot = rm::MergeStage1Snapshots(parts);
    Bytes res;
    if (mode.window && b.residual_bytes && !Residual(t, b, mode.window, res))
      return false;
    if (res.size() >= b.residual_bytes) res.clear();
    // Encodes the block's command stream with one patch-stream factory.
    auto encode = [&](Factory f, Bytes& cmd,
                      std::unique_ptr<Tables>& tables_out) -> bool {
      auto tables_ptr = std::make_unique<Tables>(mode.graph, b.index, b.stage,
                                                snapshot.get());
      Tables& tables = *tables_ptr;
      uint32_t last = kNone;
      RangeEncoder rc(cmd);
      EncCoder enc(rc);
      Models models{};
      auto stream = f();
      uint32_t member = kNone, next = 0;
      std::vector<Words> maps;
      for (uint32_t i = b.first_symbol; i < b.first_symbol + b.num_symbols; ++i) {
        const Symbol& sym = t.symbols[i];
        if (sym.field >= kUsesRemap && sym.field <= kOvDelta) {
          if (last != sym.member) tables.Encode(rc, t, last = sym.member);
          continue;
        }
        if (sym.field < kHasPatches) {
          CodeField(
              enc, models, sym.field,
              sym.field == kResidualLen && !res.empty() ? res.size() : sym.value);
          continue;
        }
        if (sym.field != kHasPatches) continue;
        const Member& m = t.members[sym.member];
        if (member != sym.member) {
          member = sym.member;
          next = m.first_span;
          maps.assign(m.num_bases, {});
          for (uint32_t s = 0; s < m.num_bases; ++s)
            if (t.bases[m.first_base + s].remap)
              detail::BuildRemapTable(t, m.first_base + s, &maps[s]);
        }
        const uint32_t end = m.first_span + m.num_spans;
        while (next < end && !t.spans[next].copy) ++next;
        if (next == end) return false;
        const Span& sp = t.spans[next++];
        const Base& base = t.bases[m.first_base + sp.slot];
        const Member& bm = t.members[base.member];
        const auto* src = t.modules[bm.module].data() + 20 + 4ull * sp.src;
        Copy copy{member,        m.num_bases, sp.slot,       base.member,
                  sp.len,        src,         bm.ids.data(), bm.max_id,
                  maps[sp.slot], sp.src,      sp.ib,         sp.ie};
        Patches patches;
        for (uint32_t j = 0; j < sp.num_patches; ++j) {
          const Patch& patch = t.patches[sp.first_patch + j];
          patches.offsets.push_back(patch.off);
          patches.values.push_back(patch.actual);
        }
        stream->Encode(rc, copy, patches);
      }
      rc.Flush();
      tables_out = std::move(tables_ptr);
      return true;
    };
    Bytes cmd;
    std::unique_ptr<Tables> tables_used;
    if (!encode(factory, cmd, tables_used)) return false;
    bool use_alt = false;
    if (alt) {
      Bytes cmd2;
      std::unique_ptr<Tables> tables2;
      if (!encode(alt, cmd2, tables2)) return false;
      // Same residual and literal streams: the shorter command stream (and
      // its length varint) wins; ties keep the primary.
      if (cmd2.size() < cmd.size()) {
        cmd.swap(cmd2);
        tables_used = std::move(tables2);
        use_alt = true;
      }
    }
    Tables& tables = *tables_used;
    payloads.emplace_back();
    auto& payload = payloads.back();
    payload.push_back(1 | (!res.empty() ? 2 : 0) | (mode.graph ? 4 : 0) |
                      (mode.window == 8 ? 8 : 0) | (use_alt ? 16 : 0));
    size_t n = cmd.size();
    while (n >= 128) {
      payload.push_back(static_cast<uint8_t>(n | 128));
      n >>= 7;
    }
    payload.push_back(static_cast<uint8_t>(n));
    payload.insert(payload.end(), cmd.begin(), cmd.end());
    payload.insert(payload.end(), res.begin(), res.end());
    payload.insert(payload.end(),
                   start + b.varint_bytes + b.cmd_bytes +
                       (res.empty() ? 0 : b.residual_bytes),
                   start + b.payload_bytes);
    if (payload.size() >= b.payload_bytes + 1) {
      ++fallbacks;
      payload.assign(1, 0);
      payload.insert(payload.end(), start, start + b.payload_bytes);
    } else {
      if (use_alt && alt_blocks) ++*alt_blocks;
      if (mode.graph && b.stage == 1) parts.push_back(tables.Snapshot());
    }
  }
  pk::WriteContainer(pk::kVersionBulk, t.pack[6], views.data(), views.size(),
                     layout, t.s1, payloads, stored, out);
  if (result.size() >= t.pack.size())
    result = t.pack;
  else
    result[3] = 'K';
  return true;
}

}  // namespace arixv_trace::joint
