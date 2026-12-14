#!/bin/bash
# Reproduces the final V1.5c experiments (docs/development/arxp-v15c.md,
# "Final experiments"; research only):
#   1. stage-1 snapshots on R2 (sf=255 vs sf=0);
#   2. the 64 KiB string-history cap (kCodecStrCap), 2x2 with (1);
#   3. clean bake timings (ID accounting off, the planner's overlay clear
#      hoisted) against the 6f38573 binary, and the R2 vs QF2 bake gap.
#
#   scripts/bench/arxp_v15c_final.sh STEP...
#
# Steps run in build/v15d. Needs build/v15a/lists (scripts/bench/arxp_v15a.sh
# build), V1.5c's build/v15c results, V1.5b's QF2 packs (build/v15b/out) and
# the review packs in $ARIXV_REVIEW.
#   build    build/rel research targets, and 6f38573's driver in
#            build/v15d/old (the timing control: accounting always on, the
#            per-miss overlay clear)
#   final    R2, N2 (sf=0), K2 (cap), KN2 (sf=0, cap) on all 13 packs,
#            P = 1, 8, 16, --det, --stats (final-*.csv, stats-*.txt, out/)
#   counts   planner work counters for the bake explanation (a scratch
#            instrumented build in build/v15d/instr; not part of the tree)
#   bake     single-core encode timings under the perf lock: new binary
#            with accounting off and on, and the 6f38573 binary; two
#            interleaved passes (bake.csv)
#   decode   decode latency (16 threads and serial) and peak heap under the
#            perf lock (decode16.csv, decode1.csv, mem.csv); checks that the
#            6f38573 decoder rejects capped packs
#   report   build/v15d/report.md
set -eo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DATA=${ARIXV_DATA:-/home/esw/dev/arix-v}
REVIEW=${ARIXV_REVIEW:-$DATA/build/review}
W=$ROOT/build/v15d
mkdir -p "$W/out"
ln -sfn "$ROOT/build/v15a/lists" "$W/lists"
ln -sfn "$DATA/corpus" "$W/corpus"
ln -sfn "$DATA/benchmark-deps" "$W/benchmark-deps"
TOOL=$ROOT/build/rel/arixv_arxp_v15b
OLD=$W/old/b/arixv_arxp_v15b
P0="order=1,coding=1,cost=1,pref=512,pmax=32"
C1="$P0,hubs=1,bias=4000"
H0="$P0,bias=4000"
R="lit=900,pids=1,bf=255,sel=3,id=184"   # R2 without its snapshot setting
Q="bf=255,sf=255,sel=3"                   # QF2's ARXQ settings
cd "$W"
lists() { (cd lists && ls *.list | sed 's/.list$//' | tr '\n' ' '); }
cases() { for p in 1 8 16; do for n in "$@"; do echo "$p $n"; done; done; }
run() {  # OUT JOBS NAMES "ARGS"
  local out=$1 jobs=$2 names=$3 args=$4
  cases $names | xargs -P"$jobs" -L1 bash -c "$TOOL"' run --label $1 '"$args"' $0 @lists/$1.list' >"$out"
}
policy() {  # NAME C1NAME H0NAME KEYS
  rm -f "stats-$1.txt"
  run "final-$1.csv" ${JOBS:-26} "$(lists)" "--det --out out --stats stats-$1.txt --best $1 --variant $2:$C1,$4 --variant $3:$H0,$4"
}

for step in "$@"; do case $step in
build)
  cmake -S "$ROOT" -B "$ROOT/build/rel" -DCMAKE_BUILD_TYPE=Release -DARIXV_BUILD_RESEARCH_PACK=ON >/dev/null
  cmake --build "$ROOT/build/rel" -j --target arixv_arxp_v15b arixv_arxp_v15b_mem arixv_cli
  if [ ! -x "$OLD" ]; then
    rm -rf old && mkdir -p old/src
    git -C "$ROOT" archive 6f38573 | tar -x -C old/src
    cmake -S old/src -B old/b -DCMAKE_BUILD_TYPE=Release -DARIXV_BUILD_RESEARCH_PACK=ON >/dev/null
    cmake --build old/b -j --target arixv_arxp_v15b arixv_arxp_v15b_mem
  fi ;;
