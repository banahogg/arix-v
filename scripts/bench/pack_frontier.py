"""Score verified ARXP sweep profiles without using host timings for selection."""

import argparse
import json
import statistics
from collections import defaultdict
from fractions import Fraction


def work(block):
    return block["raw_bytes"] + 15 * (block["root_raw_bytes"] + 4 * block["residual_words"])


def schedule(jobs, workers):
    """List schedule in dispatch order. Each stage starts with an idle pool."""
    loads = [0] * workers
    for job in jobs:
        loads[loads.index(min(loads))] += job
    return max(loads)


def layout(row):
    p = row["parallelism"]
    return (row.get("hub_target", p // 2), row.get("chains", 0),
            row.get("target", p), row["two_pass"])


def candidates(row):
    p = min(row["parallelism"] or 8, row["members"])
    widths = sorted({1, min(p, 4), max(1, p // 2), p})
    first, second = ([work(b) for b in row["blocks"] if b["stage"] == stage]
                     for stage in (1, 2))
    for order in ("index", "work"):
        jobs = second
        if order == "work":
            jobs = sorted(second, reverse=True)
            if jobs == second or not all("work_ms" in w for w in row["workers"]):
                continue
        costs = {w: schedule(first, w) + schedule(jobs, w) for w in widths}
        times = {w["w"]: w["pack_ms" if order == "index" else "work_ms"]
                 for w in row["workers"]}
        yield dict(layout=layout(row), order=order, costs=costs, ms=times,
                   hubs=sum(b["members"] for b in row["blocks"] if b["stage"] == 1),
                   stages=[len(first), len(second)], size=row["pack_bytes"],
                   scratch=row["scratch_size"], largest=row["largest_block_bytes"],
                   peak=row["worst_job_peak"])


def frontier(options, metric):
    """Keep only points that improve size as the allowed slowdown increases."""
    best = None
    for item in sorted(options, key=lambda x: (x[metric], x["size"], x["largest"],
                                                x["scratch"], x["layout"], x["order"])):
        if best is None or item["size"] < best:
            yield item
            best = item["size"]


def evaluate(rows, memory_pct, budgets):
    p = rows[0]["parallelism"]
    indexed = {layout(r): r for r in rows}
    if len(rows) != len(indexed):
        raise ValueError("duplicate layout; supply one run per host")
    baseline = indexed.get((p // 2, 0, p, False))
    if baseline is None:
        raise ValueError("missing public baseline")
    base = next(candidates(baseline))
    options = []
    for row in rows:
        if any(row[k] != baseline[k] for k in ("flags", "budget", "members", "original_bytes")):
            raise ValueError("inconsistent input or encoder flags")
        for item in candidates(row):
            if item["ms"].keys() != base["ms"].keys():
                raise ValueError("inconsistent measured widths")
            item["predicted"] = max(Fraction(v, max(1, base["costs"][w]))
                                    for w, v in item["costs"].items())
            item["observed"] = max(v / base["ms"][w] for w, v in item["ms"].items())
            item["eligible"] = all(item[k] * 100 <= base[k] * memory_pct
                                   for k in ("largest", "scratch"))
            options.append(item)
    eligible = [x for x in options if x["eligible"]]
    predicted = list(frontier(eligible, "predicted"))
    observed = list(frontier(eligible, "observed"))
    picks = {}
    for budget in budgets:
        chosen = min((x for x in predicted if x["predicted"] * 100 <= budget),
                     key=lambda x: x["size"])
        oracle = min(x["size"] for x in observed if x["observed"] <= budget / 100)
        picks[budget] = dict(choice=chosen, oracle_bytes=oracle,
                             miss=chosen["observed"] > budget / 100)
    return dict(id=baseline["id"], parallelism=p, memory_pct=memory_pct,
                baseline=base, encodes=len(rows), baseline_encode_ms=baseline["encode_ms"],
                encode_ms=sum(r["encode_ms"] for r in rows),
                candidates=options, predicted=predicted, observed=observed, picks=picks)


def shortlist(rows):
    """Retrospective four-encode subset of the full sweep at P >= 8."""
    p = rows[0]["parallelism"]
    keep = {(p // 2, 0, p, False), (p // 2, 1, p, False),
            (p // 2, 2, p, True), (p, 4, p + p // 2, True)}
    selected = [r for r in rows if layout(r) in keep]
    if p < 8 or len(selected) != len(keep):
        raise ValueError("shortlist requires a full sweep with P >= 8")
    return selected


def summarize(results, budgets):
    """Pool bytes across packs, but give every pack equal weight for latency."""
    print("P budget packs bytes_pct oracle_pct misses median_time_pct_by_workers")
    for p in sorted({r["parallelism"] for r in results}):
        rows = [r for r in results if r["parallelism"] == p]
        total = sum(r["baseline"]["size"] for r in rows)
        widths = rows[0]["baseline"]["ms"].keys()
        if any(r["baseline"]["ms"].keys() != widths for r in rows):
            raise ValueError("inconsistent measured widths across packs")
        for budget in budgets:
            picks = [r["picks"][budget] for r in rows]
            size = sum(x["choice"]["size"] for x in picks)
            oracle = sum(x["oracle_bytes"] for x in picks)
            times = []
            for w in widths:
                ratio = statistics.median(x["choice"]["ms"][w] / r["baseline"]["ms"][w]
                                          for x, r in zip(picks, rows))
                times.append(f"w{w}={100 * (ratio - 1):+.1f}")
            print(p, budget, len(rows), f"{100 * (size / total - 1):+.2f}",
                  f"{100 * (oracle / total - 1):+.2f}", sum(x["miss"] for x in picks), *times)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profiles", help="one --sweep JSONL or paired two-pass profiles")
    parser.add_argument("--shortlist", action="store_true", help="score a four-layout subset")
    parser.add_argument("--summary", action="store_true", help="compact table instead of JSONL")
    parser.add_argument("--memory-pct", type=int, default=200,
                        help="maximum scratch and largest block relative to baseline")
    parser.add_argument("--budgets", type=int, nargs="+", default=[100, 110, 125, 150])
    args = parser.parse_args()
    if min(args.budgets + [args.memory_pct]) < 100:
        parser.error("percentages must allow the baseline (at least 100)")
    groups = defaultdict(list)
    with open(args.profiles, encoding="utf-8") as stream:
        for line in stream:
            row = json.loads(line)
            if not row["verified"] or not row["id"] or not row["workers"]:
                raise ValueError("expected verified profiles with pack IDs and worker timings")
            if row["header_bytes"] + sum(b["payload_bytes"] for b in row["blocks"]) != row["pack_bytes"]:
                raise ValueError("inconsistent pack size")
            groups[row["id"], row["parallelism"]].append(row)
    if not groups:
        parser.error("empty profile")
    results = [evaluate(shortlist(rows) if args.shortlist else rows, args.memory_pct, args.budgets)
               for rows in groups.values()]
    if args.summary:
        summarize(results, args.budgets)
    else:
        for result in results:
            print(json.dumps(result, default=float))


if __name__ == "__main__":
    main()
