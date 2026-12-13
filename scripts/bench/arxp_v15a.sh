#!/bin/bash
# Reproduces docs/development/arxp-v15a.md (research only).
#
#   scripts/bench/arxp_v15a.sh STEP...
#
# Steps run in build/v15a, which links corpus/ and benchmark-deps/ from
# $ARIXV_DATA (default: the main checkout, /home/esw/dev/arix-v) and reads
# the review packs in $ARIXV_REVIEW (default: $ARIXV_DATA/build/review).
#   build    Release research build (build/rel) and the frozen fa9ae12 CLI
#   sweep    lever sweeps and ablation on the original ten packs (bytes only,
#            parallel; timings from these runs are not used)
#   final    locked settings on all 13 packs at P = 1, 8, 16 with --det,
#            writing build/v15a/out/*.arxp and final.csv
#   frozen   decodes every research pack with the fa9ae12 CLI
#   bake     single-core encode timings under the perf lock (bake-p*.csv)
#   decode   decode latency and peak memory with the review harness
#   report   writes build/v15a/report.md
set -eo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DATA=${ARIXV_DATA:-/home/esw/dev/arix-v}
REVIEW=${ARIXV_REVIEW:-$DATA/build/review}
W=$ROOT/build/v15a
mkdir -p "$W/lists" "$W/out" "$W/tmp"
ln -sfn "$DATA/corpus" "$W/corpus"
ln -sfn "$DATA/benchmark-deps" "$W/benchmark-deps"
cp "$DATA"/corpus/packs/*.list "$REVIEW"/{vk,bw,naga}.list "$W/lists/"
ORIG="0ad angle lumos quake3e sascha_glsl sascha_hlsl sascha_slang skia wicked xenia"
TOOL=$ROOT/build/rel/arixv_arxp_v15a
PREF="pref=512,pmax=32"
C1="order=1,coding=1,hubs=1,cost=1,bias=4000,$PREF"
C1H0="order=1,coding=1,cost=1,bias=4000,$PREF"
cd "$W"

sweep() {  # OUT JOBS "ARGS" LISTS...
  local out=$1 jobs=$2 args=$3; shift 3
  for p in 1 8 16; do for l in "$@"; do echo "$p $l"; done; done |
    xargs -P"$jobs" -L1 bash -c 'n=$(basename "$1" .list); '"$TOOL"' run --label "$n" '"$args"' "$0" "@$1"' >"$out"
}
orig_lists() { for n in $ORIG; do echo "lists/$n.list"; done; }

for step in "$@"; do case $step in
build)
  cmake -S "$ROOT" -B "$ROOT/build/rel" -DCMAKE_BUILD_TYPE=Release -DARIXV_BUILD_RESEARCH_PACK=ON >/dev/null
  cmake --build "$ROOT/build/rel" -j --target arixv_arxp_v15a arixv_cli
  mkdir -p "$ROOT/build/fa9ae12/src"
  git -C "$ROOT" archive fa9ae12 | tar -x -C "$ROOT/build/fa9ae12/src"
  cmake -S "$ROOT/build/fa9ae12/src" -B "$ROOT/build/fa9ae12/b" -DCMAKE_BUILD_TYPE=Release -DARIXV_BUILD_TESTS=OFF -DARIXV_BUILD_TOOLS=OFF >/dev/null
  cmake --build "$ROOT/build/fa9ae12/b" -j --target arixv_cli ;;
sweep)
  sweep sweep1.csv ${JOBS:-30} "--variant v1 --variant cost1:cost=1 --variant lit500:lit=500 --variant lit700:lit=700 --variant lit850:lit=850 --variant lit1200:lit=1200 --variant lit1500:lit=1500 --variant bias4:bias=4000 --variant depth32:depth=32 --variant tree:coding=1 --variant sim:order=1 --variant simtree:order=1,coding=1 --variant simprim:order=1,coding=2 --variant cold:warm=0" $(orig_lists)
  K="cost=1,bias=4000,depth=16,pref=1024,pmax=1024"; B="order=1,coding=1,$K"
  sweep perblock.csv ${JOBS:-30} "--variant v1 --variant B:$B --variant Bbias:$B/cost=1,depth=16,pref=1024,pmax=1024/cost=1,bias=12000,depth=16,pref=1024,pmax=1024 --variant Bcost:$B/bias=4000,depth=16,pref=1024,pmax=1024 --variant Blit:$B/$K,lit=900/$K,lit=1100 --variant Bcold:$B,warm=0" $(orig_lists)
  sweep ablation.csv ${JOBS:-30} "--variant v1 --variant L_cost:cost=1 --variant L_bias:bias=4000 --variant L_pref:$PREF --variant L_group:order=1 --variant L_tree:coding=1 --variant L_simtree:order=1,coding=1 --variant L_hubs:hubs=1 --variant C1:$C1 --variant C1-cost:order=1,coding=1,hubs=1,bias=4000,$PREF --variant C1-bias:order=1,coding=1,hubs=1,cost=1,$PREF --variant C1-pref:order=1,coding=1,hubs=1,cost=1,bias=4000 --variant C1-hubs:$C1H0 --variant C1-tree:order=1,hubs=1,cost=1,bias=4000,$PREF --variant C1-group:coding=1,hubs=1,cost=1,bias=4000,$PREF --variant C1max:order=1,coding=1,hubs=1,cost=1,bias=4000,depth=16,pref=1024,pmax=1024" $(orig_lists)
  for f in sweep1 perblock ablation; do python3 "$ROOT/scripts/bench/arxp_v15a_sweep_summary.py" $f.csv; done ;;
final)
  sweep final.csv ${JOBS:-26} "--det --out out --best S3 --variant v1 --variant C1:$C1 --variant C1h0:$C1H0" lists/*.list
  for f in out/*.v1.arxp; do cmp "$f" "$REVIEW/data/$(basename "$f")"; done ;;
frozen)
  for f in out/*.arxp; do case $f in *.v1.arxp) continue;; esac
    b=$(basename "$f"); l=lists/${b%%-p*}.list; d=$(mktemp -u -p tmp)
    "$ROOT/build/fa9ae12/b/arixv" unpack -q "$f" "$d"
    i=0; while read -r m; do cmp "$m" "$(ls "$d"/$(printf %05d $i).*)"; i=$((i+1)); done <"$l"
    rm -rf "$d"; echo "ok $b"
  done | grep -c ok ;;
bake)
  exec 9>/tmp/arixv-neon-experiments-perf.lock; flock -x 9
  for p in 1 8 16; do for l in lists/*.list; do n=$(basename "$l" .list)
    for v in v1 "C1:$C1" "C1h0:$C1H0"; do taskset -c 2 "$TOOL" run --label "$n" --variant "$v" $p "@$l"; done
  done >bake-p$p.csv; done
  exec 9>&- ;;
decode)
  S="src/arixv.cpp src/arixv_encode.cpp src/arixv_pack.cpp src/arixv_pack_encode.cpp src/grammar_tables.cpp src/operand_cursor.cpp src/pack_bulk.cpp src/pack_bulk_encode.cpp src/pack_features.cpp src/tracker.cpp tools/research/arxp_joint_main.cpp tools/research/arxp_patch_pos.cpp tools/research/arxp_patch_value_exp.cpp tools/research/arxp_remap_exp.cpp tools/research/arxp_residual_ctx.cpp tools/research/arxp_trace.cpp tools/research/arxp_warm_root_stream.cpp"
  for m in "" -DMEMORY; do (cd "$ROOT" && g++ -O3 -std=c++17 -DNDEBUG -DARIXV_ENCODER=1 -DARIXV_JOINT_BENCH=1 -DARIXV_REPLAN_WARM=1 -Iinclude -Isrc -Itools/research -ffunction-sections -fdata-sections -Wl,--gc-sections -pthread $m "$REVIEW/compare.cpp" $S -o "$W/compare$m"); done
  while read -r n p v1 v2 v2k fw bw bk; do
    echo "$n $p $DATA/$v1 $REVIEW/data/$n-p$p.fast.arxp $DATA/$v2 $DATA/$bw out/$n-p$p.S3.arxp out/$n-p$p.C1.arxp"
  done <"$REVIEW/groups" >dgroups
  exec 9>/tmp/arixv-neon-experiments-perf.lock; flock -x 9
  taskset -c 0-15 ./compare 16 13 <dgroups >decode.csv
  taskset -c 0-15 ./compare-DMEMORY 16 3 <dgroups >mem.csv
  exec 9>&- ;;
report)
  python3 "$ROOT/scripts/bench/arxp_v15a_report.py" >report.md; cat report.md ;;
*) echo "unknown step $step" >&2; exit 2 ;;
esac; done
