#!/usr/bin/env bash
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
# Bake and decode timing of warm roots on replanned packs
# (docs/development/arxp-replan.md). Run from the repository root after
#   OUT=build/replan-o3w WARM=1 scripts/bench/build_arxp_replan.sh
#   REPLAN=build/replan-o3w/arixv_arxp_replan_warm OUT=build/replan/w1 KEEP=1 \
#     WARM=s1s2-warm-ext-first-wres,s1s2-warm-ext-first,pb-warm-ext \
#     scripts/bench/arxp_replan_sweep.sh v2 fixed:lit=600,pat=500,cmd=700 \
#     sk70:slit=700,klit=700 l800p600:lit=800,pat=600 l600p900:lit=600,pat=900
# STAGE=bake runs the single-core bake pass, STAGE=groups writes the decode
# groups, STAGE=decode times them (also usable on another host with R set).
set -euo pipefail
R=${REPLAN:-build/replan-o3w/arixv_arxp_replan_warm}
IN=${IN:-build/replan/w1}
OUT=${OUT:-build/replan/wperf}
LOCK=${LOCK:-/tmp/arixv-neon-experiments-perf.lock}
RUNS=${RUNS:-11}
CPUS=${CPUS:-0-15}
CAP=${CAP:-16}
STAGE=${STAGE:-all}
POLS=s1s2-warm-ext-first-wres,s1s2-warm-ext-first,pb-warm-ext
SETS="v2 fixed:lit=600,pat=500,cmd=700 sk70:slit=700,klit=700 l800p600:lit=800,pat=600 l600p900:lit=600,pat=900"
mkdir -p "$OUT"
lock() { exec 9>"$LOCK"; flock -x 9; }
if [ "$STAGE" = all ] || [ "$STAGE" = bake ]; then
  lock
  : > "$OUT/bake.csv"
  for p in 1 8 16; do
    for l in corpus/packs/*.list; do
      args=()
      for v in $SETS; do args+=(--variant "$v"); done
      taskset -c 0 "$R" run --label "$(basename "$l" .list)" --warm "$POLS" \
        "${args[@]}" "$p" "@$l" >> "$OUT/bake.csv"
    done
  done
  exec 9>&-
fi
if [ "$STAGE" = all ] || [ "$STAGE" = groups ]; then
  # Per case: frozen rich-local twice (A/A noise), warm-only, replan best5,
  # warm on the replan winner and the three warm-selected packs.
  python3 - "$IN" "$OUT" <<'PY'
import csv, sys
inp, out = sys.argv[1], sys.argv[2]
S5 = ["v2", "fixed", "sk70", "l800p600", "l600p900"]
W = "s1s2-warm-ext-first-wres"
rows = {}
for r in csv.reader(open(f"{inp}/all.csv")):
    rows[(r[0], r[1], r[2])] = int(r[6])
cases = sorted({(k[0], k[1]) for k in rows})
with open(f"{out}/groups.txt", "w") as g, open(f"{out}/labels.txt", "w") as lab:
    for n, p in cases:
        f = lambda v, ext: f"{inp}/{n}-p{p}.{v}.{ext}"
        best = lambda key: min(S5, key=lambda s: (rows[(n, p, key(s))], S5.index(s)))
        rw = best(lambda s: s)
        files = [("frozen", f("v2", "arxk")), ("frozen-aa", f("v2", "arxk")),
                 ("warm-only", f(f"v2+{W}", "arxw")), ("replan5", f(rw, "arxk")),
                 ("winner-wres", f(f"{rw}+{W}", "arxw"))]
        for pol in (W, "s1s2-warm-ext-first", "pb-warm-ext"):
            s = best(lambda s: f"{s}+{pol}")
            files.append((f"select-{pol}", f(f"{s}+{pol}", "arxw")))
        g.write(p + " " + " ".join(x for _, x in files) + "\n")
        lab.write(f"{n} {p} " + " ".join(x for x, _ in files) + "\n")
PY
fi
if [ "$STAGE" = all ] || [ "$STAGE" = decode ]; then
  lock
  : > "$OUT/decode.csv"
  while read -r p files; do
    w=$(( p < CAP ? p : CAP ))
    echo "$files" > "$OUT/group.tmp"
    taskset -c "$CPUS" "$R" wtime "$w" "$RUNS" "$OUT/group.tmp" | tail -n +2 \
      | sed "s/^/$p,/" >> "$OUT/decode.csv"
  done < "$OUT/groups.txt"
  rm -f "$OUT/group.tmp"
fi
