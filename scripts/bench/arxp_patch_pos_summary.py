#!/usr/bin/env python3
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
"""Summarize arixv_arxp_patch_pos JSON lines (research only).

  arxp_patch_pos_summary.py RESULTS.jsonl [--holdout skia,sascha_hlsl]
                            [--schemes SPEC;SPEC] [--per-trace] [--markdown]

Traces are named PACK-pW. Prints, per scheme, the net whole-pack saving of
the hypothetical format option (always on, and per-block select) as a share
of the summed pack bytes, for the tuning packs, the held-out packs and each
width; the unweighted mean over traces; the worst trace, regressions
(always-on net < 0), the ratio of binary decisions to the baseline's, and
the oracle references (free positions, per-block static flags).
"""

import argparse
import collections
import json
import sys


def pct(a, b):
    return 100.0 * a / b if b else 0.0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("results")
    ap.add_argument("--holdout", default="skia,sascha_hlsl")
    ap.add_argument("--schemes", default="")
    ap.add_argument("--per-trace", action="store_true")
    ap.add_argument("--markdown", action="store_true")
    a = ap.parse_args()
    hold = set(x for x in a.holdout.split(",") if x)
    rows = [json.loads(l) for l in open(a.results) if l.strip().startswith("{")]
    want = [s for s in a.schemes.split(";") if s]
    by = collections.OrderedDict()
    for r in rows:
        by.setdefault(r["spec"], []).append(r)
    specs = want or list(by)
    bad_rt = [r for r in rows if r.get("roundtrip") == 0]
    if bad_rt:
        print("ROUND TRIP FAILURES:", [(r["trace"], r["spec"]) for r in bad_rt])
    if any(not r["baseline_reproduced"] for r in rows):
        print("BASELINE NOT REPRODUCED in some traces")

    def agg(rs, key):
        return pct(sum(r[key] for r in rs), sum(r["pack_bytes"] for r in rs))

    sep = " | " if a.markdown else "  "
    head = ["scheme", "tune", "hold", "p1", "p8", "p16", "sel(all)",
            "mean", "worst", "regr", "dec x", "free", "blk-static"]
    if a.markdown:
        print("| " + " | ".join(head) + " |")
        print("|" + "---|" * len(head))
    else:
        print("%-44s" % head[0] + "".join("%10s" % h for h in head[1:]))
    for spec in specs:
        rs = by.get(spec, [])
        if not rs:
            continue
        pack = lambda r: r["trace"].rsplit("-p", 1)[0]
        width = lambda r: r["trace"].rsplit("-p", 1)[1]
        tune = [r for r in rs if pack(r) not in hold]
        held = [r for r in rs if pack(r) in hold]
        cols = [agg(tune, "always_net_bytes"), agg(held, "always_net_bytes")]
        for w in ("1", "8", "16"):
            cols.append(agg([r for r in rs if width(r) == w], "always_net_bytes"))
        cols.append(agg(rs, "select_net_bytes"))
        cols.append(sum(pct(r["always_net_bytes"], r["pack_bytes"]) for r in rs) /
                    len(rs))  # unweighted mean over traces
        worst = min(rs, key=lambda r: pct(r["always_net_bytes"], r["pack_bytes"]))
        cols.append(pct(worst["always_net_bytes"], worst["pack_bytes"]))
        regr = sum(1 for r in rs if r["always_net_bytes"] < 0)
        dec = sum(r["scheme_decisions"] for r in rs) / max(
            1, sum(r["baseline_decisions"] for r in rs))
        free = agg(rs, "free_bound_bytes")
        bst = agg(rs, "block_static_saving_bytes")
        if a.markdown:
            vals = ["`%s`" % spec] + ["%.2f%%" % v for v in cols] + [
                "%d/%d" % (regr, len(rs)), "%.2f" % dec, "%.2f%%" % free,
                "%.2f%%" % bst]
            print("| " + " | ".join(vals) + " |")
        else:
            print("%-44s" % spec + "".join("%9.2f%%" % v for v in cols) +
                  "%10s" % ("%d/%d" % (regr, len(rs))) + "%10.2f" % dec +
                  "%9.2f%%" % free + "%9.2f%%" % bst)
    if a.per_trace:
        for spec in specs:
            print("\n## %s" % spec)
            for r in sorted(by.get(spec, []), key=lambda r: r["trace"]):
                print("%-18s pack %9d  pos %8.0f B  save %8.0f B  net %6.2f%%  "
                      "sel %6.2f%%  mode %3d  framing %+d  dec %.2fx" % (
                          r["trace"], r["pack_bytes"], r["baseline_bits"] / 8,
                          r["coding_saving_bytes"],
                          pct(r["always_net_bytes"], r["pack_bytes"]),
                          pct(r["select_net_bytes"], r["pack_bytes"]),
                          r["mode_blocks"], r["always_framing_bytes"],
                          r["scheme_decisions"] / max(1, r["baseline_decisions"])))
    return 0


if __name__ == "__main__":
    sys.exit(main())
