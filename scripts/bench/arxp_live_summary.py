#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Compare two complete arixv_arxp_live sweeps and check cross-host parity."""
import argparse
import csv
from pathlib import Path

MODES = ("v2", "local", "balanced", "rich-local", "max")
WIDTHS = (1, 8, 16)


def load(root):
    data = {}
    for p in WIDTHS:
        with (root / f"p{p}.csv").open() as f:
            for row in csv.DictReader(f):
                pack, width = Path(row["file"]).stem.rsplit("-p", 1)
                key = p, pack, row["mode"]
                if int(width) != p or key in data:
                    raise ValueError(f"invalid or duplicate input {key}")
                data[key] = row
    return data


def report(x86, arm):
    packs = sorted({name for _, name, _ in x86})
    keys = {(p, pack, m) for p in WIDTHS for pack in packs for m in MODES}
    if len(packs) != 10 or keys != x86.keys() or keys != arm.keys():
        raise ValueError("need ten packs, three widths and five modes per host")
    for key in keys:
        for field in ("raw", "bytes", "fnv64", "fallback"):
            if x86[key][field] != arm[key][field]:
                raise ValueError(f"different {field} for {key}")
        if int(x86[key]["bytes"]) > int(x86[key[:2] + ("v2",)]["bytes"]):
            raise ValueError(f"size regression for {key}")
    print("| P | Mode | Bytes | Ratio | Saved | Ryzen ms | Jetson ms |")
    print("|---:|:-----|------:|------:|------:|---------:|----------:|")
    for width in (*WIDTHS, None):
        widths = [width] if width else WIDTHS
        for mode in MODES:
            group = [(p, pack, mode) for p in widths for pack in packs]
            raw = sum(int(x86[k]["raw"]) for k in group)
            size = sum(int(x86[k]["bytes"]) for k in group)
            base = sum(int(x86[p, pack, "v2"]["bytes"]) for p, pack, _ in group)
            times = [sum(float(d[k]["median_ms"]) for k in group)
                     for d in (x86, arm)]
            latency = (f"{times[0]:.2f} | {times[1]:.2f}" if width else "— | —")
            print(f"| {width or 'All'} | {mode} | {size:,} | {raw/size:.2f}× | "
                  f"{100*(1-size/base):.2f}% | {latency} |")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ryzen", type=Path)
    parser.add_argument("jetson", type=Path)
    args = parser.parse_args()
    report(load(args.ryzen), load(args.jetson))
