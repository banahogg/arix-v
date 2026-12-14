#!/bin/bash
# Reproduces docs/development/arxp-v15c.md (research only).
#
#   scripts/bench/arxp_v15c.sh STEP...
#
# Steps run in build/v15c. Needs build/v15a/lists (scripts/bench/arxp_v15a.sh
# build), build/v15b's final/final-f/decode results (arxp_v15b.sh) and the
# review packs in $ARIXV_REVIEW (default /home/esw/dev/arix-v/build/review).
#   build    Release research build (build/rel)
#   ids      where the ID bits go (--idstats, original ten packs): QF2
#            (ids0), C1 + mode 159 (ids1), R2 (ids2); *.summary
#   sweep    ID-mode, planner and ablation sweeps on the C1 plan, original
#            ten packs, P = 1, 8, 16 (s1..s7.csv; bytes only)
#   final    C2, R2, RX2 on all 13 packs with --det (final-{c,r,x}.csv, out/)
#   bake     single-core encode timings under the perf lock (bake-p*.csv)
#   decode   decode latency (16 threads) and peak heap under the perf lock
#   report   writes build/v15c/report.md
set -eo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DATA=${ARIXV_DATA:-/home/esw/dev/arix-v}
REVIEW=${ARIXV_REVIEW:-$DATA/build/review}
W=$ROOT/build/v15c
mkdir -p "$W/out"
ln -sfn "$ROOT/build/v15a/lists" "$W/lists"
ln -sfn "$DATA/corpus" "$W/corpus"
ln -sfn "$DATA/benchmark-deps" "$W/benchmark-deps"
TOOL=$ROOT/build/rel/arixv_arxp_v15b
P0="order=1,coding=1,cost=1,pref=512,pmax=32"
C1="$P0,hubs=1,bias=4000"
H0="$P0,bias=4000"
Q="bf=255,sf=255,sel=3"   # QF2's ARXQ settings (V1.5b)
ORIG="0ad angle lumos quake3e sascha_glsl sascha_hlsl sascha_slang skia wicked xenia"
cd "$W"

cases() {  # LISTS... -> "P name" lines
  for p in 1 8 16; do for n in "$@"; do echo "$p $n"; done; done
}
run() {  # OUT JOBS NAMES "ARGS"
  local out=$1 jobs=$2 names=$3 args=$4
  cases $names | xargs -P"$jobs" -L1 bash -c "$TOOL"' run --label $1 '"$args"' $0 @lists/$1.list' >"$out"
}
c1sweep() {  # OUT BASE_KEYS NAME:KEYS... (C1 plan, QF2 ARXQ settings)
  local out=$1 base=$2; shift 2
  local P1="$P0,hubs=1"
  local a="--variant base:$P1,$Q,$base"
  for v in "$@"; do a="$a --variant ${v%%:*}:$P1,$Q,${v#*:}"; done
  run "$out" ${JOBS:-30} "$ORIG" "$a"
}

for step in "$@"; do case $step in
build)
  cmake -S "$ROOT" -B "$ROOT/build/rel" -DCMAKE_BUILD_TYPE=Release -DARIXV_BUILD_RESEARCH_PACK=ON >/dev/null
  cmake --build "$ROOT/build/rel" -j --target arixv_arxp_v15b arixv_arxp_v15b_mem arixv_cli ;;
ids)
  rm -f ids0.txt ids1.txt ids2.txt
  run /dev/null ${JOBS:-30} "$ORIG" "--idstats ids0.txt --variant Qf1:$C1,$Q --variant Qfh0:$H0,$Q"
  run /dev/null ${JOBS:-30} "$ORIG" "--idstats ids1.txt --variant x:$C1,$Q,id=159"
  run /dev/null ${JOBS:-30} "$ORIG" "--idstats ids2.txt --variant Rc1:$C1,lit=900,pids=1,$Q,id=184 --variant Rch0:$H0,lit=900,pids=1,$Q,id=184"
  for f in ids0 ids1 ids2; do
    python3 "$ROOT/scripts/bench/arxp_v15c_ids.py" $f.txt >$f.summary
  done ;;
