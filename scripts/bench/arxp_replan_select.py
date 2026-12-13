#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Greedy choice of a bounded bake-time search set (arxp-replan.md).

Usage: arxp_replan_select.py K BASE.csv SWEEP.csv...

Starting from the frozen plan (v2), repeatedly adds the variant that most
reduces summed rich-local bytes of the training packs when each pack keeps
its smallest candidate. Prints training and held-out savings per step."""
import sys
from collections import defaultdict

HELD_OUT = ("skia", "sascha_hlsl")


def main(argv):
    k = int(argv[0])
    rich = defaultdict(dict)
    for f in argv[1:]:
        for line in open(f):
            c = line.strip().split(",")
            rich[c[2]][(c[0], int(c[1]))] = int(c[6])
    base = rich["v2"]
    keys = list(base)
    train = [x for x in keys if x[0] not in HELD_OUT]
    held = [x for x in keys if x[0] in HELD_OUT]
    names = [v for v in rich if all(x in rich[v] for x in keys)]

    def total(chosen, ks):
        return sum(min(rich[v][x] for v in chosen) for x in ks)

    def pct(chosen, ks):
        b = sum(base[x] for x in ks)
        return 100 * (b - total(chosen, ks)) / b

    chosen = ["v2"]
    print("step,added,train_pct,held_out_pct,all_pct")
    print(f"0,v2,{pct(chosen, train):.3f},{pct(chosen, held):.3f},{pct(chosen, keys):.3f}")
    for step in range(1, k + 1):
        best = min((v for v in names if v not in chosen),
                   key=lambda v: (total(chosen + [v], train), v))
        chosen.append(best)
        print(f"{step},{best},{pct(chosen, train):.3f},{pct(chosen, held):.3f},"
              f"{pct(chosen, keys):.3f}")
    print(f"oracle-all,{len(names)},{pct(names, train):.3f},{pct(names, held):.3f},"
          f"{pct(names, keys):.3f}")


if __name__ == "__main__":
    main(sys.argv[1:])
