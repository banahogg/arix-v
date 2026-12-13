#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Summarize `arixv_arxp_replan calibrate` CSVs (docs/development/arxp-replan.md).

Prices of each part of the frozen v2 decisions under v2 and under rich-local,
pooled over the training packs (Skia and Sascha HLSL are held out)."""
import csv
import sys
from collections import defaultdict

HELD_OUT = ("skia", "sascha_hlsl")


def pack_of(path):
    return path.rsplit("/", 1)[-1].rsplit("-p", 1)[0]


def main(paths):
    groups = defaultdict(lambda: defaultdict(float))
    for p in paths:
        for r in csv.DictReader(open(p)):
            name = pack_of(r["trace"])
            key = "held-out" if name in HELD_OUT else "train"
            for g in (key, name):
                acc = groups[g]
                for k, v in r.items():
                    if k != "trace":
                        acc[k] += float(v)
                full = float(r["rich_payload"])
                acc["rich_tables"] += full - float(r["rich_no_tables"])
                acc["rich_patch"] += full - float(r["rich_no_patches"])
                acc["rich_res"] += float(r["v2_res"]) + full - float(r["rich_v2_res"])
    print("group,lit_words,patches,id_share,plan_res_B,v2_res_B,rich_res_B,"
          "res_ratio,v2_patch_B,rich_patch_B,patch_ratio,v2_B_per_patch,"
          "rich_B_per_patch,v2_remap_B,rich_remap_B,remap_ratio")
    for g in sorted(groups, key=lambda g: (g not in ("train", "held-out"), g)):
        a = groups[g]
        n = a["patches"] or 1
        print(f"{g},{a['lit_words']:.0f},{a['patches']:.0f},"
              f"{a['id_patches'] / n:.3f},{a['plan_lit_mb'] / 1000:.0f},"
              f"{a['v2_res']:.0f},{a['rich_res']:.0f},"
              f"{a['rich_res'] / max(1, a['v2_res']):.3f},"
              f"{a['v2_patch_bits'] / 8:.0f},{a['rich_patch']:.0f},"
              f"{a['rich_patch'] / max(1, a['v2_patch_bits'] / 8):.3f},"
              f"{a['v2_patch_bits'] / 8 / n:.3f},{a['rich_patch'] / n:.3f},"
              f"{a['v2_remap_bits'] / 8:.0f},{a['rich_tables']:.0f},"
              f"{a['rich_tables'] / max(1, a['v2_remap_bits'] / 8):.3f}")


if __name__ == "__main__":
    main(sys.argv[1:])
