#!/bin/bash
# Reproduces docs/development/arxp-v15b.md (research only).
#
#   scripts/bench/arxp_v15b.sh STEP...
#
# Steps run in build/v15b. It reuses build/v15a's lists and corpus links
# (run `scripts/bench/arxp_v15a.sh build` first if they are missing) and the
# review packs in $ARIXV_REVIEW (default /home/esw/dev/arix-v/build/review).
#   build    Release research build (build/rel)
#   sweep    family / age / selector ablation, C1 and C1h0 plans, all 13
#            packs at P = 1, 8, 16 (bytes; parallel, timings unused)
#   final    chosen settings with --det, writing build/v15b/out/*
#   bake     single-core encode timings under the perf lock (bake-p*.csv)
#   decode   decode latency (decode.csv) and peak heap (mem.csv) under the
#            perf lock, 16 threads
#   report   writes build/v15b/report.md
set -eo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DATA=${ARIXV_DATA:-/home/esw/dev/arix-v}
REVIEW=${ARIXV_REVIEW:-$DATA/build/review}
W=$ROOT/build/v15b
mkdir -p "$W/out"
ln -sfn "$ROOT/build/v15a/lists" "$W/lists"
ln -sfn "$DATA/corpus" "$W/corpus"
ln -sfn "$DATA/benchmark-deps" "$W/benchmark-deps"
TOOL=$ROOT/build/rel/arixv_arxp_v15b
C1="order=1,coding=1,hubs=1,cost=1,bias=4000,pref=512,pmax=32"
C1H0="order=1,coding=1,cost=1,bias=4000,pref=512,pmax=32"
# Families: 7 v1 (opcode/count/enum), 8 header, 16 id probs, 32 literals,
# 64 string probs, 128 string history; 127 = all probabilities, 255 = all.
cd "$W"

sweep() {  # OUT JOBS "ARGS"
  local out=$1 jobs=$2 args=$3
  for p in 1 8 16; do for l in lists/*.list; do echo "$p $l"; done; done |
    xargs -P"$jobs" -L1 bash -c 'n=$(basename "$1" .list); '"$TOOL"' run --label "$n" '"$args"' "$0" "@$1"' >"$out"
}

variants_for() {  # BASE_NAME BASE_KNOBS
  local b=$1 k=$2
  local v="--variant $b:$k --variant ${b}_q7:$k,bf=7"
  v="$v --variant ${b}_b255:$k,bf=255 --variant ${b}_b127:$k,bf=127"
  v="$v --variant ${b}_s255h:$k,sf=255,sel=0 --variant ${b}_s255a:$k,sf=255,sel=1"
  v="$v --variant ${b}_x:$k,bf=255,sf=255,sel=0 --variant ${b}_xa:$k,bf=255,sf=255,sel=1"
  echo "$v --variant ${b}_xn:$k,bf=255,sf=255,sel=2 --variant ${b}_xf:$k,bf=255,sf=255,sel=3"
}

for step in "$@"; do case $step in
build)
  cmake -S "$ROOT" -B "$ROOT/build/rel" -DCMAKE_BUILD_TYPE=Release -DARIXV_BUILD_RESEARCH_PACK=ON >/dev/null
  cmake --build "$ROOT/build/rel" -j --target arixv_arxp_v15b arixv_arxp_v15b_mem arixv_cli ;;
sweep)
  # Main grid on both S2 plans.
  sweep sweep-main.csv ${JOBS:-30} "--variant v1 $(variants_for C1 "$C1") $(variants_for H0 "$C1H0")"
  # Family and age ablation on the C1 plans.
  A="--variant C1:$C1"
  for f in 15 23 39 71 135 199; do A="$A --variant C1_b$f:$C1,bf=$f"; done
  for f in 7 15 23 39 71 127; do A="$A --variant C1_s${f}a:$C1,sf=$f,sel=1"; done
  for a in 1 2; do A="$A --variant C1_b255g$a:$C1,bf=255,age=$a --variant C1_xag$a:$C1,bf=255,sf=255,sel=1,age=$a"; done
  A="$A --variant C1_x127a:$C1,bf=127,sf=127,sel=1 --variant C1_b255s7a:$C1,bf=255,sf=7,sel=1"
  sweep sweep-ablation.csv ${JOBS:-30} "$A" ;;
final)
  # Locked settings: Q = extended within-block (255) + all-family stage-1
  # snapshots chosen by bytes (sel=1), on both S2 plans; QS2 = min.
  sweep final.csv ${JOBS:-26} "--det --out out --best QS2 --variant C1:$C1 --variant C1h0:$C1H0 --variant Q1:$C1,bf=255,sf=255,sel=1 --variant Qh0:$C1H0,bf=255,sf=255,sel=1 --variant E1:$C1,bf=7"
  # QF2: the same with the first stage-1 snapshot only (sel=3).
  sweep final-f.csv ${JOBS:-26} "--det --out out --best QF2 --variant Qf1:$C1,bf=255,sf=255,sel=3 --variant Qfh0:$C1H0,bf=255,sf=255,sel=3" ;;
bake)
  exec 9>/tmp/arixv-neon-experiments-perf.lock; flock -x 9
  for p in 1 8 16; do for l in lists/*.list; do n=$(basename "$l" .list)
    for v in v1 "C1:$C1" "C1h0:$C1H0" "Q1:$C1,bf=255,sf=255,sel=1" "Qh0:$C1H0,bf=255,sf=255,sel=1" "Qb:$C1,bf=255" "Qx:$C1,bf=255,sf=255,sel=0" "Qf:$C1,bf=255,sf=255,sel=3" "Qfh0:$C1H0,bf=255,sf=255,sel=3"; do
      taskset -c 2 "$TOOL" run --label "$n" --variant "$v" $p "@$l"
    done
  done >bake-p$p.csv; done
  exec 9>&- ;;
decode)
  # Per case: v1, S2 (v1 pack), E (ARXQ bf=7: v1 bytes through the research
  # decoder), Q (the QS2 pick).
  : >dgroups
  for f in out/*.QS2.*; do b=$(basename "$f"); c=${b%%.QS2.*}; n=${c%-p*}; p=${c##*-p}
    s2=$(ls -S out/$c.C1.arxp out/$c.C1h0.arxp | tail -1)
    echo "$n $p $REVIEW/data/$c.v1.arxp $s2 out/$c.E1.arxq $f out/$c.QF2.arxq" >>dgroups
  done
  exec 9>/tmp/arixv-neon-experiments-perf.lock; flock -x 9
  taskset -c 0-15 "$TOOL" time 16 13 <dgroups >decode.csv
  taskset -c 0-15 "${TOOL}_mem" time 16 3 <dgroups >mem.csv
  exec 9>&- ;;
report)
  python3 "$ROOT/scripts/bench/arxp_v15b_report.py" >report.md; cat report.md ;;
*) echo "unknown step $step" >&2; exit 2 ;;
esac; done