sweep)
  # Mode bits: 1 skip, 2 agree, 4 hist, 8 fresh, 16 near, 32 near-wide,
  # 64 explicit context, 128 def delta.
  c1sweep s1.csv bias=4000 skip:bias=4000,id=1 agree:bias=4000,id=2 \
    hist:bias=4000,id=4 fresh:bias=4000,id=8 near:bias=4000,id=16 \
    ddelta:bias=4000,id=128 dd_f:bias=4000,id=136 dd_n:bias=4000,id=144 \
    dd_fn:bias=4000,id=152 f_n:bias=4000,id=24 dd_fnx:bias=4000,id=159
  c1sweep s2.csv bias=4000,id=159 w:bias=4000,id=191 c:bias=4000,id=223 \
    wc:bias=4000,id=255 n_w:bias=4000,id=48 dd_nwx:bias=4000,id=183 \
    dd_fnw:bias=4000,id=184
  # Global planner scales without the ID cost model (negative).
  c1sweep s3.csv bias=4000,id=191 b0:bias=0,id=191 b2:bias=2000,id=191 \
    b8:bias=8000,id=191 l11:bias=4000,lit=1100,id=191 \
    l12:bias=4000,lit=1200,id=191 l14:bias=4000,lit=1400,id=191
  # Planner with the ID cost model (pids=1).
  c1sweep s4.csv bias=4000,id=191 p1:bias=4000,id=191,pids=1 \
    p1b2:bias=2000,id=191,pids=1 p1b8:bias=8000,id=191,pids=1 \
    p1l9:bias=4000,lit=900,id=191,pids=1
  c1sweep s5.csv bias=4000,id=191,pids=1,lit=900 \
    l8:bias=4000,lit=800,id=191,pids=1 l7:bias=4000,lit=700,id=191,pids=1 \
    l9b8:bias=8000,lit=900,id=191,pids=1 v1l9:bias=4000,lit=900,id=191
  # Leave-one-out from 191 (fixed plans).
  c1sweep s6.csv bias=4000,id=191 no_skip:bias=4000,id=190 \
    no_agree:bias=4000,id=189 no_hist:bias=4000,id=187 \
    no_fresh:bias=4000,id=183 no_near:bias=4000,id=175 \
    no_wide:bias=4000,id=159 no_dd:bias=4000,id=63 core:bias=4000,id=184 \
    core_nf:bias=4000,id=176
  # Replanned core vs full.
  c1sweep s7.csv bias=4000,id=184 rcore:bias=4000,lit=900,id=184,pids=1 \
    rfull:bias=4000,lit=900,id=191,pids=1
  for f in s1 s2 s3 s4 s5 s6 s7; do
    python3 "$ROOT/scripts/bench/arxp_v15b_sweep_summary.py" $f.csv base
  done ;;
final)
  # C2: QF2 plans, ARXC mode 184 (fixed-plan effect). R2: replanned with the
  # ID cost model (pids=1, lit=900), mode 184. RX2: R2 with mode 191.
  L=$(cd lists && ls *.list | sed 's/.list$//' | tr '\n' ' ')
  run final-c.csv ${JOBS:-26} "$L" "--det --out out --best C2 --variant Cc1:$C1,$Q,id=184 --variant Cch0:$H0,$Q,id=184"
  run final-r.csv ${JOBS:-26} "$L" "--det --out out --best R2 --variant Rc1:$C1,lit=900,pids=1,$Q,id=184 --variant Rch0:$H0,lit=900,pids=1,$Q,id=184"
  run final-x.csv ${JOBS:-26} "$L" "--det --out out --best RX2 --variant Rx1:$C1,lit=900,pids=1,$Q,id=191 --variant Rxh0:$H0,lit=900,pids=1,$Q,id=191" ;;
bake)
  exec 9>/tmp/arixv-neon-experiments-perf.lock; flock -x 9
  for p in 1 8 16; do for l in lists/*.list; do n=$(basename "$l" .list)
    for v in v1 "Qf1:$C1,$Q" "Qfh0:$H0,$Q" "Cc1:$C1,$Q,id=184" "Cch0:$H0,$Q,id=184" "Rc1:$C1,lit=900,pids=1,$Q,id=184" "Rch0:$H0,lit=900,pids=1,$Q,id=184"; do
      taskset -c 2 "$TOOL" run --label "$n" --variant "$v" $p "@$l"
    done
  done >bake-p$p.csv; done
  exec 9>&- ;;
decode)
  # Per case: V1 (review), S2 and QF2 (V1.5b), C2, R2.
  : >dgroups
  for f in out/*.R2.arxc; do b=$(basename "$f"); c=${b%%.R2.*}; n=${c%-p*}; p=${c##*-p}
    s2=$(ls -S ../v15b/out/$c.C1.arxp ../v15b/out/$c.C1h0.arxp | tail -1)
    echo "$n $p $REVIEW/data/$c.v1.arxp $s2 ../v15b/out/$c.QF2.arxq out/$c.C2.arxc $f" >>dgroups
  done
  exec 9>/tmp/arixv-neon-experiments-perf.lock; flock -x 9
  taskset -c 0-15 "$TOOL" time 16 13 <dgroups >decode.csv
  taskset -c 0-15 "${TOOL}_mem" time 16 3 <dgroups >mem.csv
  exec 9>&- ;;
report)
  python3 "$ROOT/scripts/bench/arxp_v15c_report.py" >report.md; cat report.md ;;
*) echo "unknown step $step" >&2; exit 2 ;;
esac; done
