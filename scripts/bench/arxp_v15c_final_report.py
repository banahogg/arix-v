# Final V1.5c experiments report (docs/development/arxp-v15c.md, "Final
# experiments"): snapshots and the string-history cap on R2 (2x2), clean
# bake timings, planner work counters, decode latency and memory. Run in
# build/v15d; reads ../v15b and ../v15a for the reference columns.
import csv, statistics as st
from collections import defaultdict
ORIG = ['0ad', 'angle', 'lumos', 'quake3e', 'sascha_glsl', 'sascha_hlsl',
        'sascha_slang', 'skia', 'wicked', 'xenia']
NW = [n for n in ORIG if n != 'wicked']
HELD = ['vk', 'bw', 'naga']
PS = (1, 8, 16)
POL = ['R2', 'N2', 'K2', 'KN2']
DESC = {'R2': 'R2: snapshots, uncapped', 'N2': 'N2: no snapshots, uncapped',
        'K2': 'K2: snapshots, 64 KiB cap', 'KN2': 'KN2: no snapshots, cap'}
B = defaultdict(dict)   # bytes
ROW = defaultdict(dict)  # the chosen variant's csv row, per policy
for pol in POL:
    for r in csv.reader(open(f'final-{pol}.csv')):
        c = (r[0], int(r[1]))
        if '=' in r[2]:
            ROW[pol][c] = r
            B[pol][c] = int(r[3])
        else:
            B[r[2]][c] = int(r[3])
cases = sorted(B['R2'])
# References (as in V1.5c's report).
for f in ('../v15b/final.csv', '../v15b/final-f.csv'):
    for r in csv.reader(open(f)):
        if '=' not in r[2]:
            B[r[2]][(r[0], int(r[1]))] = int(r[3])
for r in csv.reader(open('../v15a/final.csv')):
    if r[2] == 'v1':
        B['V1'][(r[0], int(r[1]))] = int(r[3])
names15a = ['V1', 'FAST', 'V2', 'warm5', 'S3', 'C1']
for r in csv.reader(open('../v15a/decode.csv')):
    m = names15a[int(r[2])]
    if m in ('V2', 'warm5'):
        B[m][(r[0], int(r[1]))] = int(r[3])
mn = lambda a, b: {c: min(B[a][c], B[b][c]) for c in cases}
B['S2'] = mn('C1', 'C1h0')
B['QF2'] = mn('Qf1', 'Qfh0')
B['auto'] = mn('V2', 'V1')

def pooled(m, packs, ps=PS, ref='R2'):
    cs = [(n, p) for n in packs for p in ps]
    a = sum(B[m][c] for c in cs); b = sum(B[ref][c] for c in cs)
    return a, b, 100 * (a / b - 1)

out = []
def P(*a): out.append(' '.join(str(x) for x in a))
pct = lambda x: f'{x:+.2f}%'
cohorts = (('original without Wicked (27 cases)', NW),
           ('original, all ten (30)', ORIG),
           ('held-out vk/bw/naga (9)', HELD),
           ('0ad (3)', ['0ad']), ('angle (3)', ['angle']),
           ('Wicked (3)', ['wicked']))

P('# Final V1.5c experiments (build/v15d)')
P('')
P('## 1-2. Snapshots x string-history cap: pooled bytes vs R2')
for cohort, packs in cohorts:
    P(f'### {cohort}')
    P('| policy | bytes | vs R2 | P=1 | P=8 | P=16 | median case | worst case | best case | cases worse than R2 |')
    P('|---|---|---|---|---|---|---|---|---|---|')
    for m in POL:
        a, _, d = pooled(m, packs)
        bp = [pct(pooled(m, packs, (p,))[2]) for p in PS]
        r = [100 * (B[m][(n, p)] / B['R2'][(n, p)] - 1) for n in packs for p in PS]
        P(f'| {DESC[m]} | {a:,} | {pct(d)} | ' + ' | '.join(bp) +
          f' | {pct(st.median(r))} | {pct(max(r))} | {pct(min(r))} | {sum(x > 1e-9 for x in r)} |')
    P('')

