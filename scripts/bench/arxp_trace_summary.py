#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Summarize `arixv_arxp_trace replay --json` output (RESEARCH ONLY).

    for t in build/traces/*.arxt; do
      echo "# $t"; build/research/arixv_arxp_trace replay "$t" --json
    done > build/traces/replay.jsonl
    python3 scripts/bench/arxp_trace_summary.py build/traces/replay.jsonl

Prints one row per trace with the accounting split, the patch-value
experiments' net savings and the residual-context oracle, all as a
percentage of the whole pack. See docs/development/arxp-trace.md.
"""

import json
import sys


def main(paths):
    traces = []
    cur = None
    for path in paths:
        with open(path, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                if line.startswith("# "):
                    cur = {"name": line[2:].rsplit("/", 1)[-1], "exp": {}}
                    traces.append(cur)
                    continue
                rec = json.loads(line)
                if cur is None:
                    cur = {"name": "?", "exp": {}}
                    traces.append(cur)
                rows = {r["name"]: r for r in rec["rows"]}
                cur["pack"] = rec["pack_bytes"]
                cur["exp"][rec["experiment"]] = rows

    def val(t, exp, name):
        r = t["exp"].get(exp, {}).get(name)
        return None if r is None else r["value"]

    def pct(t, v):
        return "-" if v is None else f"{100.0 * v / t['pack']:.2f}%"

    cols = ["trace", "pack", "cmd", "remap", "spans", "patch pos", "patch val",
            "residual", "arx2", "learned net if adopted", "residual oracle Δ"]
    print("| " + " | ".join(cols) + " |")
    print("|" + "---|" * len(cols))
    for t in traces:
        a = "accounting"
        row = [
            t["name"], str(t["pack"]),
            pct(t, val(t, a, "cmd_streams")),
            pct(t, val(t, a, "cmd_group.remap")),
            pct(t, val(t, a, "cmd_group.spans")),
            pct(t, val(t, a, "cmd_group.patch_pos")),
            pct(t, val(t, a, "cmd_group.patch_val")),
            pct(t, val(t, a, "residual_streams")),
            pct(t, val(t, a, "arx2_member_streams")),
            pct(t, val(t, "patch-learned", "net_saving_if_adopted")),
            pct(t, val(t, "residual-context", "difference")),
        ]
        print("| " + " | ".join(row) + " |")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    main(sys.argv[1:])
