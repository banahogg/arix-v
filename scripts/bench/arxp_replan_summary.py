#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Compare replanned rich-local packs with the frozen plan
(docs/development/arxp-replan.md).

Usage: arxp_replan_summary.py BASE.csv SWEEP.csv [--per-pack] [--best NAMES]

BASE holds the production plan (variant v2), SWEEP any variants. Savings are
complete container bytes against frozen rich-local; `vs_v2` is against the
production v2 pack. --best adds a bake-time choice of the smallest pack among
the named variants (comma separated, `v2` is the frozen plan)."""
import csv
import sys
from collections import defaultdict

HELD_OUT = ("skia", "sascha_hlsl")
COLS = "label,p,variant,raw,v2,v2_refit,rich,fnv,enc_ms,bake_ms,scored,score_ms"


def load(path):
    rows = []
    for line in open(path):
        rec = dict(zip(COLS.split(","), line.strip().split(",")))
        for k in ("p", "raw", "v2", "v2_refit", "rich", "scored"):
            rec[k] = int(rec[k])
        for k in ("enc_ms", "bake_ms", "score_ms"):
            rec[k] = float(rec[k])
        rows.append(rec)
    return rows


def main(argv):
    per_pack = "--per-pack" in argv
    best = None
    if "--best" in argv:
        best = argv[argv.index("--best") + 1].split(",")
    files = [a for a in argv if a.endswith(".csv")]
    base = {(r["label"], r["p"]): r for r in load(files[0]) if r["variant"] == "v2"}
    by = defaultdict(dict)
    for f in files[1:]:
        for r in load(f):
            by[r["variant"]][(r["label"], r["p"])] = r
    by["v2"] = dict(base)
    if best:
        sel = {}
        for key in base:
            cands = [by[v][key] for v in best if key in by[v]]
            pick = min(cands, key=lambda r: (r["rich"], best.index(r["variant"])))
            sel[key] = dict(pick, enc_ms=sum(c["enc_ms"] + c["bake_ms"] for c in cands),
                            bake_ms=0.0)
        by["best(" + ",".join(best) + ")"] = sel
    order = list(by)

    def agg(name, keys):
        rows = by[name]
        if not all(k in rows for k in keys):
            return None
        b = sum(base[k]["rich"] for k in keys)
        n = sum(rows[k]["rich"] for k in keys)
        v2 = sum(base[k]["v2"] for k in keys)
        t0 = sum(base[k]["enc_ms"] + base[k]["bake_ms"] for k in keys)
        t = sum(rows[k]["enc_ms"] + rows[k]["bake_ms"] for k in keys)
        wins = sum(rows[k]["rich"] < base[k]["rich"] for k in keys)
        loss = sum(rows[k]["rich"] > base[k]["rich"] for k in keys)
        return n, 100 * (b - n) / b, 100 * (v2 - n) / v2, t / t0, wins, loss

    sets = {
        "all": list(base),
        "train": [k for k in base if k[0] not in HELD_OUT],
        "held-out": [k for k in base if k[0] in HELD_OUT],
        "train-no-wicked": [k for k in base
                            if k[0] not in HELD_OUT and k[0] != "wicked"],
    }
    for p in (1, 8, 16):
        sets[f"train-p{p}"] = [k for k in sets["train"] if k[1] == p]
        sets[f"held-p{p}"] = [k for k in sets["held-out"] if k[1] == p]
    if per_pack:
        for k in sorted(base):
            sets[f"{k[0]}-p{k[1]}"] = [k]
    print("set,variant,bytes,saved_vs_rich_pct,saved_vs_v2_pct,bake_time_x,wins,losses")
    for s, keys in sets.items():
        for v in order:
            a = agg(v, keys)
            if a:
                print(f"{s},{v},{a[0]},{a[1]:.3f},{a[2]:.3f},{a[3]:.2f},{a[4]},{a[5]}")


if __name__ == "__main__":
    main(sys.argv[1:])