P('### What the stage-1 snapshot buys (N2 / R2 − 1, i.e. cost of dropping it), by P')
P('| cohort | P=1 | P=8 | P=16 | all P | worst case (largest gain) |')
P('|---|---|---|---|---|---|')
for cohort, packs in cohorts:
    cs = [(n, p) for n in packs for p in PS if p > 1]
    w = max(cs, key=lambda c: B['N2'][c] / B['R2'][c])
    P(f'| {cohort} | ' + ' | '.join(pct(pooled('N2', packs, (p,))[2]) for p in PS) +
      f" | {pct(pooled('N2', packs)[2])} | {w[0]} P={w[1]} {pct(100 * (B['N2'][w] / B['R2'][w] - 1))} |")
P('')
P('Snapshot signalling inside R2 (included in the bytes above): one header')
P('byte (families) plus one selector varint per coded stage-2 block.')
P('| P | coded stage-2 blocks (selector bytes), sum over 13 packs | warmed from the snapshot |')
P('|---|---|---|')
for p in PS:
    cs = [c for c in cases if c[1] == p]
    P(f"| {p} | {sum(int(ROW['R2'][c][8]) for c in cs)} | {sum(int(ROW['R2'][c][9]) for c in cs)} |")
P('')

# Snapshot space (decoder estimate of the published snapshot) and string stats.
S = defaultdict(dict)
for pol in POL:
    for l in open(f'stats-{pol}.txt'):
        f = l.strip().split(',')
        S[(pol, f[2])][(f[0], int(f[1]))] = {k: float(v) for k, v in
                                             (x.split('=') for x in f[3:])}
def chosen(pol, c):
    return S[(pol, ROW[pol][c][2].split('=')[1])][c]
P('## Snapshot space (decoder; EstimateModelBytes of the one published snapshot)')
P('| policy | P | max over packs | sum over packs | largest pack |')
P('|---|---|---|---|---|')
for pol in ('R2', 'K2'):
    for p in (8, 16):
        cs = [c for c in cases if c[1] == p]
        v = {c: chosen(pol, c)['snap'] for c in cs}
        w = max(cs, key=lambda c: v[c])
        P(f'| {pol} | {p} | {max(v.values()):,.0f} | {sum(v.values()):,.0f} | {w[0]} |')
P('')

P('## String-history transfers (chosen variant; decoder side unless noted)')
P('| policy | cohort | transfers | history bytes copied | pool bytes copied | history bytes moved (trims) | trims | pool strings dropped | max history carried | max pool carried | encoder bytes copied |')
P('|---|---|---|---|---|---|---|---|---|---|---|')
for pol in POL:
    for cohort, packs in (('no Wicked', NW), ('Wicked', ['wicked']), ('held-out', HELD)):
        cs = [(n, p) for n in packs for p in PS]
        g = lambda k: sum(chosen(pol, c)[k] for c in cs)
        mx = lambda k: max(chosen(pol, c)[k] for c in cs)
        P(f"| {pol} | {cohort} | {g('dec_transfers'):,.0f} | {g('dec_hist_copied'):,.0f} | {g('dec_pool_copied'):,.0f} | {g('dec_hist_moved'):,.0f} | {g('dec_trims'):,.0f} | {g('dec_pool_drops'):,.0f} | {mx('dec_max_hist'):,.0f} | {mx('dec_max_pool'):,.0f} | {g('enc_hist_copied') + g('enc_pool_copied'):,.0f} |")
P('')
P('Cases where the cap trims (K2), and their bytes vs R2:')
P('| pack | P | trims | uncapped max history | K2 vs R2 | KN2 vs N2 |')
P('|---|---|---|---|---|---|')
for c in cases:
    k = chosen('K2', c)
    if k['dec_trims'] or k['enc_trims']:
        P(f"| {c[0]} | {c[1]} | {k['dec_trims']:.0f} | {chosen('R2', c)['dec_max_hist']:,.0f} | {pct(100 * (B['K2'][c] / B['R2'][c] - 1))} | {pct(100 * (B['KN2'][c] / B['N2'][c] - 1))} |")
