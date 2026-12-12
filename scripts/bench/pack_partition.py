"""Compare paired initial layouts and two-pass or production encodes."""

import argparse
import json
import statistics
from collections import defaultdict

from pack_frontier import candidates


def metrics(row):
    blocks = [b for b in row["blocks"] if b["stage"] == 2]
    work = [b["raw_bytes"] + 15 * (b["root_raw_bytes"] + 4 * b["residual_words"])
            for b in blocks]
    return {
        "bytes": row["pack_bytes"],
        "encode": row["encode_ms"],
        "work": sum(work),
        "max_work": max(work, default=0),
        "max_ms": row["stage2_job_ms_max"],
        "peak": row["worst_job_peak"],
        **{f'w{w["w"]}': w["pack_ms"] for w in row["workers"]},
    }


def check_planner(base, selected):
    """Reconstruct the production limits from final counters in wire order."""
    original = base["pack_bytes"]
    saved = original - selected["pack_bytes"]
    if saved < 0 or (saved == 0 and selected["pack_fnv64"] != base["pack_fnv64"]):
        raise ValueError("planner failed to keep the initial layout on a tie or loss")
    for field in ("scratch_size", "largest_block_bytes"):
        if selected[field] > 2 * base[field]:
            raise ValueError(f"planner exceeded {field} limit")
    budget = base["budget"] or 150
    allowed = 100 + (budget - 100) * min(50, 1000 * saved // original) // 50
    initial, final = (next(candidates(row))["costs"] for row in (base, selected))
    if any(100 * final[w] > allowed * initial[w] for w in initial):
        raise ValueError("planner exceeded estimated work allowance")


def load(path, planner):
    pairs = defaultdict(dict)
    with open(path, encoding="utf-8") as stream:
        for line in stream:
            row = json.loads(line)
            key = row["id"], row["parallelism"]
            if planner and row["two_pass"]:
                raise ValueError("--planner needs initial and production profiles")
            mode = not row["single_layout"] if planner else row["two_pass"]
            if not row["verified"] or not key[0] or mode in pairs[key]:
                raise ValueError(f"{path}: invalid or duplicate measurement for {key}")
            for block in row["blocks"]:
                del block["serial_ms"]
            pairs[key][mode] = row
    return pairs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profiles", nargs="+", help="one JSONL file per repetition")
    parser.add_argument("--planner", action="store_true",
                        help="compare --initial-layout with --profile-blocks")
    args = parser.parse_args()
    samples = [load(path, args.planner) for path in args.profiles]
    if not samples[0] or any(s.keys() != samples[0].keys() for s in samples):
        raise ValueError("need the same set of pack IDs and parallelisms in every run")
    changes = defaultdict(list)
    first_pair = next(iter(samples[0].values()))
    fields = metrics(next(iter(first_pair.values()))).keys()
    for key, pair in sorted(samples[0].items()):
        values = defaultdict(list)
        for sample in samples:
            if sample[key].keys() != {False, True}:
                raise ValueError(f"missing baseline or candidate for {key}")
            if args.planner:
                check_planner(sample[key][False], sample[key][True])
            for mode, row in sample[key].items():
                if row["blocks"] != pair[mode]["blocks"]:
                    raise ValueError(f"layout changed across repetitions for {key}")
                for field in ("original_bytes", "members", "flags", "budget"):
                    if row[field] != pair[False][field]:
                        raise ValueError(f"{field} differs for {key}")
                n = row["stage1_blocks"]
                if not args.planner and (n != pair[False]["stage1_blocks"] or
                                         row["blocks"][:n] != pair[False]["blocks"][:n]):
                    raise ValueError(f"stage 1 differs for {key}")
                data = metrics(row)
                if fields != data.keys():
                    raise ValueError("inconsistent worker counts")
                for name, value in data.items():
                    values[name, mode].append(value)
        for name in fields:
            base, test = (statistics.median(values[name, mode]) for mode in (False, True))
            changes[name].append(100 * (test / base - 1) if base else None)
    print("pack P", *changes, "(% change)")
    for key, row in zip(sorted(samples[0]), zip(*changes.values())):
        print(*key, *("n/a" if x is None else f"{x:+.1f}" for x in row))
    print("median", *(f"{statistics.median(v):+.1f}" if None not in v else "n/a"
                      for v in changes.values()))


if __name__ == "__main__":
    main()
