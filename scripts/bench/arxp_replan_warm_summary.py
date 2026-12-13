#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Warm roots on replanned packs (docs/development/arxp-replan.md).

Usage: arxp_replan_warm_summary.py RUN.csv [--per-pack]

RUN.csv holds `arixv_arxp_replan_warm run` rows for the price sets v2,
fixed, sk70, l800p600 and l600p900, each with rich-local and warm-root
rows (`SET+POLICY`). For each policy it compares:
  frozen      rich-local on the production plan
  warm-only   POLICY on the production plan
  replan      rich-local, smallest of the search set
  warm-winner POLICY on the plan that won under rich-local
  warm-select POLICY, smallest warmed pack of the search set
Bake time sums the work each choice needs (encode + parse/refit + bake per
baked candidate), relative to the frozen pipeline."""
import csv
import sys
from collections import defaultdict

HELD_OUT = ("skia", "sascha_hlsl")
SEARCH = {"single": ["fixed"], "best3": ["v2", "fixed", "sk70"],
          "best5": ["v2", "fixed", "sk70", "l800p600", "l600p900"]}


def main(argv):
    per_pack = "--per-pack" in argv
    rows = {}
    pols = []
    for r in csv.reader(open(argv[0])):
        key = (r[0], int(r[1]))
        name = r[2]
        rows[(key, name)] = dict(bytes=int(r[6]), enc=float(r[8]),
                                 bake=float(r[9]), roots=int(r[12]),
                                 root_bytes=int(r[13]))
        if "+" in name and name.split("+")[1] not in pols:
            pols.append(name.split("+")[1])
    keys = sorted({k for k, _ in rows})

    def rich(k, s):
        return rows[(k, s)]

    def warm(k, s, p):
        return rows[(k, f"{s}+{p}")]

    def pick(k, sets, f):
        return min(sets, key=lambda s: (f(k, s)["bytes"], sets.index(s)))

    configs = {}  # name -> key -> (bytes, cost_ms, roots)
    base_cost = {k: rich(k, "v2")["enc"] + rich(k, "v2")["bake"] for k in keys}
    configs["frozen rich-local"] = {
        k: (rich(k, "v2")["bytes"], base_cost[k], rich(k, "v2")["roots"]) for k in keys}
    for sname, sets in SEARCH.items():
        c = {}
        for k in keys:
            s = pick(k, sets, rich)
            cost = sum(rich(k, x)["enc"] + rich(k, x)["bake"] for x in sets)
            c[k] = (rich(k, s)["bytes"], cost, rich(k, s)["roots"])
        configs[f"replan {sname}"] = c
    for p in pols:
        configs[f"warm-only {p}"] = {
            k: (warm(k, "v2", p)["bytes"], rich(k, "v2")["enc"] + warm(k, "v2", p)["bake"],
                rich(k, "v2")["roots"]) for k in keys}
        for sname, sets in SEARCH.items():
            cw, cs = {}, {}
            for k in keys:
                s = pick(k, sets, rich)
                cost = sum(rich(k, x)["enc"] + rich(k, x)["bake"] for x in sets)
                cw[k] = (warm(k, s, p)["bytes"], cost + warm(k, s, p)["bake"],
                         rich(k, s)["roots"])
                s2 = pick(k, sets, lambda kk, x: warm(kk, x, p))
                cost2 = sum(rich(k, x)["enc"] + warm(k, x, p)["bake"] for x in sets)
                cs[k] = (warm(k, s2, p)["bytes"], cost2, rich(k, s2)["roots"])
            if sname != "single":
                configs[f"both {sname} warm-winner {p}"] = cw
            configs[f"both {sname} warm-select {p}"] = cs

    groups = {"all": keys, "train": [k for k in keys if k[0] not in HELD_OUT],
              "held-out": [k for k in keys if k[0] in HELD_OUT]}
    for P in (1, 8, 16):
        groups[f"P={P}"] = [k for k in keys if k[1] == P]
    if per_pack:
        for k in keys:
            groups[f"{k[0]}-p{k[1]}"] = [k]
    frozen = configs["frozen rich-local"]
    print("group,config,bytes,saved_vs_frozen_pct,bake_x,roots")
    for g, ks in groups.items():
        b = sum(frozen[k][0] for k in ks)
        t0 = sum(base_cost[k] for k in ks)
        for n, c in configs.items():
            nb = sum(c[k][0] for k in ks)
            print(f"{g},{n},{nb},{100 * (b - nb) / b:.3f},"
                  f"{sum(c[k][1] for k in ks) / t0:.2f},{sum(c[k][2] for k in ks)}")


if __name__ == "__main__":
    main(sys.argv[1:])