P('')

P('## References: pooled bytes, ratio − 1 with the named denominator')
P('| numerator | denominator | no Wicked | all ten | held-out | 0ad | angle | Wicked |')
P('|---|---|---|---|---|---|---|---|')
for a in ('R2', 'K2', 'KN2'):
    for b in ('QF2', 'S2', 'V1', 'V2', 'auto', 'warm5'):
        P(f'| {a} | {b} | ' + ' | '.join(pct(pooled(a, ps_, PS, b)[2]) for ps_ in
                                         (NW, ORIG, HELD, ['0ad'], ['angle'], ['wicked'])) + ' |')
P('')

# Bake.
T = defaultdict(lambda: defaultdict(list))
for r in csv.reader(open('bake.csv')):
    key = (r[1], r[2])  # binary, accounting
    c = (r[3], int(r[4])); name = r[5]
    T[key, name][c].append((float(r[7]), int(r[6])))
for (key, name), d in T.items():
    for c, v in d.items():
        sizes = {s for _, s in v}
        ref = B['V1' if name == 'v1' else {'S1': 'C1', 'Sh0': 'C1h0'}.get(name, name)][c]
        assert sizes == {ref}, ('bake bytes differ', key, name, c, sizes, ref)
Tm = {k: {c: min(t for t, _ in v) for c, v in d.items()} for k, d in T.items()}
pairs = {'V1': ('v1', None), 'S2': ('S1', 'Sh0'), 'QF2': ('Qf1', 'Qfh0'),
         'R2': ('Rc1', 'Rch0'), 'N2': ('Nc1', 'Nch0'), 'K2': ('Kc1', 'Kch0'),
         'KN2': ('KNc1', 'KNch0')}
def bake(pol, key, cs):
    a, b = pairs[pol]
    return sum(Tm[key, a][c] + (Tm[key, b][c] if b and c[1] != 1 else 0) for c in cs)
P('## Bake time (one core, every candidate encode; min of 2 interleaved passes; sum ms over 13 packs)')
P('ID accounting off (new binary). Ratio vs V1.')
P('| policy | P=1 | P=8 | P=16 |')
P('|---|---|---|---|')
for pol in pairs:
    cells = []
    for p in PS:
        cs = [c for c in cases if c[1] == p]
        s = bake(pol, ('new', 'off'), cs); v = bake('V1', ('new', 'off'), cs)
        cells.append(f'{s:,.0f} ({s / v:.2f}x)')
    P(f'| {pol} | ' + ' | '.join(cells) + ' |')
P('')
P('Matched on/off: accounting on / off (new binary), and 6f38573 / new (both accounting on: isolates the hoisted overlay clear). Sum over 13 packs.')
P('| policy | P | on/off | old/new | worst case on/off | worst case old/new |')
P('|---|---|---|---|---|---|')
for pol in ('V1', 'S2', 'QF2', 'R2'):
    for p in PS:
        cs = [c for c in cases if c[1] == p]
        on, off, old = (bake(pol, k, cs) for k in (('new', 'on'), ('new', 'off'), ('old', 'on')))
        r1 = {c: bake(pol, ('new', 'on'), [c]) / bake(pol, ('new', 'off'), [c]) for c in cs}
        r2 = {c: bake(pol, ('old', 'on'), [c]) / bake(pol, ('new', 'on'), [c]) for c in cs}
        w1 = max(cs, key=lambda c: r1[c]); w2 = max(cs, key=lambda c: r2[c])
        P(f'| {pol} | {p} | {on / off:.3f} | {old / on:.3f} | {w1[0]} {r1[w1]:.3f} | {w2[0]} {r2[w2]:.3f} |')
P('')
P('R2 vs QF2 bake by pack (accounting off, sum over P):')
P('| pack | QF2 ms | R2 ms | R2/QF2 |')
P('|---|---|---|---|')
for n in ORIG + HELD:
    cs = [(n, p) for p in PS]
    a = bake('QF2', ('new', 'off'), cs); b = bake('R2', ('new', 'off'), cs)
    P(f'| {n} | {a:,.0f} | {b:,.0f} | {b / a:.2f} |')
