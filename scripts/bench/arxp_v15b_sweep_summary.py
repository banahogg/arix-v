# V1.5b sweep summary (docs/development/arxp-v15b.md): pooled bytes per
# variant against a reference variant, by cohort and P.
#   python3 arxp_v15b_sweep_summary.py CSV [REF]
# Variants named X_* are compared with X (C1_* with C1, H0_* with H0) unless
# REF is given.
import csv, sys, statistics as st
from collections import defaultdict
ORIG = ['0ad', 'angle', 'lumos', 'quake3e', 'sascha_glsl', 'sascha_hlsl',
        'sascha_slang', 'skia', 'wicked', 'xenia']
HELD = ['vk', 'bw', 'naga']
B = defaultdict(dict)
for r in csv.reader(open(sys.argv[1])):
    name = r[2].split('=')[0]
    B[name][(r[0], int(r[1]))] = int(r[3])
ref_fixed = sys.argv[2] if len(sys.argv) > 2 else None
def ref_of(v):
    if ref_fixed: return ref_fixed
    return v.split('_')[0] if '_' in v else 'v1'
def pooled(v, ref, cs):
    cs = [c for c in cs if c in B[v] and c in B[ref]]
    a = sum(B[v][c] for c in cs); b = sum(B[ref][c] for c in cs)
    return 100 * (a / b - 1) if b else float('nan')
cohorts = {
    'orig': [(n, p) for n in ORIG for p in (1, 8, 16)],
    'no-wicked': [(n, p) for n in ORIG if n != 'wicked' for p in (1, 8, 16)],
    'P1': [(n, 1) for n in ORIG if n != 'wicked'],
    'P8': [(n, 8) for n in ORIG if n != 'wicked'],
    'P16': [(n, 16) for n in ORIG if n != 'wicked'],
    'held': [(n, p) for n in HELD for p in (1, 8, 16)],
}
print('| variant | ref | ' + ' | '.join(cohorts) + ' | worst (no-wicked) | median |')
print('|---|---|' + '---|' * len(cohorts) + '---|---|')
for v in B:
    ref = ref_of(v)
    if v == ref or ref not in B: continue
    cells = [f'{pooled(v, ref, cs):+.2f}%' for cs in cohorts.values()]
    per = [100 * (B[v][c] / B[ref][c] - 1) for c in cohorts['no-wicked']
           if c in B[v] and c in B[ref]]
    worst = max(per) if per else float('nan')
    med = st.median(per) if per else float('nan')
    print(f'| {v} | {ref} | ' + ' | '.join(cells) + f' | {worst:+.2f}% | {med:+.2f}% |')
