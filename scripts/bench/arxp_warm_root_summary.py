#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Summarize arixv_arxp_warm_root oracle, size, and timing CSVs."""
import argparse
import csv
from collections import defaultdict
from pathlib import Path

HOLDOUT = {"skia", "sascha_hlsl"}
WIDTHS = (1, 8, 16)


def parse_stem(path_str: str):
    stem = Path(path_str).stem
    pack, width = stem.rsplit("-p", 1)
    return pack, int(width)


def load_confirm(path: Path):
    out = {}
    with path.open() as f:
        for row in csv.DictReader(f):
            pack, p = parse_stem(row["file"])
            out[(p, pack, row["mode"])] = {
                "raw": int(row["raw"]),
                "bytes": int(row["bytes"]),
                "fallback": int(row["fallback"]),
                "fnv64": row["fnv64"],
            }
    return out


def summarize_bench(csv_paths, confirm_path=None, only_split="all"):
    rows = []
    for p in csv_paths:
        with Path(p).open() as f:
            rows.extend(csv.DictReader(f))
    confirm = load_confirm(Path(confirm_path)) if confirm_path else None

    modes = []
    seen_modes = set()
    data = {}
    packs_set = set()
    for r in rows:
        pack, width = parse_stem(r["file"])
        if only_split == "dev" and pack in HOLDOUT:
            continue
        if only_split == "holdout" and pack not in HOLDOUT:
            continue
        packs_set.add(pack)
        m = r["mode"]
        if m not in seen_modes:
            seen_modes.add(m)
            modes.append(m)
        key = (width, pack, m)
        if key in data:
            raise ValueError(f"duplicate row for {key}")
        data[key] = r
        if confirm and m in ("v2", "rich-local") and key in confirm:
            exp = confirm[key]
            if (int(r["bytes"]), r["fnv64"], int(r["fallback"])) != (
                exp["bytes"],
                exp["fnv64"],
                exp["fallback"],
            ):
                raise ValueError(f"confirm.csv parity mismatch for {key}")

    packs = sorted(packs_set)
    print(f"Split: {only_split} ({len(packs)} packs: {', '.join(packs)})")
    if confirm:
        print("Baseline parity vs confirm.csv: OK")
    print()

    hdr = (
        f"| {'P':>3} | {'Mode':<20} | {'Bytes':>9} | {'Ratio':>6} | "
        f"{'vs rich':>8} | {'vs v2':>8} | {'Bake ms':>8} | "
        f"{'Dec ms':>8} | {'S1 mem KB':>9} |"
    )
    sep = (
        f"|{'---:':>5}|:{'-'*21}|{'---:':>11}|{'---:':>8}|"
        f"{'---:':>10}|{'---:':>10}|{'---:':>10}|{'---:':>10}|{'---:':>11}|"
    )
    print(hdr)
    print(sep)

    for w in (*WIDTHS, None):
        ws = [w] if w else [x for x in WIDTHS if any((x, pk, modes[0]) in data for pk in packs)]
        if not ws:
            continue
        for m in modes:
            keys = [(x, pk, m) for x in ws for pk in packs if (x, pk, m) in data]
            if not keys:
                continue
            raw = sum(int(data[k]["raw"]) for k in keys)
            sz = sum(int(data[k]["bytes"]) for k in keys)
            rich = sum(int(data[(k[0], k[1], "rich-local")]["bytes"]) for k in keys)
            v2 = sum(int(data[(k[0], k[1], "v2")]["bytes"]) for k in keys)
            bake = sum(float(data[k]["bake_ms"]) for k in keys)
            dec = sum(float(data[k]["median_ms"]) for k in keys)
            s1mem = sum(
                int(data[k]["s1_model_mem"]) + int(data[k]["s1_base_mem"])
                for k in keys
            ) / 1024.0
            d_rich = 100.0 * (1.0 - sz / rich) if rich else 0.0
            d_v2 = 100.0 * (1.0 - sz / v2) if v2 else 0.0
            dec_s = f"{dec:8.2f}" if (w and dec > 0) else "       —"
            print(
                f"| {str(w) if w else 'All':>3} | {m:<20} | {sz:9,d} | "
                f"{raw / sz:5.2f}x | {d_rich:+7.2f}% | {d_v2:+7.2f}% | "
                f"{bake:8.1f} | {dec_s} | {s1mem:9.1f} |"
            )


def per_pack_table(csv_paths, select_modes, only_split="all"):
    rows = []
    for p in csv_paths:
        with Path(p).open() as f:
            rows.extend(csv.DictReader(f))
    data = {}
    packs_set = set()
    for r in rows:
        pack, width = parse_stem(r["file"])
        if only_split == "dev" and pack in HOLDOUT:
            continue
        if only_split == "holdout" and pack not in HOLDOUT:
            continue
        packs_set.add(pack)
        data[(width, pack, r["mode"])] = r
    packs = sorted(packs_set)
    for w in WIDTHS:
        if not any((w, pk, select_modes[0]) in data for pk in packs):
            continue
        print(f"\n### Per-pack bytes at P={w}")
        print("| Pack | " + " | ".join(select_modes) + " |")
        print("|---|" + "|".join("---:" for _ in select_modes) + "|")
        for pk in packs:
            vals = []
            rich = int(data[(w, pk, "rich-local")]["bytes"])
            for m in select_modes:
                b = int(data[(w, pk, m)]["bytes"])
                if m in ("v2", "rich-local"):
                    vals.append(f"{b:,d}")
                else:
                    vals.append(f"{b:,d} ({100*(1-b/rich):+.2f}%)")
            print(f"| {pk} | " + " | ".join(vals) + " |")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("csvs", nargs="+")
    ap.add_argument("--confirm", default=None)
    ap.add_argument("--split", choices=("all", "dev", "holdout"), default="all")
    ap.add_argument("--per-pack", default=None,
                    help="Comma-separated modes for per-pack table")
    args = ap.parse_args()
    summarize_bench(args.csvs, args.confirm, args.split)
    if args.per_pack:
        per_pack_table(args.csvs, args.per_pack.split(","), args.split)


if __name__ == "__main__":
    main()
