# V1.5c report (docs/development/arxp-v15c.md): bytes, bake time, decode
# latency and memory. Run in build/v15c; reads ../v15b (S2, QF2) and ../v15a
# (V1, FAST, V2, warm5) for the reference columns.
import csv, statistics as st
from collections import defaultdict
ORIG = ['0ad', 'angle', 'lumos', 'quake3e', 'sascha_glsl', 'sascha_hlsl',
        'sascha_slang', 'skia', 'wicked', 'xenia']
NW = [n for n in ORIG if n != 'wicked']
HELD = ['vk', 'bw', 'naga']
PS = (1, 8, 16)
B = defaultdict(dict)
pick = defaultdict(dict)
def load(path, best_names=()):
    for r in csv.reader(open(path)):
        c = (r[0], int(r[1]))
        name = r[2]
        if '=' in name:
            k, v = name.split('=', 1)
            pick[k][c] = v
            continue
        B[name][c] = int(r[3])
for f in ('final-c.csv', 'final-r.csv', 'final-x.csv', '../v15b/final.csv',
          '../v15b/final-f.csv'):
    load(f)
for r in csv.reader(open('../v15a/final.csv')):
    if r[2] == 'v1':
        B['V1'][(r[0], int(r[1]))] = int(r[3])
names15a = ['V1', 'FAST', 'V2', 'warm5', 'S3', 'C1']
for r in csv.reader(open('../v15a/decode.csv')):
    c = (r[0], int(r[1])); m = names15a[int(r[2])]
    if m in ('FAST', 'V2', 'warm5'):
        B[m][c] = int(r[3])
cases = list(B['Cc1'])
mn = lambda a, b: {c: min(B[a][c], B[b][c]) for c in cases}
B['S2'] = mn('C1', 'C1h0')
B['QF2'] = mn('Qf1', 'Qfh0')
B['C2'] = mn('Cc1', 'Cch0')
B['R2'] = mn('Rc1', 'Rch0')
B['RX2'] = mn('Rx1', 'Rxh0')
B['auto'] = mn('V2', 'V1')
for m in ('QF2', 'R2'):
    B['auto+' + m] = {c: min(B['V2'][c], B[m][c]) for c in cases}

def pooled(m, packs, ps=PS, ref='V1'):
    cs = [(n, p) for n in packs for p in ps]
    a = sum(B[m][c] for c in cs); b = sum(B[ref][c] for c in cs)
    return a, b, 100 * (a / b - 1)

out = []
def P(*a): out.append(' '.join(str(x) for x in a))
modes = ['V1', 'FAST', 'V2', 'auto', 'warm5', 'S2', 'QF2', 'C2', 'R2', 'RX2',
         'auto+QF2', 'auto+R2']
cohorts = (('original without Wicked (27 cases)', NW),
           ('original, all ten (30)', ORIG),
           ('held-out vk/bw/naga (9)', HELD),
           ('0ad (3)', ['0ad']), ('angle (3)', ['angle']),
           ('Wicked (3)', ['wicked']))
for cohort, packs in cohorts:
    P(f'## {cohort}: pooled bytes')
    P('| mode | bytes | vs V1 | vs S2 | vs QF2 | vs V2 | vs auto | vs warm5 |')
    P('|---|---|---|---|---|---|---|---|')
    for m in modes:
        a, _, v1 = pooled(m, packs)
        cells = [f'{pooled(m, packs, PS, r)[2]:+.2f}%' for r in
                 ('S2', 'QF2', 'V2', 'auto', 'warm5')]
        P(f'| {m} | {a:,} | {v1:+.2f}% | ' + ' | '.join(cells) + ' |')
    P('')
    P('| mode | P=1 vs QF2 | P=8 vs QF2 | P=16 vs QF2 | median per case vs QF2 | worst | best | cases worse than QF2 |')
    P('|---|---|---|---|---|---|---|---|')
    for m in ('C2', 'R2', 'RX2'):
        cs = [(n, p) for n in packs for p in PS]
        r = [100 * (B[m][c] / B['QF2'][c] - 1) for c in cs]
        bp = [f"{pooled(m, packs, (p,), 'QF2')[2]:+.2f}%" for p in PS]
        P(f'| {m} | ' + ' | '.join(bp) + f' | {st.median(r):+.2f}% | {max(r):+.2f}% | {min(r):+.2f}% | {sum(x > 0 for x in r)} |')
    P('')

P('## Remaining gap (pooled; ratio − 1 with the named denominator)')
P('| numerator / denominator | no Wicked | all ten | held-out |')
P('|---|---|---|---|')
for a, b in (('R2', 'QF2'), ('R2', 'S2'), ('R2', 'V1'), ('R2', 'V2'),
             ('R2', 'auto'), ('R2', 'warm5'), ('auto+R2', 'auto'),
             ('auto+R2', 'warm5'), ('QF2', 'warm5')):
    P(f'| {a} / {b} | ' + ' | '.join(f'{pooled(a, ps_, PS, b)[2]:+.2f}%'
                                     for ps_ in (NW, ORIG, HELD)) + ' |')
