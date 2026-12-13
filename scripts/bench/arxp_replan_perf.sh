#!/usr/bin/env bash
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
# Bake-time and decode-time measurements for docs/development/arxp-replan.md.
# Run from the repository root after scripts/bench/build_arxp_replan.sh.
# Holds the shared perf lock for the whole run. Sequential, one process.
set -euo pipefail
R=${REPLAN:-build/replan-o3/arixv_arxp_replan}
OUT=${OUT:-build/replan/perf}
LOCK=${LOCK:-/tmp/arixv-neon-experiments-perf.lock}
RUNS=${RUNS:-11}
CPUS=${CPUS:-0-15}
mkdir -p "$OUT/packs"
exec 9>"$LOCK"
flock -x 9
# 1. Bake: the production plan twice (noise), four single price sets and
#    the per-block choice among the five sets. Each run also verifies
#    determinism and decodes its bytes; those checks are inside enc/bake ms
#    only for the second encode, which this script does not count.
V="fixed:lit=600,pat=500,cmd=700 sk70:slit=700,klit=700 l800p600:lit=800,pat=600 l600p900:lit=600,pat=900"
B="blkg5:/lit=600,pat=500,cmd=700/slit=700,klit=700/lit=800,pat=600/lit=600,pat=900"
: > "$OUT/bake.csv"
for pass in 1 2; do
  for p in 1 8 16; do
    for l in corpus/packs/*.list; do
      n=$(basename "$l" .list)
      args=(--variant v2)
      if [ "$pass" = 1 ]; then
        for v in $V $B; do args+=(--variant "$v"); done
      fi
      taskset -c 0 "$R" run --label "$n" --out "$OUT/packs" "${args[@]}" "$p" "@$l" \
        | sed "s/^/$pass,/" >> "$OUT/bake.csv"
    done
  done
done
# 2. Decode: frozen rich-local against itself (noise), the per-pack choice
#    among the five sets and the per-block choice.
python3 - "$OUT" <<'PY'
import csv, sys
out = sys.argv[1]
rows = [r for r in csv.reader(open(f"{out}/bake.csv")) if r[0] == "1"]
best = {}
for r in rows:
    key = (r[1], r[2])
    if r[3] in ("v2", "fixed", "sk70", "l800p600", "l600p900"):
        if key not in best or int(r[7]) < best[key][1]:
            best[key] = (r[3], int(r[7]))
with open(f"{out}/pairs.txt", "w") as f:
    for (n, p), (v, _) in sorted(best.items()):
        base = f"{out}/packs/{n}-p{p}.v2.arxk"
        f.write(f"{p} aa {base} {base}\n")
        f.write(f"{p} pack {base} {out}/packs/{n}-p{p}.{v}.arxk\n")
        f.write(f"{p} block {base} {out}/packs/{n}-p{p}.blkg5.arxk\n")
PY
: > "$OUT/decode.csv"
while read -r p kind a b; do
  w=$(( p < 16 ? p : 16 ))
  taskset -c "$CPUS" "$R" time "$w" "$RUNS" "$a" "$b" | tail -n +2 \
    | sed "s/^/$p,$kind,/" >> "$OUT/decode.csv"
done < "$OUT/pairs.txt"
