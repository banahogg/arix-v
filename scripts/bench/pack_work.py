"""Compare block cost models on held-out packs from --profile-blocks JSONL."""

import argparse
import itertools
import json
import statistics
from collections import defaultdict

import numpy as np


def load(path):
    samples = defaultdict(list)
    with open(path, encoding="utf-8") as stream:
        for line in stream:
            row = json.loads(line)
            blocks = row["blocks"]
            if not row["verified"] or not row["id"]:
                raise ValueError("need verified profiles with --id")
            if sum(block["payload_bytes"] for block in blocks) + row["header_bytes"] != row["pack_bytes"]:
                raise ValueError("inconsistent pack size")
            for block in blocks:
                key = (row["id"], row["parallelism"], block["stage"], block["index"])
                samples[key].append(block)
    result = {}
    for key, records in samples.items():
        times = [record.pop("serial_ms") for record in records]
        if not all(record == records[0] for record in records):
            raise ValueError(f"different layouts for {key}")
        result[key] = (records[0], statistics.median(times) * 1e6)
    return result


def features(block):
    entropy = block["root_raw_bytes"] / 4 + block["residual_words"]
    copies = block["raw_bytes"] / 4 - entropy
    return entropy, copies, 1.0


def fit(inputs, times):
    """Nonnegative least squares by enumerating active terms (at most three)."""
    candidates = []
    for mask in itertools.product([False, True], repeat=inputs.shape[1]):
        weights = np.zeros(inputs.shape[1])
        active = list(mask)
        weights[active] = np.linalg.lstsq(inputs[:, active], times, rcond=None)[0]
        if np.all(weights >= 0):
            candidates.append(weights)
    return min(candidates, key=lambda weights: np.linalg.norm(inputs @ weights - times))


def evaluate(train, test, ratio=None, scale=1.0):
    predictions = defaultdict(list)
    for held in sorted({key[0] for key in test}):
        training = [value for key, value in train.items() if key[0] != held]
        if not training:
            raise ValueError("need at least two packs")
        inputs = np.array([features(block) for block, _ in training])
        if ratio is not None:
            inputs = (inputs[:, 0] * ratio + inputs[:, 1])[:, None]
        weights = fit(inputs, np.array([time for _, time in training]))
        if ratio is not None:
            weights = np.array([ratio, 1.0, 0.0]) * weights[0]
        weights[0] *= scale
        for key, (block, time) in test.items():
            if key[0] == held:
                predictions[key[:3]].append((time, features(block) @ weights))
    errors, observed, pairs, near_peak = [], [], [], []
    for group in predictions.values():
        for time, prediction in group:
            errors.append(abs(prediction - time))
            observed.append(time)
        if len(group) < 2:
            continue
        slowest = max(time for time, _ in group)
        selected = max(group, key=lambda item: item[1])[0]
        near_peak.append(selected >= 0.9 * slowest)
        for (first, left), (second, right) in itertools.combinations(group, 2):
            if max(first, second) > 1.1 * min(first, second):
                pairs.append(0.5 if left == right else float((first > second) == (left > right)))
    return dict(weighted_absolute_error=sum(errors) / sum(observed),
                pair_accuracy=statistics.mean(pairs) if pairs else None,
                near_peak=sum(near_peak), groups=len(near_peak), pairs=len(pairs))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profiles")
    parser.add_argument("--test", help="same layouts measured with another decoder build")
    args = parser.parse_args()
    train = load(args.profiles)
    test = load(args.test) if args.test else train
    if train.keys() != test.keys() or any(train[key][0] != test[key][0] for key in train):
        raise ValueError("training and test layouts differ")
    weights = fit(np.array([features(block) for block, _ in train.values()]),
                  np.array([time for _, time in train.values()]))
    print(json.dumps(dict(blocks=len(test), full_fit_ns=weights.tolist(),
                          raw=evaluate(train, test, ratio=1),
                          fixed={ratio: evaluate(train, test, ratio=ratio)
                                 for ratio in (8, 16, 32)},
                          work={scale: evaluate(train, test, scale=scale)
                                for scale in (0.5, 1.0, 2.0)}), indent=2))


if __name__ == "__main__":
    main()
