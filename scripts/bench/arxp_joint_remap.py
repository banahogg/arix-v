#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Join verified remap round trips with context.csv. See arxp-trace.md."""

import csv
import json
from pathlib import Path
import sys


def read(directory, name, scheme, size):
    stem = directory / (name + ".arxt")
    with stem.with_suffix(".arxt.log").open() as log:
        if not any(line.split()[:3] == ["roundtrip", scheme, "ok"] for line in log):
            raise ValueError(f"Missing round trip for {stem} {scheme}")
    with stem.with_suffix(".arxt.jsonl").open() as source:
        report, = [r for r in map(json.loads, source) if r["experiment"] == scheme]
    fields = {r["name"]: r["value"] for r in report["rows"]}
    if report["pack_bytes"] != size or not fields["fixed_mappings_verified"]:
        raise ValueError(f"Mismatched replay for {stem} {scheme}")
    if "exact" in scheme and not fields["exact_table_verified"]:
        raise ValueError(f"Changed table in {stem} {scheme}")
    return fields["net_saving_if_adopted"]


def main(directory):
    with (directory / "joint.csv").open(newline="") as source:
        sizes = {r["trace"]: int(r["refitted"]) for r in csv.DictReader(source)}
    with (directory / "context.csv").open(newline="") as source:
        context = list(csv.DictReader(source))
    writer = csv.writer(sys.stdout)
    writer.writerow(["trace", "original", "predictor", "context", "remap_net",
                     "combined_estimate", "combined_pct"])
    for folder, scheme in [("remap", "remap-local-exact"),
                           ("remap", "remap-prior-exact-block"),
                           ("wide", "remap-prior-s1s2-rmonly-wide"),
                           ("wide", "remap-prior-s1s2-1cand-wide")]:
        for row in context:
            name = row["trace"]
            gain = read(directory / folder, name, scheme, sizes[name])
            total = float(row["total_estimate"]) + gain
            writer.writerow([name, row["original"], scheme, row["policy"], gain,
                             round(total, 3), round(100 * total / int(row["original"]), 4)])


if __name__ == "__main__":
    main(Path(sys.argv[1]))
