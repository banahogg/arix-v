#!/usr/bin/env python3
"""Scratch instrumented build for docs/development/arxp-v15c.md (research).

    arxp_v15c_counts.py ROOT DIR

Copies the working tree's tracked files to DIR/src, adds planner work
counters to src/pack_block.inc (printed to stderr as one PLANCOUNT line at
exit), and builds DIR/src/b/arixv_arxp_v15b. Nothing in the tree changes.
"""
import os
import shutil
import subprocess
import sys

root, out = sys.argv[1], os.path.abspath(sys.argv[2])
src = os.path.join(out, 'src')
shutil.rmtree(out, ignore_errors=True)
files = subprocess.run(['git', '-C', root, 'ls-files'], check=True,
                       capture_output=True, text=True).stdout.split('\n')
for f in files:
    if not f or f.startswith(('benchmark-deps', 'grammar-deps')):
        continue
    if not os.path.isfile(os.path.join(root, f)):
        continue
    os.makedirs(os.path.dirname(os.path.join(src, f)), exist_ok=True)
    shutil.copy2(os.path.join(root, f), os.path.join(src, f))

p = os.path.join(src, 'src/pack_block.inc')
s = open(p).read()
edits = [
    ("class Planner {", '''struct PlanCounters {
  uint64_t steps = 0, lit_steps = 0, cands = 0, eval_insts = 0,
           pref_scanned = 0, idx_len = 0, commits = 0, commit_insts = 0;
  ~PlanCounters() {
    std::fprintf(stderr,
                 "PLANCOUNT steps=%llu lit=%llu cands=%llu eval_insts=%llu "
                 "pref_scanned=%llu idx_len=%llu commits=%llu "
                 "commit_insts=%llu\\n",
                 (unsigned long long)steps, (unsigned long long)lit_steps,
                 (unsigned long long)cands, (unsigned long long)eval_insts,
                 (unsigned long long)pref_scanned, (unsigned long long)idx_len,
                 (unsigned long long)commits,
                 (unsigned long long)commit_insts);
  }
};
inline PlanCounters g_pc;

class Planner {''', 1),
    ("""    while (pos < n) {
      const CostQ16 flag1 = md_.start[prev_copy].Cost(true);""",
     """    while (pos < n) {
      ++g_pc.steps;
      const CostQ16 flag1 = md_.start[prev_copy].Cost(true);""", 1),
    ("""          const auto& lst = it->second;
          size_t taken = 0;""", """          const auto& lst = it->second;
          g_pc.idx_len += lst.size();
          size_t taken = 0;""", 1),
    ("""               ++scanned) {
            --i;""", """               ++scanned) {
            --i;
            ++g_pc.pref_scanned;""", 1),
    ("""      for (const Cand& c : cands) {
        uint32_t len = 0;""", """      for (const Cand& c : cands) {
        ++g_pc.cands;
        uint32_t len = 0;""", 1),
    ("""      } else {
        md_.start[prev_copy].Code(false);
        ++pos;""", """      } else {
        ++g_pc.lit_steps;
        md_.start[prev_copy].Code(false);
        ++pos;""", 1),
    ("""      if (!SameAbs(T, pos + j, B, p + j)) break;""",
     """      if (!SameAbs(T, pos + j, B, p + j)) break;
      ++g_pc.eval_insts;""", 1),
    ("""    if (ids_) overlay_.clear();
    for (uint32_t j = 0; j < len; ++j) {""", """    if (ids_) overlay_.clear();
    ++g_pc.commits;
    g_pc.commit_insts += len;
    for (uint32_t j = 0; j < len; ++j) {""", 1),
]
for a, b, n in edits:
    assert s.count(a) >= 1, a
    s = s.replace(a, b, n)
open(p, 'w').write(s)
b = os.path.join(src, 'b')
subprocess.run(['cmake', '-S', src, '-B', b, '-DCMAKE_BUILD_TYPE=Release',
                '-DARIXV_BUILD_RESEARCH_PACK=ON'], check=True,
               stdout=subprocess.DEVNULL)
subprocess.run(['cmake', '--build', b, '-j', '--target', 'arixv_arxp_v15b'],
               check=True, stdout=subprocess.DEVNULL)
