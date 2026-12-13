#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Run and summarize ARXP v2 causal remap encoding experiments (RESEARCH ONLY).

Usage:
  python3 scripts/bench/arxp_remap_summary.py \
      --bin build/research/arixv_arxp_remap_exp \
      --trace-dir /home/esw/dev/arix-v/build/budget-71039d5 \
      [--split dev|holdout|all] [--widths p1,p8,p16] [--json-out FILE]
"""

import argparse
import json
import os
import subprocess
import sys

DEV_PACKS = [
    "0ad", "angle", "lumos", "quake3e",
    "sascha_glsl", "sascha_slang", "wicked", "xenia",
]
HOLDOUT_PACKS = ["sascha_hlsl", "skia"]
ALL_PACKS = sorted(DEV_PACKS + HOLDOUT_PACKS)

KEY_EXPS = [
    "remap-baseline",
    "remap-oracle-bounds",
    "remap-local-exact",
    "remap-prior-exact-block",
    "remap-control-id64",
    "remap-prior-block-rmonly",
    "remap-prior-block-full",
    "remap-prior-s1s2-rmonly",
    "remap-prior-s1s2-full",
    "remap-prior-s1s2-norank",
    "remap-prior-s1s2-1cand",
    "remap-control-idinf",
    "remap-prior-s1s2-gapinf",
]


def run_trace(binary, path, exps):
    out = subprocess.check_output(
        [binary, "replay", path, "--exp", ",".join(exps), "--json"],
        text=True,
    )
    res = {"pack_bytes": 0, "exp": {}}
    for line in out.strip().splitlines():
        rec = json.loads(line)
        res["pack_bytes"] = rec["pack_bytes"]
        res["exp"][rec["experiment"]] = {r["name"]: r for r in rec["rows"]}
    return res


def val(rec, exp, row, default=0.0):
    r = rec["exp"].get(exp, {}).get(row)
    return default if r is None else r["value"]


def pct(v, denom):
    return 100.0 * v / denom if denom else 0.0


def aggregate_group(data, packs, width):
    agg = {
        "pack_bytes": 0,
        "baseline_remap": 0.0,
        "oracle_zero": 0.0,
        "oracle_base_stat0": 0.0,
        "oracle_xb_adapt": 0.0,
        "oracle_xb_stat0": 0.0,
        "exps": {},
    }
    for e in KEY_EXPS:
        if e in ("remap-baseline", "remap-oracle-bounds"):
            continue
        agg["exps"][e] = {
            "coding": 0.0, "signal": 0.0, "framing": 0.0, "net": 0.0,
            "blocks_with_bases": 0, "blocks_improved": 0, "blocks_regressed": 0,
            "worst_blk_reg": 0.0, "peak_mem": 0.0, "s1_mem": 0.0,
            "bfs_nodes": 0, "comps": 0, "dist_scans": 0, "dist_words": 0,
            "prior_offered": 0, "prior_used": 0, "remapped": 0,
        }
    for p in packs:
        rec = data[(p, width)]
        agg["pack_bytes"] += rec["pack_bytes"]
        agg["baseline_remap"] += val(rec, "remap-baseline", "baseline_remap")
        agg["oracle_zero"] += val(rec, "remap-oracle-bounds", "oracle.remap_zero_ceiling")
        agg["oracle_base_stat0"] += val(rec, "remap-oracle-bounds", "oracle.baseline_static_order0_saving")
        agg["oracle_xb_adapt"] += val(rec, "remap-oracle-bounds", "oracle.crossblock_prior_adaptive_saving")
        agg["oracle_xb_stat0"] += val(rec, "remap-oracle-bounds", "oracle.crossblock_prior_static0_saving")
        for e, st in agg["exps"].items():
            st["coding"] += val(rec, e, "coding_saving")
            st["signal"] += val(rec, e, "hypothetical.mode_signal")
            st["framing"] += val(rec, e, "hypothetical.framing_change")
            st["net"] += val(rec, e, "net_saving_if_adopted")
            st["blocks_with_bases"] += int(val(rec, e, "blocks.with_bases"))
            st["blocks_improved"] += int(val(rec, e, "blocks.improved"))
            st["blocks_regressed"] += int(val(rec, e, "blocks.regressed"))
            st["worst_blk_reg"] = min(st["worst_blk_reg"], val(rec, e, "blocks.worst_regression"))
            st["peak_mem"] = max(st["peak_mem"], val(rec, e, "mem.peak_block_history"))
            st["s1_mem"] = max(st["s1_mem"], val(rec, e, "mem.stage1_published"))
            st["bfs_nodes"] += int(val(rec, e, "cpu.bfs_nodes_visited"))
            st["comps"] += int(val(rec, e, "cpu.compositions"))
            st["dist_scans"] += int(val(rec, e, "cpu.distinct_id_scans"))
            st["dist_words"] += int(val(rec, e, "cpu.distinct_id_words"))
            st["prior_offered"] += int(val(rec, e, "prior_offered_slots"))
            st["prior_used"] += int(val(rec, e, "prior_used_slots"))
            st["remapped"] += int(val(rec, e, "remapped_slots"))
    return agg


def print_width_table(data, packs, width, label):
    print(f"\n### {label} ({width.upper()})")
    hdr = [
        "pack", "packB", "remap%",
        "localEx", "prExBlk", "ctrlId64",
        "blkRmOn", "blkFull", "s1s2RmO", "s1s2Ful",
        "s1s2_1c", "orXBAdp", "orXBSt0",
    ]
    print("| " + " | ".join(hdr) + " |")
    print("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    for p in packs:
        r = data[(p, width)]
        pb = r["pack_bytes"]
        rm = val(r, "remap-baseline", "baseline_remap")
        assert val(r, "remap-baseline", "baseline_reproduced") == 1.0, f"baseline failed on {p}-{width}"
        for e in KEY_EXPS:
            if e in ("remap-baseline", "remap-oracle-bounds"):
                continue
            assert val(r, e, "fixed_mappings_verified") == 1.0, f"fixed mapping failed {p}-{width} {e}"
        cols = [
            p, f"{pb:,}", f"{pct(rm, pb):.2f}%",
            f"{pct(val(r, 'remap-local-exact', 'net_saving_if_adopted'), pb):+.2f}%",
            f"{pct(val(r, 'remap-prior-exact-block', 'net_saving_if_adopted'), pb):+.2f}%",
            f"{pct(val(r, 'remap-control-id64', 'net_saving_if_adopted'), pb):+.2f}%",
            f"{pct(val(r, 'remap-prior-block-rmonly', 'net_saving_if_adopted'), pb):+.2f}%",
            f"{pct(val(r, 'remap-prior-block-full', 'net_saving_if_adopted'), pb):+.2f}%",
            f"{pct(val(r, 'remap-prior-s1s2-rmonly', 'net_saving_if_adopted'), pb):+.2f}%",
            f"{pct(val(r, 'remap-prior-s1s2-full', 'net_saving_if_adopted'), pb):+.2f}%",
            f"{pct(val(r, 'remap-prior-s1s2-1cand', 'net_saving_if_adopted'), pb):+.2f}%",
            f"{pct(val(r, 'remap-oracle-bounds', 'oracle.crossblock_prior_adaptive_saving'), pb):+.2f}%",
            f"{pct(val(r, 'remap-oracle-bounds', 'oracle.crossblock_prior_static0_saving'), pb):+.2f}%",
        ]
        print("| " + " | ".join(cols) + " |")
    agg = aggregate_group(data, packs, width)
    pb = agg["pack_bytes"]
    cols = [
        f"**{label}-AGG**", f"**{pb:,}**", f"**{pct(agg['baseline_remap'], pb):.2f}%**",
        f"**{pct(agg['exps']['remap-local-exact']['net'], pb):+.2f}%**",
        f"**{pct(agg['exps']['remap-prior-exact-block']['net'], pb):+.2f}%**",
        f"**{pct(agg['exps']['remap-control-id64']['net'], pb):+.2f}%**",
        f"**{pct(agg['exps']['remap-prior-block-rmonly']['net'], pb):+.2f}%**",
        f"**{pct(agg['exps']['remap-prior-block-full']['net'], pb):+.2f}%**",
        f"**{pct(agg['exps']['remap-prior-s1s2-rmonly']['net'], pb):+.2f}%**",
        f"**{pct(agg['exps']['remap-prior-s1s2-full']['net'], pb):+.2f}%**",
        f"**{pct(agg['exps']['remap-prior-s1s2-1cand']['net'], pb):+.2f}%**",
        f"**{pct(agg['oracle_xb_adapt'], pb):+.2f}%**",
        f"**{pct(agg['oracle_xb_stat0'], pb):+.2f}%**",
    ]
    print("| " + " | ".join(cols) + " |")


def print_method_summary(data, packs, widths, label):
    print(f"\n### Method Aggregate Summary — {label}")
    print("| experiment | width | coding B | sig B | frame B | net B | net %pack | net %remap | regBlks | worstBlk B | peakBlkMem | s1Mem | comps | distWords |")
    print("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    for w in widths:
        agg = aggregate_group(data, packs, w)
        pb = agg["pack_bytes"]
        rm = agg["baseline_remap"]
        for e in KEY_EXPS:
            if e in ("remap-baseline", "remap-oracle-bounds"):
                continue
            st = agg["exps"][e]
            print(
                f"| {e} | {w} | {st['coding']:+.1f} | {st['signal']:.1f} | "
                f"{st['framing']:+.0f} | {st['net']:+.1f} | {pct(st['net'], pb):+.3f}% | "
                f"{pct(st['net'], rm):+.2f}% | {st['blocks_regressed']}/{st['blocks_with_bases']} | "
                f"{st['worst_blk_reg']:+.1f} | {st['peak_mem']/1024:.1f} KiB | "
                f"{st['s1_mem']/1024:.1f} KiB | {st['comps']:,} | {st['dist_words']:,} |"
            )


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="build/research/arixv_arxp_remap_exp")
    ap.add_argument("--trace-dir", default="/home/esw/dev/arix-v/build/budget-71039d5")
    ap.add_argument("--split", choices=["dev", "holdout", "all"], default="dev")
    ap.add_argument("--widths", default="p1,p8,p16")
    ap.add_argument("--json-out", default="")
    args = ap.parse_args()

    widths = [w.strip() for w in args.widths.split(",") if w.strip()]
    if args.split == "dev":
        packs = DEV_PACKS
    elif args.split == "holdout":
        packs = HOLDOUT_PACKS
    else:
        packs = ALL_PACKS

    data = {}
    for w in widths:
        for p in packs:
            path = os.path.join(args.trace_dir, f"{p}-{w}.arxt")
            data[(p, w)] = run_trace(args.bin, path, KEY_EXPS)

    if args.json_out:
        out_obj = {f"{p}-{w}": rec for (p, w), rec in data.items()}
        with open(args.json_out, "w", encoding="utf-8") as f:
            json.dump(out_obj, f, indent=2)

    if args.split == "all":
        for w in widths:
            print_width_table(data, DEV_PACKS, w, "DEV-8")
            print_width_table(data, HOLDOUT_PACKS, w, "HOLDOUT-2")
            print_width_table(data, ALL_PACKS, w, "ALL-10")
        print_method_summary(data, DEV_PACKS, widths, "DEV-8")
        print_method_summary(data, HOLDOUT_PACKS, widths, "HOLDOUT-2")
        print_method_summary(data, ALL_PACKS, widths, "ALL-10")
    else:
        label = "DEV-8" if args.split == "dev" else "HOLDOUT-2"
        for w in widths:
            print_width_table(data, packs, w, label)
        print_method_summary(data, packs, widths, label)


if __name__ == "__main__":
    main()
