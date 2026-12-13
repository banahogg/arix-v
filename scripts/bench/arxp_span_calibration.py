#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Calibrate ARXP v2 span-planning cost estimates against traced packs (RESEARCH ONLY).

Reads `.arxt` trace files through `arixv_arxp_trace jsonl` (and optionally
`replay --exp accounting --json`), comparing the encoder's integer milli-byte
heuristics (`PatchBytesMb`, span split overhead, `res_word_bytes`) against:
  - exact traced command-stream model costs (`model`, decoder-available);
  - actual emitted residual and command bytes (`actual`, decoder-available);
  - standalone ARX2 per-word estimates (`oracle`, encoder-side only).

Usage:
    python3 scripts/bench/arxp_span_calibration.py \
        --trace-bin build/research/arixv_arxp_trace \
        build/traces/*.arxt
"""

import argparse
import json
import math
import os
import statistics
import subprocess
import sys
from collections import defaultdict


def bit_width(v: int) -> int:
    return 0 if v == 0 else v.bit_length()


def zigzag_i32(d: int) -> int:
    d &= 0xFFFFFFFF
    if d & 0x80000000:
        s = d - 0x100000000
    else:
        s = d
    return ((s << 1) ^ (s >> 31)) & 0xFFFFFFFF


def patch_pos_est_mb(skip: int, model: str = "calibrated") -> int:
    if model == "old":
        sbw = bit_width(skip + 1)
        skip_bits = 2 if skip == 0 else sbw + 2
        return skip_bits * 125
    if skip == 0:
        return 180
    sbw = bit_width(skip + 1)
    if sbw == 2:
        return 275
    return 200 * sbw


def patch_val_est_mb(delta: int, same_delta: bool, model: str = "calibrated") -> int:
    if model == "old":
        if same_delta:
            return 125
        z = zigzag_i32(delta)
        bw = bit_width(z)
        val_bits = 33 if bw >= 32 else bw + 4
        return (1 + val_bits) * 125
    if same_delta:
        return 65
    z = zigzag_i32(delta)
    bw = bit_width(z)
    if bw >= 32:
        return 4700
    if bw <= 16:
        return 280 + 130 * bw
    return 2360 + 230 * (bw - 16)


def patch_est_mb(skip: int, delta: int, same_delta: bool, model: str = "calibrated") -> int:
    return patch_pos_est_mb(skip, model) + patch_val_est_mb(delta, same_delta, model)


def load_jsonl(trace_bin: str, arxt_path: str):
    proc = subprocess.run(
        [trace_bin, "jsonl", arxt_path],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    meta = {}
    pack = {}
    blocks = {}
    members = {}
    spans = {}
    patches_by_span = defaultdict(list)
    spans_by_member = defaultdict(list)
    members_by_block = defaultdict(list)

    for line in proc.stdout.splitlines():
        if not line:
            continue
        rec = json.loads(line)
        t = rec["type"]
        if t == "meta":
            meta = rec.get("meta") or {}
        elif t == "pack":
            pack = rec
        elif t == "block":
            blocks[rec["block"]] = rec
        elif t == "member":
            members[rec["member"]] = rec
            members_by_block[rec["block"]].append(rec)
        elif t == "span":
            spans[rec["span"]] = rec
            spans_by_member[rec["member"]].append(rec)
        elif t == "patch":
            patches_by_span[rec["span"]].append(rec)

    return meta, pack, blocks, members, spans, spans_by_member, patches_by_span, members_by_block


def analyze_trace(trace_bin: str, arxt_path: str, model: str = "calibrated"):
    (meta, pack, blocks, members, spans, spans_by_member,
     patches_by_span, members_by_block) = load_jsonl(trace_bin, arxt_path)

    # ---- Decoder-available (model / actual) patch calibration ----
    n_patches = 0
    n_same = 0
    n_diff = 0
    n_first_in_span = 0
    n_first_same_carry = 0  # first patch of span hits pdelta carried from an earlier span!
    n_skip0 = 0

    pos_model_mb = 0.0
    pos_est_mb = 0.0
    pos_est_skip1_mb = 0.0  # what fixed skip=1 (backward extension) would predict
    val_model_mb = 0.0
    val_est_mb = 0.0
    same_model_mb = 0.0
    same_est_mb = 0.0
    diff_model_mb = 0.0
    diff_est_mb = 0.0

    # Per-patch absolute error stats (mB)
    tot_abs_err = 0.0
    pos_abs_err = 0.0
    val_abs_err = 0.0
    skip1_pos_abs_err = 0.0
    first_pos_model_mb = 0.0
    first_pos_est_mb = 0.0
    subseq_pos_model_mb = 0.0
    subseq_pos_est_mb = 0.0
    subseq_pos_skip1_mb = 0.0

    # Buckets by zigzag delta bit-width (non-same patches)
    bw_buckets = defaultdict(lambda: [0, 0.0, 0.0])  # count, model_mb, est_mb
    skip_buckets = defaultdict(lambda: [0, 0.0, 0.0])  # count, model_mb, est_mb

    # Span framing costs (model bits -> mB)
    lit_spans = 0
    lit_frame_mb = 0.0
    copy_spans_exp = 0
    copy_exp_frame_mb = 0.0
    copy_spans_off = 0
    copy_off_frame_mb = 0.0
    copy_spans_patched = 0
    copy_spans_unpatched = 0

    for mid, m in members.items():
        if m["kind"] != "delta":
            continue
        m_spans = spans_by_member[mid]
        slot_seen_patch = set()
        for sp in m_spans:
            sp_patches = patches_by_span[sp["span"]]
            patch_bits = sum(p["pos_bits"] + p["value_bits"] for p in sp_patches)
            frame_mb = (sp["bits"] - patch_bits) * 125.0
            if not sp["copy"]:
                lit_spans += 1
                lit_frame_mb += frame_mb
                continue
            if sp["src_expected"]:
                copy_spans_exp += 1
                copy_exp_frame_mb += frame_mb
            else:
                copy_spans_off += 1
                copy_off_frame_mb += frame_mb
            if sp_patches:
                copy_spans_patched += 1
            else:
                copy_spans_unpatched += 1

            prev_off = 0
            for idx, pt in enumerate(sp_patches):
                skip = pt["off"] if idx == 0 else pt["off"] - prev_off - 1
                prev_off = pt["off"]
                same = pt["same_delta"]
                delta = pt["delta"]

                pm = pt["pos_bits"] * 125.0
                vm = pt["value_bits"] * 125.0
                pe = float(patch_pos_est_mb(skip, model))
                pe1 = float(patch_pos_est_mb(1, model))
                ve = float(patch_val_est_mb(delta, same, model))

                n_patches += 1
                if skip == 0:
                    n_skip0 += 1
                pos_model_mb += pm
                pos_est_mb += pe
                pos_est_skip1_mb += pe1
                val_model_mb += vm
                val_est_mb += ve
                pos_abs_err += abs(pe - pm)
                val_abs_err += abs(ve - vm)
                tot_abs_err += abs((pe + ve) - (pm + vm))
                skip1_pos_abs_err += abs(pe1 - pm)

                if idx == 0:
                    n_first_in_span += 1
                    first_pos_model_mb += pm
                    first_pos_est_mb += pe
                    if same and sp["slot"] in slot_seen_patch:
                        n_first_same_carry += 1
                else:
                    subseq_pos_model_mb += pm
                    subseq_pos_est_mb += pe
                    subseq_pos_skip1_mb += pe1

                if same:
                    n_same += 1
                    same_model_mb += vm
                    same_est_mb += ve
                else:
                    n_diff += 1
                    diff_model_mb += vm
                    diff_est_mb += ve
                    bw = bit_width(zigzag_i32(delta))
                    bkt = "1..4" if bw <= 4 else "5..8" if bw <= 8 else "9..16" if bw <= 16 else "17..31" if bw <= 31 else "32"
                    bw_buckets[bkt][0] += 1
                    bw_buckets[bkt][1] += vm
                    bw_buckets[bkt][2] += ve

                sbkt = "0" if skip == 0 else "1..3" if skip <= 3 else "4..15" if skip <= 15 else "16..63" if skip <= 63 else "64+"
                skip_buckets[sbkt][0] += 1
                skip_buckets[sbkt][1] += pm
                skip_buckets[sbkt][2] += pe
            if sp_patches:
                slot_seen_patch.add(sp["slot"])

    # ---- Residual calibration (actual bytes vs oracle-standalone bpw estimate) ----
    res_words_total = 0
    res_bytes_actual = 0
    res_est_mb_oracle = 0.0  # uses oracle_standalone_bytes (encoder-side standalone ARX2)
    res_blocks_with_res = 0
    have_oracle = False
    for bid, blk in blocks.items():
        if blk["stored"] or blk["residual_words"] == 0:
            continue
        res_blocks_with_res += 1
        res_words_total += blk["residual_words"]
        res_bytes_actual += blk["residual_bytes"]
        for m in members_by_block[bid]:
            if m["kind"] != "delta" or m["literal_words"] == 0:
                continue
            if "oracle_standalone_bytes" in m:
                have_oracle = True
                body_w = (m["size"] // 4 - 5) if m["size"] >= 20 else 0
                raw_bpw = (m["oracle_standalone_bytes"] * 1000 // body_w) if body_w else 550
                bpw = min(1100, max(300, raw_bpw))
                res_word_est = max(550, bpw * 135 // 100) if model == "old" else max(600, bpw * 125 // 100)
                res_est_mb_oracle += m["literal_words"] * res_word_est

    cmd_actual_bytes = sum(b["cmd_bytes"] for b in blocks.values() if not b["stored"])
    cmd_model_bytes = sum(b["cmd_model_bits"] for b in blocks.values() if not b["stored"]) / 8.0
    varint_bytes = sum(b["varint_bytes"] for b in blocks.values() if not b["stored"])

    return {
        "file": os.path.basename(arxt_path),
        "meta": meta,
        "pack_bytes": pack["bytes"],
        "cmd_actual_bytes": cmd_actual_bytes,
        "cmd_model_bytes": cmd_model_bytes,
        "varint_bytes": varint_bytes,
        "n_patches": n_patches,
        "n_same": n_same,
        "n_diff": n_diff,
        "n_skip0": n_skip0,
        "n_first_in_span": n_first_in_span,
        "n_first_same_carry": n_first_same_carry,
        "pos_model_mb": pos_model_mb,
        "pos_est_mb": pos_est_mb,
        "pos_est_skip1_mb": pos_est_skip1_mb,
        "val_model_mb": val_model_mb,
        "val_est_mb": val_est_mb,
        "same_model_mb": same_model_mb,
        "same_est_mb": same_est_mb,
        "diff_model_mb": diff_model_mb,
        "diff_est_mb": diff_est_mb,
        "pos_abs_err": pos_abs_err,
        "val_abs_err": val_abs_err,
        "tot_abs_err": tot_abs_err,
        "skip1_pos_abs_err": skip1_pos_abs_err,
        "first_pos_model_mb": first_pos_model_mb,
        "first_pos_est_mb": first_pos_est_mb,
        "subseq_pos_model_mb": subseq_pos_model_mb,
        "subseq_pos_est_mb": subseq_pos_est_mb,
        "subseq_pos_skip1_mb": subseq_pos_skip1_mb,
        "bw_buckets": dict(bw_buckets),
        "skip_buckets": dict(skip_buckets),
        "lit_spans": lit_spans,
        "lit_frame_mb": lit_frame_mb,
        "copy_spans_exp": copy_spans_exp,
        "copy_exp_frame_mb": copy_exp_frame_mb,
        "copy_spans_off": copy_spans_off,
        "copy_off_frame_mb": copy_off_frame_mb,
        "copy_spans_patched": copy_spans_patched,
        "copy_spans_unpatched": copy_spans_unpatched,
        "res_blocks": res_blocks_with_res,
        "res_words": res_words_total,
        "res_bytes_actual": res_bytes_actual,
        "have_oracle": have_oracle,
        "res_est_mb_oracle": res_est_mb_oracle,
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--trace-bin", default="build/research/arixv_arxp_trace")
    ap.add_argument("--model", choices=("calibrated", "old"), default="calibrated",
                    help="cost-estimate model to compare against traced bits")
    ap.add_argument("--json", action="store_true", help="emit per-trace JSON lines")
    ap.add_argument("traces", nargs="+", help=".arxt trace files")
    args = ap.parse_args()

    results = [analyze_trace(args.trace_bin, p, args.model) for p in args.traces]
    if args.json:
        for r in results:
            print(json.dumps(r))
        return

    print("## Per-trace patch & residual calibration (milli-bytes/item)")
    print("Labels: model = traced adaptive model bits; actual = emitted pack bytes; oracle = standalone ARX2 bpw estimate.\n")
    print(f"{'trace':28s} {'packB':>7s} {'patches':>7s} {'pos_mod':>7s} {'pos_est':>7s} {'val_mod':>7s} {'val_est':>7s} {'tot_err':>7s} {'same%':>5s} {'carry%':>6s} {'litFrm':>6s} {'cpOff':>6s} {'resAct':>6s} {'resEst*':>7s}")
    agg_bw = defaultdict(lambda: [0, 0.0, 0.0])
    agg_sk = defaultdict(lambda: [0, 0.0, 0.0])
    for r in results:
        np = max(1, r["n_patches"])
        pm = r["pos_model_mb"] / np
        pe = r["pos_est_mb"] / np
        vm = r["val_model_mb"] / np
        ve = r["val_est_mb"] / np
        terr = (r["pos_est_mb"] + r["val_est_mb"] - r["pos_model_mb"] - r["val_model_mb"]) / np
        same_pct = 100.0 * r["n_same"] / np
        carry_pct = 100.0 * r["n_first_same_carry"] / max(1, r["n_first_in_span"])
        lf = r["lit_frame_mb"] / max(1, r["lit_spans"])
        cof = r["copy_off_frame_mb"] / max(1, r["copy_spans_off"])
        res_act = (r["res_bytes_actual"] * 1000.0 / r["res_words"]) if r["res_words"] else 0.0
        res_est = (r["res_est_mb_oracle"] / r["res_words"]) if (r["have_oracle"] and r["res_words"]) else 0.0
        print(f"{r['file']:28s} {r['pack_bytes']:7d} {r['n_patches']:7d} {pm:7.0f} {pe:7.0f} {vm:7.0f} {ve:7.0f} {terr:+7.0f} {same_pct:4.1f}% {carry_pct:5.1f}% {lf:6.0f} {cof:6.0f} {res_act:6.0f} {res_est:7.0f}")
        for k, v in r["bw_buckets"].items():
            agg_bw[k][0] += v[0]; agg_bw[k][1] += v[1]; agg_bw[k][2] += v[2]
        for k, v in r["skip_buckets"].items():
            agg_sk[k][0] += v[0]; agg_sk[k][1] += v[1]; agg_sk[k][2] += v[2]

    # Aggregate breakdown
    tot_p = sum(r["n_patches"] for r in results)
    tot_first = sum(r["n_first_in_span"] for r in results)
    tot_sub = tot_p - tot_first
    tot_same = sum(r["n_same"] for r in results)
    tot_diff = sum(r["n_diff"] for r in results)
    tot_carry = sum(r["n_first_same_carry"] for r in results)
    tot_lit_s = sum(r["lit_spans"] for r in results)
    tot_cp_exp = sum(r["copy_spans_exp"] for r in results)
    tot_cp_off = sum(r["copy_spans_off"] for r in results)

    print("\n## Aggregate calibration across all traces (decoder-available model vs planner estimate)")
    if tot_p:
        print(f"Patches total: {tot_p} (same_delta={tot_same} [{100*tot_same/tot_p:.1f}%], diff={tot_diff}, first-in-span={tot_first}, first-span carry hits={tot_carry} [{100*tot_carry/max(1,tot_first):.1f}%])")
        print(f"  pos (model vs est):   {sum(r['pos_model_mb'] for r in results)/tot_p:.0f} vs {sum(r['pos_est_mb'] for r in results)/tot_p:.0f} mB/patch (MAE {sum(r['pos_abs_err'] for r in results)/tot_p:.0f} mB)")
        print(f"  pos first-in-span:    {sum(r['first_pos_model_mb'] for r in results)/max(1,tot_first):.0f} vs {sum(r['first_pos_est_mb'] for r in results)/max(1,tot_first):.0f} mB/patch")
        print(f"  pos subsequent:       {sum(r['subseq_pos_model_mb'] for r in results)/max(1,tot_sub):.0f} vs {sum(r['subseq_pos_est_mb'] for r in results)/max(1,tot_sub):.0f} mB/patch (fixed skip=1 est: {sum(r['subseq_pos_skip1_mb'] for r in results)/max(1,tot_sub):.0f} mB)")
        print(f"  val same_delta:       {sum(r['same_model_mb'] for r in results)/max(1,tot_same):.0f} vs {sum(r['same_est_mb'] for r in results)/max(1,tot_same):.0f} mB/patch")
        print(f"  val diff_delta:       {sum(r['diff_model_mb'] for r in results)/max(1,tot_diff):.0f} vs {sum(r['diff_est_mb'] for r in results)/max(1,tot_diff):.0f} mB/patch")
        print(f"  total patch (m vs e): {(sum(r['pos_model_mb']+r['val_model_mb'] for r in results))/tot_p:.0f} vs {(sum(r['pos_est_mb']+r['val_est_mb'] for r in results))/tot_p:.0f} mB/patch (MAE {sum(r['tot_abs_err'] for r in results)/tot_p:.0f} mB)")

    print("\n## Patch skip buckets (model vs PatchBytesMb position estimate):")
    for k in ("0", "1..3", "4..15", "16..63", "64+"):
        cnt, mm, em = agg_sk[k]
        if cnt:
            print(f"  skip {k:6s}: n={cnt:7d} ({100*cnt/tot_p:4.1f}%)  model={mm/cnt:6.0f} mB  est={em/cnt:6.0f} mB  err={(em-mm)/cnt:+6.0f} mB")

    print("\n## Non-same patch zigzag bit-width buckets (model vs PatchBytesMb value estimate):")
    for k in ("1..4", "5..8", "9..16", "17..31", "32"):
        cnt, mm, em = agg_bw[k]
        if cnt:
            print(f"  bw   {k:6s}: n={cnt:7d} ({100*cnt/max(1,tot_diff):4.1f}%)  model={mm/cnt:6.0f} mB  est={em/cnt:6.0f} mB  err={(em-mm)/cnt:+6.0f} mB")

    print("\n## Span framing (decoder-available model bits -> mB, excluding patches):")
    if tot_lit_s:
        lf = sum(r["lit_frame_mb"] for r in results) / tot_lit_s
        print(f"  literal span framing:       n={tot_lit_s:6d}  mean={lf:6.0f} mB")
    if tot_cp_exp:
        ce = sum(r["copy_exp_frame_mb"] for r in results) / tot_cp_exp
        print(f"  copy span (src_expected):   n={tot_cp_exp:6d}  mean={ce:6.0f} mB")
    if tot_cp_off:
        co = sum(r["copy_off_frame_mb"] for r in results) / tot_cp_off
        print(f"  copy span (src_delta):      n={tot_cp_off:6d}  mean={co:6.0f} mB")
    if tot_lit_s and tot_cp_off:
        split_est = 3200 if args.model == "old" else 3950
        print(f"  implied interior split (lit + copy_off): {lf + co:.0f} mB (planner split_cost = {split_est} mB)")


if __name__ == "__main__":
    main()
