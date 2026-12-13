#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Summarize the span-local ID mapping experiment.

Usage: arxp_span_map_summary.py BAKE.csv [ANALYZE.csv] [TIME.csv ...]

BAKE.csv is `arixv_arxp_span_map bake` output for the 30 traces (headers may
repeat). ANALYZE.csv is `arixv_arxp_span_map analyze` output (refitted).
TIME.csv files are `arixv_arxp_span_map time` outputs. Prints Markdown.
Fails if any round trip failed or a rich-local reference is missing.
"""
import collections
import csv
import re
import statistics
import sys

HOLDOUT = {"skia", "sascha_hlsl"}


def read(path):
    rows = []
    with open(path) as f:
        header = None
        for line in f:
            line = line.strip()
            if not line:
                continue
            if line.startswith("file,"):
                header = line.split(",")
                continue
            rows.append(dict(zip(header, line.split(","))))
    return rows


def key(path):
    m = re.search(r"([a-z0-9_]+)-p(\d+)\.arxt$", path)
    return m.group(1), int(m.group(2))


def pct(base, v):
    return 100.0 * (base - v) / base if base else 0.0


def main():
    bake = read(sys.argv[1])
    if any(r["roundtrip"] != "1" for r in bake):
        sys.exit("round trip failure in bake results")
    by = collections.defaultdict(dict)  # (pack, p) -> variant -> row
    for r in bake:
        by[key(r["file"])][r["variant"]] = r
    variants = []
    for r in bake:
        if r["variant"] not in variants:
            variants.append(r["variant"])
    if "rich-local" not in variants:
        sys.exit("rich-local reference missing")
    others = [v for v in variants if v != "rich-local"]
    packs = sorted({p for p, _ in by})
    widths = sorted({w for _, w in by})

    def total(sel, variant, field="bytes"):
        return sum(float(by[k][variant][field]) for k in by if sel(k))

    groups = [
        ("Dev-8", lambda k: k[0] not in HOLDOUT),
        ("Held-out 2", lambda k: k[0] in HOLDOUT),
        ("All 10", lambda k: True),
    ]
    print("## Whole-pack bytes (real, round-tripped)\n")
    print("Saved % is against frozen rich-local; v2 column is saved vs v2.\n")
    hdr = "| P | Group | v2 | rich-local | " + " | ".join(others) + " |"
    print(hdr)
    print("|" + "---|" * (4 + len(others)))
    for w in widths + ["All"]:
        for name, sel in groups:
            s = (lambda k, sel=sel, w=w: sel(k) and (w == "All" or k[1] == w))
            v2 = total(s, "rich-local", "v2")
            rl = total(s, "rich-local")
            cells = []
            for v in others:
                b = total(s, v)
                cells.append(f"{int(b):,} ({pct(rl, b):+.2f}%)")
            print(f"| {w} | {name} | {int(v2):,} | {int(rl):,} "
                  f"({pct(v2, rl):+.2f}% vs v2) | " + " | ".join(cells) + " |")
    print()
    best = others[-1]
    print(f"## Per pack, saving vs rich-local ({', '.join(others)})\n")
    print("| Pack | " + " | ".join(f"P={w}" for w in widths) + " |")
    print("|---|" + "---|" * len(widths))
    for p in packs:
        cells = []
        for w in widths:
            d = by[(p, w)]
            rl = float(d["rich-local"]["bytes"])
            cells.append(" / ".join(f"{pct(rl, float(d[v]['bytes'])):+.2f}%"
                                    for v in others))
        star = "*" if p in HOLDOUT else ""
        print(f"| {p}{star} | " + " | ".join(cells) + " |")
    print()
    # Estimates from the always-on sequential coder: the ID-site share.
    if "seq" in variants:
        print("## ID-site patch cost in the sequential reference (estimate)\n")
        print("| P | rich-local B | seq B | ID-site position bits/8 | "
              "ID-site value bits/8 | ceiling if free |")
        print("|---|---:|---:|---:|---:|---:|")
        for w in widths:
            s = lambda k, w=w: k[1] == w
            rl = total(s, "rich-local")
            sb = total(s, "seq")
            pos = (total(s, "seq", "site_pos_bits") + total(s, "seq", "hot_bits")) / 8
            val = total(s, "seq", "value_bits") / 8
            print(f"| {w} | {int(rl):,} | {int(sb):,} | {pos:,.0f} | {val:,.0f} "
                  f"| {100 * (pos + val) / rl:.2f}% |")
        print()
    if len(sys.argv) > 2 and sys.argv[2].endswith(".csv") and "analyze" in sys.argv[2]:
        an = read(sys.argv[2])
        print("## Inherited-site counts on refitted traces (count / oracle)\n")
        print("| P | Table misses | Free map per member slot (oracle) | "
              "Free map per span (oracle) | In-span temporary map (causal) | "
              "Changed (span, ID) groups |")
        print("|---|---:|---:|---:|---:|---:|")
        agg = collections.defaultdict(lambda: collections.Counter())
        for r in an:
            _, w = key(r["file"])
            for f in ("id_patches", "modal_member", "free_span", "c2_miss",
                      "free_groups"):
                agg[w][f] += int(r[f])
        for w in sorted(agg):
            a = agg[w]
            print(f"| {w} | {a['id_patches']:,} | {a['modal_member']:,} | "
                  f"{a['free_span']:,} | {a['c2_miss']:,} | {a['free_groups']:,} |")
        print()
    times = [read(p) for p in sys.argv[2:] if "time" in p]
    if times:
        print("## Decode time (sum of per-pack medians, ms)\n")
        tv = collections.defaultdict(lambda: collections.defaultdict(float))
        for rows in times:
            for r in rows:
                _, w = key(r["file"])
                tv[(w, r["workers"])][r["variant"]] += float(r["median_ms"])
        names = sorted({v for d in tv.values() for v in d})
        print("| P | workers | " + " | ".join(names) + " |")
        print("|---|---|" + "---:|" * len(names))
        for (w, wk), d in sorted(tv.items()):
            base = d.get("rich-local", 0)
            cells = [f"{d[n]:.2f}" + (f" ({100 * (d[n] - base) / base:+.1f}%)"
                                      if base and n != "rich-local" else "")
                     for n in names]
            print(f"| {w} | {wk} | " + " | ".join(cells) + " |")


if __name__ == "__main__":
    main()