P('')
ch = defaultdict(int)
for c in cases:
    ch[('V2' if B['V2'][c] < B['R2'][c] else 'R2', c[0] in HELD)] += 1
P('auto+R2 picks (choice, held-out):', dict(ch))
P('')

P('## Per case bytes')
P('| pack | P | V1 | V2 | auto | warm5 | S2 | QF2 | C2 | R2 | R2 vs QF2 | R2 vs auto | R2 vs warm5 |')
P('|---|---|---|---|---|---|---|---|---|---|---|---|---|')
for n in ORIG + HELD:
    for p in PS:
        c = (n, p)
        P(f"| {n} | {p} | {B['V1'][c]:,} | {B['V2'][c]:,} | {B['auto'][c]:,} | {B['warm5'][c]:,} | {B['S2'][c]:,} | {B['QF2'][c]:,} | {B['C2'][c]:,} | {B['R2'][c]:,} | "
          f"{100 * (B['R2'][c] / B['QF2'][c] - 1):+.2f}% | {100 * (B['R2'][c] / B['auto'][c] - 1):+.2f}% | {100 * (B['R2'][c] / B['warm5'][c] - 1):+.2f}% |")
P('')

T = defaultdict(dict)
for p in PS:
    for r in csv.reader(open(f'bake-p{p}.csv')):
        c = (r[0], p); name = r[2] if r[2] != 'v1' else 'V1'
        T[name][c] = float(r[4])
        assert int(r[3]) == B[name][c], ('bake bytes differ', r)
two = lambda a, b: {c: T[a][c] + (0 if c[1] == 1 else T[b][c]) for c in cases}
T['QF2'] = two('Qf1', 'Qfh0'); T['C2'] = two('Cc1', 'Cch0')
T['R2'] = two('Rc1', 'Rch0')
P('## Bake time (single core, every candidate encode; sum ms, ratio vs V1)')
P('| mode | P=1 | P=8 | P=16 |')
P('|---|---|---|---|')
for m in ('V1', 'Qf1', 'QF2', 'Cc1', 'C2', 'Rc1', 'R2'):
    cells = []
    for p in PS:
        cs = [c for c in cases if c[1] == p]
        s = sum(T[m][c] for c in cs); s1 = sum(T['V1'][c] for c in cs)
        cells.append(f'{s:,.0f} ({s / s1:.2f}x)')
    P(f'| {m} | ' + ' | '.join(cells) + ' |')
cs = [c for c in cases if c[1] != 1]
w = max(cs, key=lambda c: T['R2'][c] / T['QF2'][c])
P(f'\nWorst R2/QF2 bake ratio (P>1): {T["R2"][w] / T["QF2"][w]:.2f}x ({w[0]} P={w[1]})')
P('')

dn = ['V1', 'S2', 'QF2', 'C2', 'R2']
D = defaultdict(dict); M = defaultdict(dict)
for r in csv.reader(open('decode.csv')):
    D[dn[int(r[2])]][(r[0], int(r[1]))] = float(r[4])
for r in csv.reader(open('mem.csv')):
    M[dn[int(r[2])]][(r[0], int(r[1]))] = int(r[7])
P('## Decode latency (16 threads, median ms, sum over cases)')
P('| cohort | P | V1 | S2 | QF2 | C2 | R2 | R2/QF2 | R2/S2 | worst R2/QF2 |')
P('|---|---|---|---|---|---|---|---|---|---|')
for cohort, packs in (('no-wicked', NW), ('wicked', ['wicked']), ('held', HELD)):
    for p in PS:
        cs = [(n, p) for n in packs]
        s = {m: sum(D[m][c] for c in cs) for m in dn}
        w = max(cs, key=lambda c: D['R2'][c] / D['QF2'][c])
        P(f"| {cohort} | {p} | {s['V1']:.1f} | {s['S2']:.1f} | {s['QF2']:.1f} | {s['C2']:.1f} | {s['R2']:.1f} | {s['R2'] / s['QF2']:.3f} | {s['R2'] / s['S2']:.3f} | {w[0]} {D['R2'][w] / D['QF2'][w]:.3f} |")
P('')
P('## Peak heap during decode (sum over cases)')
P('| P | V1 | S2 | QF2 | R2 | R2/QF2 | worst R2/QF2 |')
P('|---|---|---|---|---|---|---|')
for p in PS:
    cs = [c for c in cases if c[1] == p]
    s = {m: sum(M[m][c] for c in cs) for m in dn}
    w = max(cs, key=lambda c: M['R2'][c] / max(1, M['QF2'][c]))
    P(f"| {p} | {s['V1']:,} | {s['S2']:,} | {s['QF2']:,} | {s['R2']:,} | {s['R2'] / s['QF2']:.3f} | {w[0]} {M['R2'][w] / max(1, M['QF2'][w]):.3f} |")
print('\n'.join(out))
