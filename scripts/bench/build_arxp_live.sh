#!/usr/bin/env bash
# Copyright (c) 2026, Eric Werness
# SPDX-License-Identifier: BSD-2-Clause
# Direct build for hosts with an older CMake. Run from the repository root.
# arxp_stream.cpp includes model.cpp to access its instruction primitives.
set -euo pipefail
mkdir -p build/live
sources=(
  src/{arixv,arixv_encode,arixv_pack,arixv_pack_encode,grammar_tables}.cpp
  src/{operand_cursor,pack_bulk,pack_bulk_encode,pack_features,tracker}.cpp
  tools/research/arxp_{joint_main,trace,patch_pos,patch_value_exp}.cpp
  tools/research/arxp_{remap_exp,residual_ctx,stream,live}.cpp
)
printf '%s\n' "${sources[@]}" | xargs -P "${JOBS:-4}" -n1 bash -ec '
  g++ -O3 -DNDEBUG -std=c++17 -pthread -DARIXV_ENCODER=1 -DARIXV_JOINT_BENCH=1 \
    -Iinclude -Isrc -Itools/research -ffunction-sections -fdata-sections \
    -c "$1" -o "build/live/${1##*/}.o"' _
objects=()
for src in "${sources[@]}"; do objects+=("build/live/${src##*/}.o"); done
g++ -pthread -Wl,--gc-sections "${objects[@]}" -o build/live/arixv_arxp_live
