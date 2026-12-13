#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Summarize arixv_arxp_residual_ctx JSON lines (research only).

Usage: arxp_residual_ctx_summary.py SWEEP.jsonl... [--holdout skia,sascha_hlsl]
       [--tiers rich=1.5,lean=0.5]

Picks the best *practical* policy per decode order and tier on the tuning
packs only (every pack except the holdout): no reference policy
(copied-all, window<K>, which walk every copied instruction), and
aggregate observed instructions at most the tier's ratio times the
residual's instructions. Then reports each pick, the copied-all reference
and the oracles per pack and width, for tuning and holdout packs
separately.

"+ms" is an estimate, not a measurement: observed words at the documented
single-core ARX2 decode rate (README), i.e. assuming observing an
instruction costs as much as decoding it (the model updates dominate).

Net bytes already charge a pack-level selector byte, one mode bit per
residual block, and the estimated length (gamma, varint) changes; the
encoder uses context per block only where it pays.
"""
import json
import sys
from collections import defaultdict

ARX2_MIB_S = 80.0  # documented single-core ARX2 decode (README, ~74-87 MiB/s)


def load(path):
    rows = []
    with open(path) as f:
        for line in f:
            line = line.strip()
            if line.startswith("{"):
                rows.append(json.loads(line))
    return rows


def split(trace):
    pack, _, p = trace.rpartition("-p")
    return pack, int(p)


def is_reference(policy):
    return any(part == "copied-all" or (part.startswith("window"))
               for part in policy.split("+"))


def main(argv):
    args = argv[1:]
    holdout = {"skia", "sascha_hlsl"}
    tiers = [("rich", 1.5), ("lean", 0.5)]
    paths = []
    i = 0
    while i < len(args):
        if args[i] == "--holdout":
            holdout = set(args[i + 1].split(","))
            i += 2
        elif args[i] == "--tiers":
            tiers = [(t.split("=")[0], float(t.split("=")[1]))
                     for t in args[i + 1].split(",")]
            i += 2
        else:
            paths.append(args[i])
            i += 1
    rows = [r for p in paths for r in load(p)]
    runs = [r for r in rows if r["order"] != "oracle"]
    oracles = defaultdict(dict)  # trace -> name -> row
    for r in rows:
        if r["order"] == "oracle":
            oracles[r["trace"]][r["policy"]] = r
    by = defaultdict(dict)  # (policy, order) -> trace -> row
    for r in runs:
        by[(r["policy"], r["order"])][r["trace"]] = r
    traces = sorted({r["trace"] for r in runs},
                    key=lambda t: (split(t)[0], split(t)[1]))
    tune = [t for t in traces if split(t)[0] not in holdout]
    hold = [t for t in traces if split(t)[0] in holdout]

    def agg(key, ts):
        d = by[key]
        net = sum(d[t]["net_bytes"] for t in ts)
        pack = sum(d[t]["pack_bytes"] for t in ts)
        inj = sum(d[t]["injected_insts"] for t in ts)
        res = sum(d[t]["residual_insts"] for t in ts)
        mean = sum(100 * d[t]["net_bytes"] / d[t]["pack_bytes"] for t in ts) / len(ts)
        worst = min(100 * d[t]["net_bytes"] / d[t]["pack_bytes"] for t in ts)
        words = sum(d[t]["injected_words"] for t in ts)
        walked = sum(d[t]["walked"] for t in ts)
        copied = sum(d[t]["copied_insts"] for t in ts)
        return dict(net=net, pct=100 * net / pack, mean=mean, worst=worst,
                    ratio=inj / max(res, 1),
                    ms=words * 4 / (ARX2_MIB_S * 1048576) * 1000,
                    walk=walked / max(copied, 1))

    print("# Policy sweep on tuning packs (holdout %s excluded)" %
          ",".join(sorted(holdout)))
    print("%-28s %-8s %9s %7s %7s %7s %7s %7s %7s" %
          ("policy", "order", "net B", "agg %", "mean %", "worst %", "inj/res",
           "+ms", "walk/cp"))
    best = {}
    for order in ("member", "upfront"):
        keys = sorted((k for k in by if k[1] == order),
                      key=lambda k: -agg(k, tune)["pct"])
        for k in keys:
            a = agg(k, tune)
            print("%-28s %-8s %9.0f %7.2f %7.2f %7.2f %7.2f %7.1f %7.2f%s" %
                  (k[0], order, a["net"], a["pct"], a["mean"], a["worst"],
                   a["ratio"], a["ms"], a["walk"],
                   "  (reference)" if is_reference(k[0]) else ""))
            for tier, ratio in tiers:
                if (not is_reference(k[0]) and k[0] != "null" and
                        a["ratio"] <= ratio and (order, tier) not in best):
                    best[(order, tier)] = k[0]
    print()
    for (order, tier), pol in best.items():
        print("selected (%s order, %s tier, tuning only): %s" %
              (order, tier, pol))
    print()

    for label, ts in (("tuning", tune), ("holdout", hold)):
        for (order, tier), pol in best.items():
            key = (pol, order)
            ref = ("copied-all", order)
            print("# %s packs, %s order, %s tier: %s (net %% of pack; "
                  "copied-all and oracles for comparison)" %
                  (label, order, tier, pol))
            print("%-16s %3s %9s %8s %8s %8s %8s %8s %8s %6s %7s %7s %7s" %
                  ("pack", "P", "pack B", "net B", "net %", "all-cp %",
                   "orc-def%", "orc-std%", "loss %", "worse", "inj/res",
                   "inj/cp", "+ms"))
            tot = defaultdict(float)
            for t in ts:
                r = by[key][t]
                c = by[ref][t]
                o = oracles.get(t, {})
                pb = r["pack_bytes"]
                od = o.get("oracle-defs", {}).get("coding_saving_bytes", 0)
                osd = o.get("oracle-standalone", {}).get("coding_saving_bytes", 0)
                ms = r["injected_words"] * 4 / (ARX2_MIB_S * 1048576) * 1000
                pack, p = split(t)
                print("%-16s %3d %9d %8.0f %8.2f %8.2f %8.2f %8.2f %8.2f %6d %7.2f %7.3f %7.2f" %
                      (pack, p, pb, r["net_bytes"], 100 * r["net_bytes"] / pb,
                       100 * c["net_bytes"] / pb, 100 * od / pb, 100 * osd / pb,
                       100 * r["baseline_model_bytes"] / pb, r["blocks_worse"],
                       r["injected_insts"] / max(r["residual_insts"], 1),
                       r["injected_insts"] / max(r["copied_insts"], 1), ms))
                for f in ("pack_bytes", "net_bytes", "injected_insts",
                          "residual_insts", "copied_insts", "walked",
                          "injected_words", "arx2_insts"):
                    tot[f] += r[f]
                tot["allcp"] += c["net_bytes"]
                tot["od"] += od
                tot["osd"] += osd
                tot["worse"] += r["blocks_worse"]
                tot["neg"] += r["net_bytes"] < 0
            if ts:
                pb = tot["pack_bytes"]
                print("%-16s %3s %9d %8.0f %8.2f %8.2f %8.2f %8.2f %8s %6d %7.2f %7.3f %7.2f" %
                      ("aggregate", "", pb, tot["net_bytes"],
                       100 * tot["net_bytes"] / pb, 100 * tot["allcp"] / pb,
                       100 * tot["od"] / pb, 100 * tot["osd"] / pb, "",
                       tot["worse"], tot["injected_insts"] / tot["residual_insts"],
                       tot["injected_insts"] / tot["copied_insts"],
                       tot["injected_words"] * 4 / (ARX2_MIB_S * 1048576) * 1000))
                print("  packs with net < 0: %d; walked headers / copied "
                      "instructions: %.2f; observed / ARX2-decoded "
                      "instructions: %.3f" %
                      (tot["neg"], tot["walked"] / max(tot["copied_insts"], 1),
                       tot["injected_insts"] / max(tot["arx2_insts"], 1)))
            print()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
