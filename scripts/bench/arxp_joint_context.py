#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Combine refitted Tier 1 patch estimates with member-order context replay."""

import csv
import json
import sys
from pathlib import Path


def main(directory):
    patches = {}
    with (directory / "joint.csv").open(newline="") as source:
        for r in csv.DictReader(source):
            # Other value modes consume literals before all copies are ready.
            if r["values"] == "tier1" and r["positions"] == "hybrid/3+has:hm,prev,remap":
                if r["trace"] in patches:
                    raise ValueError("Duplicate patch replay")
                patches[r["trace"]] = r
    groups = {}
    with (directory / "residual.jsonl").open() as source:
        for ctx in map(json.loads, source):
            name = ctx["trace"]
            group = groups.setdefault(ctx["policy"], {})
            if (ctx["order"] != "member" or not ctx["baseline_matches_trace"]
                    or ctx["parse_mismatches"] or ctx["dropped"] or ctx["rejected"]
                    or name in group or ctx["pack_bytes"] != int(patches[name]["refitted"])):
                raise ValueError(f"Incompatible context replay for {name}")
            group[name] = ctx
    if not groups or any(g.keys() != patches.keys() for g in groups.values()):
        raise ValueError("Incomplete replay")
    out = csv.writer(sys.stdout)
    out.writerow(["policy", "trace", "original", "refit_and_patch_estimate",
                  "context_estimate", "total_estimate", "total_pct", "observed", "arx2"])
    for policy, group in groups.items():
        for name, ctx in group.items():
            original = int(patches[name]["original"])
            prior = float(patches[name]["combined_estimate"])
            total = prior + ctx["net_bytes"]
            out.writerow([policy, name, original, prior, ctx["net_bytes"],
                          round(total, 3), round(100 * total / original, 4),
                          ctx["injected_insts"], ctx["arx2_insts"]])


if __name__ == "__main__":
    main(Path(sys.argv[1]))
