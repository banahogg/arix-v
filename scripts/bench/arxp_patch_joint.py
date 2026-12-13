#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Pair patch position and value replays on original and refitted traces."""

import csv
import json
import sys
from pathlib import Path


def load(directory, stage):
    positions, values = {}, {}
    with (directory / (stage + ".jsonl")).open() as src:
        for r in map(json.loads, src):
            if not r["decodable"]:
                continue
            key = r["trace"], r["spec"]
            if key in positions or not r["roundtrip"]:
                raise ValueError(key)
            positions[key] = r
    with (directory / ("value-" + stage + ".jsonl")).open() as src:
        for line in src:
            if line.startswith("# "):
                trace = Path(line[2:].strip()).stem
                continue
            r = json.loads(line)
            if not r["experiment"].startswith("practical-"):
                continue
            key = trace, r["experiment"].removeprefix("practical-")
            metrics = {v["name"]: v["value"] for v in r["rows"]}
            if key in values or not metrics["roundtrip_ok"]:
                raise ValueError(key)
            values[key] = dict(metrics, pack_bytes=r["pack_bytes"])
    return positions, values


def main(directory):
    orig, old = load(directory, "before")
    pos, val = load(directory, "after")
    names = sorted({name for name, _ in orig})
    if not names or orig.keys() != pos.keys() or old.keys() != val.keys():
        raise ValueError("Mismatched replay sets")
    writer = csv.writer(sys.stdout)
    writer.writerow(["trace", "positions", "values", "original", "refitted",
                     "position_net", "value_net_before", "value_net_after",
                     "combined_estimate", "combined_pct"])
    for name in names:
        for scheme in ("idskip", "hybrid/3+has:hm,prev,remap"):
            for mode in ("nocache", "patchonly", "tier1", "tier2"):
                for x, y in ((orig, old), (pos, val)):
                    p, v = x[name, scheme], y[name, mode]
                    if (p["pack_bytes"] != v["pack_bytes"] or
                            p["patches"] != v["patches"] or
                            p["id_patches"] != v["patches_at_id"] or
                            not x[name, "base"]["baseline_reproduced"]):
                        raise ValueError((name, scheme, mode))
                before = orig[name, scheme]["pack_bytes"]
                after = pos[name, scheme]["pack_bytes"]
                position = pos[name, scheme]["always_net_bytes"]
                previous = old[name, mode]["net_saving_if_adopted"]
                value = val[name, mode]["net_saving_if_adopted"]
                # Separate mode bits and independent varint estimates. Both
                # coders see the same refitted patches in word order.
                net = before - after + position + value
                writer.writerow([name, scheme, mode, before, after, position,
                                 previous, value, round(net, 3), round(100 * net / before, 4)])


if __name__ == "__main__":
    main(Path(sys.argv[1]))