P('')

# Planner counters.
C = defaultdict(dict)
for l in open('counts.txt'):
    f = l.split()
    if len(f) < 4:
        continue
    C[f[2]][(f[0], int(f[1]))] = {k: int(v) for k, v in (x.split('=') for x in f[4:])}
P('## Planner work (C1 plan only; scratch counters; sums)')
P('Qf1 = QF2 knobs; Pl = + ID cost model (pids=1); L9 = + lit=900 only; Rc1 = both (R2).')
P('| cohort | variant | parse steps | literal steps | candidates evaluated | instructions compared in Evaluate | per literal step | vs Qf1 |')
P('|---|---|---|---|---|---|---|---|')
for cohort, packs in (('no Wicked', NW), ('Wicked', ['wicked'])):
    cs = [(n, p) for n in packs for p in PS]
    base = sum(C['Qf1'][c]['eval_insts'] for c in cs)
    for v in ('Qf1', 'Pl', 'L9', 'Rc1'):
        g = lambda k: sum(C[v][c][k] for c in cs)
        P(f"| {cohort} | {v} | {g('steps'):,} | {g('lit'):,} | {g('cands'):,} | {g('eval_insts'):,} | {g('eval_insts') / g('lit'):.1f} | {g('eval_insts') / base:.2f} |")
P('')

# Decode.
dn = ['R2', 'N2', 'K2', 'KN2', 'QF2']
for fname, title in (('decode16.csv', 'Decode latency, 16 threads (median of 13, ms; sum over cases)'),
                     ('decode1.csv', 'Decode latency, serial (median of 5, ms; sum over cases)')):
    D = defaultdict(dict)
    for r in csv.reader(open(fname)):
        D[dn[int(r[2])]][(r[0], int(r[1]))] = float(r[4])
    P(f'## {title}')
    P('| cohort | P | R2 | N2 | K2 | KN2 | QF2 | N2/R2 | K2/R2 | KN2/R2 | worst K2/R2 |')
    P('|---|---|---|---|---|---|---|---|---|---|---|')
    for cohort, packs in (('no Wicked', NW), ('Wicked', ['wicked']), ('held-out', HELD)):
        for p in PS:
            cs = [(n, p) for n in packs]
            s = {m: sum(D[m][c] for c in cs) for m in dn}
            w = max(cs, key=lambda c: D['K2'][c] / D['R2'][c])
            P(f"| {cohort} | {p} | {s['R2']:.1f} | {s['N2']:.1f} | {s['K2']:.1f} | {s['KN2']:.1f} | {s['QF2']:.1f} | {s['N2'] / s['R2']:.3f} | {s['K2'] / s['R2']:.3f} | {s['KN2'] / s['R2']:.3f} | {w[0]} {D['K2'][w] / D['R2'][w]:.3f} |")
    P('')
M = defaultdict(dict)
for r in csv.reader(open('mem.csv')):
    M[dn[int(r[2])]][(r[0], int(r[1]))] = int(r[7])
P('## Peak heap during decode (16 threads; bytes, sum over cases)')
P('| cohort | P | R2 | N2 | K2 | KN2 | N2/R2 | K2/R2 | KN2/R2 | largest case: R2 → K2 |')
P('|---|---|---|---|---|---|---|---|---|---|')
for cohort, packs in (('no Wicked', NW), ('Wicked', ['wicked']), ('held-out', HELD)):
    for p in PS:
        cs = [(n, p) for n in packs]
        s = {m: sum(M[m][c] for c in cs) for m in dn}
        w = max(cs, key=lambda c: M['R2'][c])
        P(f"| {cohort} | {p} | {s['R2']:,} | {s['N2']:,} | {s['K2']:,} | {s['KN2']:,} | {s['N2'] / s['R2']:.3f} | {s['K2'] / s['R2']:.3f} | {s['KN2'] / s['R2']:.3f} | {w[0]} {M['R2'][w]:,} → {M['K2'][w]:,} |")
P('')
print('\n'.join(out))
