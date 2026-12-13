#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Summarize one trace replay JSONL per pack and width. See arxp-trace.md."""

import csv
import json
import sys
from collections import defaultdict
from pathlib import Path


def budget(path):
    with path.open(encoding="utf-8") as src:
        reports = {e["experiment"]: {r["name"]: r["value"] for r in e["rows"]}
                   for e in map(json.loads, src)}
    a = reports["accounting"]
    t = reports["remap-trade"]
    learned = reports["patch-learned"]
    if not a["reconcile.ok"] or t["selected.pack"] > a["pack"]:
        raise ValueError(f"Failed reconciliation or block fallback in {path}")
    if t["modal.patches"] != learned["patches"] - t["id_patches"] + t["min_id_patches"]:
        raise ValueError(f"Modal mapping missed patch count bound in {path}")
    row = dict(roots=a["arx2_member_streams"], residual=a["residual_streams"],
               stored=a["stored_payloads"])
    for group in ("remap", "spans", "patch_pos", "patch_val"):
        row[group] = a.get("cmd_group." + group, 0)
    row["other"] = a["pack"] - sum(row.values())
    row["pack"] = a["pack"]
    for strategy in ("runs_only", "modal", "selected"):
        row[strategy + "_saved"] = a["pack"] - t[strategy + ".pack"]
    for key in ("id_patches", "min_id_patches", "min_span_id_patches",
                "overrides", "unused_overrides", "selected.overrides", "selected.patches",
                "last_fixed", "last_broken", "selected.last_fixed", "selected.last_broken"):
        row[key] = t[key]
    row["patches"] = learned["patches"]
    row["learned_estimate"] = learned["net_saving_if_adopted"]
    row["learned_after_selection_estimate"] = t["selected.learned_net"]
    row["residual_context_oracle"] = reports["residual-context"]["difference"]
    return row


def main(paths):
    totals = defaultdict(lambda: defaultdict(float))
    writer = csv.writer(sys.stdout)
    for path in paths:
        name, width = Path(path).stem.rsplit("-p", 1)
        row = budget(Path(path))
        if not totals:
            writer.writerow(["name", "parallelism", *row])
        writer.writerow([name, width, *(round(v, 3) for v in row.values())])
        for k, v in row.items():
            totals[int(width)][k] += v
    for width, row in sorted(totals.items()):
        writer.writerow(["TOTAL", width, *(round(v, 3) for v in row.values())])


if __name__ == "__main__":
    main(sys.argv[1:])