final)
  policy R2 Rc1 Rch0 "$R,sf=255"
  policy N2 Nc1 Nch0 "$R,sf=0"
  policy K2 Kc1 Kch0 "$R,sf=255,cap=1"
  policy KN2 KNc1 KNch0 "$R,sf=0,cap=1"
  # R2 reproduces V1.5c's packs byte for byte.
  for f in ../v15c/out/*.R2.arxc; do cmp "$f" "out/$(basename "$f")"; done ;;
counts)
  # Planner work counters (steps, candidates, instructions compared in
  # Evaluate) from a scratch copy of the tree with counters added.
  python3 "$ROOT/scripts/bench/arxp_v15c_counts.py" "$ROOT" instr
  rm -f counts.txt
  for n in 0ad angle lumos quake3e sascha_glsl sascha_hlsl sascha_slang skia wicked xenia; do
    for p in 1 8 16; do
      for v in "Qf1:$C1,$Q" "Pl:$C1,pids=1,$Q,id=184" "L9:$C1,lit=900,$Q,id=184" "Rc1:$C1,lit=900,pids=1,$Q,id=184"; do
        echo "$n $p $v"
      done
    done
  done | xargs -P"${JOBS:-26}" -L1 bash -c 'r=$(instr/src/b/arixv_arxp_v15b run --label $0 --variant $2 $1 @lists/$0.list 2>&1 >/dev/null | grep PLANCOUNT); echo "$0 $1 ${2%%:*} $r"' >counts.txt ;;
bake)
  # One line per (pass, binary, accounting, case, variant); separate
  # processes, pinned to one core, interleaved so drift hits all alike.
  exec 9>/tmp/arixv-neon-experiments-perf.lock; flock -x 9
  : >bake.csv
  for pass in 1 2; do for p in 1 8 16; do for n in $(lists); do
    for v in v1 "S1:$C1" "Sh0:$H0" "Qf1:$C1,$Q" "Qfh0:$H0,$Q" "Rc1:$C1,$R,sf=255" "Rch0:$H0,$R,sf=255" \
             "Nc1:$C1,$R,sf=0" "Nch0:$H0,$R,sf=0" "Kc1:$C1,$R,sf=255,cap=1" "Kch0:$H0,$R,sf=255,cap=1" \
             "KNc1:$C1,$R,sf=0,cap=1" "KNch0:$H0,$R,sf=0,cap=1"; do
      echo "$pass,new,off,$(taskset -c 2 "$TOOL" run --label "$n" --variant "$v" $p "@lists/$n.list")" >>bake.csv
      case ${v%%:*} in v1|S1|Sh0|Qf1|Qfh0|Rc1|Rch0)
        echo "$pass,new,on,$(taskset -c 2 "$TOOL" run --idstats /dev/null --label "$n" --variant "$v" $p "@lists/$n.list")" >>bake.csv
        echo "$pass,old,on,$(taskset -c 2 "$OLD" run --label "$n" --variant "$v" $p "@lists/$n.list")" >>bake.csv ;;
      esac
    done
  done; done; done
  exec 9>&- ;;
decode)
  : >dgroups
  for f in out/*.R2.arxc; do b=$(basename "$f"); c=${b%%.R2.*}; n=${c%-p*}; p=${c##*-p}
    echo "$n $p $f out/$c.N2.arxc out/$c.K2.arxc out/$c.KN2.arxc ../v15b/out/$c.QF2.arxq" >>dgroups
  done
  # The 6f38573 reader must reject capped packs (unknown codec flag).
  for f in out/wicked-p1.K2.arxc out/vk-p8.KN2.arxc; do
    if echo "x 1 $f" | "$OLD" time 1 1 >/dev/null 2>&1; then echo "old reader accepted $f" >&2; exit 1; fi
  done
  exec 9>/tmp/arixv-neon-experiments-perf.lock; flock -x 9
  taskset -c 0-15 "$TOOL" time 16 13 <dgroups >decode16.csv
  taskset -c 2 "$TOOL" time 1 5 <dgroups >decode1.csv
  taskset -c 0-15 "${TOOL}_mem" time 16 3 <dgroups >mem.csv
  exec 9>&- ;;
report)
  python3 "$ROOT/scripts/bench/arxp_v15c_final_report.py" >report.md; cat report.md ;;
*) echo "unknown step $step" >&2; exit 2 ;;
esac; done
