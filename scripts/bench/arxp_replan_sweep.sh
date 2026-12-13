#!/usr/bin/env bash
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
# Runs `arixv_arxp_replan run` for every corpus pack at P=1, 8 and 16 with
# the given variant specs (docs/development/arxp-replan.md). From the
# repository root:
#   OUT=build/replan/sweep scripts/bench/arxp_replan_sweep.sh v2 lit80:lit=800
# KEEP=1 also writes the v2 and rich-local packs to $OUT. WARM=POL,... also
# bakes those warm-root policies (needs REPLAN=...arixv_arxp_replan_warm).
set -euo pipefail
export R=${REPLAN:-build/research/arixv_arxp_replan}
export OUT=${OUT:?set OUT}
export VARIANTS="$*" WARM=${WARM:-} KEEP=${KEEP:-}
mkdir -p "$OUT"
for p in ${WIDTHS:-1 8 16}; do
  for l in corpus/packs/*.list; do echo "$p $l"; done
done | xargs -P "${JOBS:-8}" -L1 bash -c '
  n=$(basename "$1" .list)
  args=()
  for v in $VARIANTS; do args+=(--variant "$v"); done
  "$R" run --label "$n" ${KEEP:+--out "$OUT"} ${WARM:+--warm "$WARM"} "${args[@]}" "$0" "@$1" \
    > "$OUT/$n-p$0.csv"'
cat "$OUT"/*-p*.csv > "$OUT/all.csv"
