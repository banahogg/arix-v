#!/usr/bin/env bash
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
# Optimized direct build of the replanning driver with the same switches as
# build_arxp_live.sh (docs/development/arxp-replan.md). Run from the
# repository root. OUT sets the build directory. WARM=1 builds
# arixv_arxp_replan_warm with the warm-root prototype instead.
set -euo pipefail
OUT=${OUT:-build/replan-o3}
mkdir -p "$OUT"
sources=(
  src/{arixv,arixv_encode,arixv_pack,arixv_pack_encode,grammar_tables}.cpp
  src/{operand_cursor,pack_bulk,pack_bulk_encode,pack_features,tracker}.cpp
  tools/research/arxp_{joint_main,trace,patch_pos,patch_value_exp}.cpp
  tools/research/arxp_{remap_exp,residual_ctx,replan}.cpp
)
name=arixv_arxp_replan
defs=""
if [ -n "${WARM:-}" ]; then
  sources+=(tools/research/arxp_warm_root{,_stream}.cpp)
  name=arixv_arxp_replan_warm
  defs=-DARIXV_REPLAN_WARM=1
else
  sources+=(tools/research/arxp_stream.cpp)
fi
export OUT defs
printf '%s\n' "${sources[@]}" | xargs -P "${JOBS:-4}" -n1 bash -ec '
  g++ -O3 -DNDEBUG -std=c++17 -pthread -DARIXV_ENCODER=1 -DARIXV_JOINT_BENCH=1 $defs \
    -Iinclude -Isrc -Itools/research -ffunction-sections -fdata-sections \
    -c "$1" -o "$OUT/${1##*/}.o"' _
objects=()
for src in "${sources[@]}"; do objects+=("$OUT/${src##*/}.o"); done
g++ -pthread -Wl,--gc-sections "${objects[@]}" -o "$OUT/$name"
