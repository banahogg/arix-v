# V1.5b report (docs/development/arxp-v15b.md): bytes, bake time, decode
# latency and memory. Run in build/v15b; reads ../v15a for the V1, FAST, V2
# and warm-root (warm5) reference bytes and decode times.
import csv, statistics as st
from collections import defaultdict
ORIG = ['0ad', 'angle', 'lumos', 'quake3e', 'sascha_glsl', 'sascha_hlsl',
        'sascha_slang', 'skia', 'wicked', 'xenia']
HELD = ['vk', 'bw', 'naga']
PS = (1, 8, 16)
B = defaultdict(dict)
pick = {}
for r in csv.reader(open('final.csv')):
    c = (r[0], int(r[1]))
    if r[2].startswith('QS2='):
        pick[c] = r[2][4:]
        continue
    B[r[2]][c] = int(r[3])
pickf = {}
for r in csv.reader(open('final-f.csv')):
    c = (r[0], int(r[1]))
    if r[2].startswith('QF2='):
        pickf[c] = r[2][4:]
        continue
    B[r[2]][c] = int(r[3])
for r in csv.reader(open('../v15a/final.csv')):
    if r[2] == 'v1':
        B['v1'][(r[0], int(r[1]))] = int(r[3])
names15a = ['V1', 'FAST', 'V2', 'warm5', 'S3', 'C1']
D15a = defaultdict(dict)
for r in csv.reader(open('../v15a/decode.csv')):
    c = (r[0], int(r[1])); m = names15a[int(r[2])]
    D15a[m][c] = float(r[4])
    if m in ('FAST', 'V2', 'warm5'):
        B[m][c] = int(r[3])
cases = list(B['C1'])
B['S2'] = {c: min(B['C1'][c], B['C1h0'][c]) for c in cases}
B['auto'] = {c: min(B['V2'][c], B['v1'][c]) for c in cases}
B['auto+S2'] = {c: min(B['V2'][c], B['S2'][c]) for c in cases}
# QS2 by warmed bytes: min over the Q encodes of both plans.
B['QS2'] = {c: min(B['Q1'][c], B['Qh0'][c]) for c in cases}
# QS2fix: the plan S2 chose by v1 bytes, then Q (one Q encode).
B['QS2fix'] = {c: B['Q1'][c] if B['C1'][c] <= B['C1h0'][c] else B['Qh0'][c]
               for c in cases}
B['auto+QS2'] = {c: min(B['V2'][c], B['QS2'][c]) for c in cases}
# QF2: first stage-1 snapshot only (sel=3), both plans, smaller kept.
B['QF2'] = {c: min(B['Qf1'][c], B['Qfh0'][c]) for c in cases}
B['auto+QF2'] = {c: min(B['V2'][c], B['QF2'][c]) for c in cases}
for c in cases:
    assert B['E1'][c] == B['C1'][c] + 1, ('E1 must be C1 + 1 byte', c)

T = defaultdict(dict)
for p in PS:
    for r in csv.reader(open(f'bake-p{p}.csv')):
        c = (r[0], p); T[r[2]][c] = float(r[4])
        ref = 'C1' if r[2] in ('Qb', 'Qx') else r[2]
        if r[2] in B:
            assert int(r[3]) == B[r[2]][c], ('bake bytes differ', r)
nostage1 = lambda c: c[1] == 1
T['S2'] = {c: T['C1'][c] + (0 if nostage1(c) else T['C1h0'][c]) for c in cases}
T['QS2'] = {c: T['Q1'][c] + (0 if nostage1(c) else T['Qh0'][c]) for c in cases}
T['QF2'] = {c: T['Qf'][c] + (0 if nostage1(c) else T['Qfh0'][c]) for c in cases}
T['QS2fix'] = {c: T['S2'][c] + (T['Q1'][c] if B['C1'][c] <= B['C1h0'][c]
                                else T['Qh0'][c]) for c in cases}

names = ['V1', 'S2', 'E1', 'Q', 'QF']
D = defaultdict(dict); M = defaultdict(dict)
for r in csv.reader(open('decode.csv')):
    D[names[int(r[2])]][(r[0], int(r[1]))] = float(r[4])
for r in csv.reader(open('mem.csv')):
    M[names[int(r[2])]][(r[0], int(r[1]))] = int(r[7])

out = []
def P(*a): out.append(' '.join(str(x) for x in a))
def pooled(m, packs, ps=PS, ref='v1'):
    cs = [(n, p) for n in packs for p in ps]
    a = sum(B[m][c] for c in cs); b = sum(B[ref][c] for c in cs)
    return a, 100 * (a / b - 1)

modes = ['v1', 'FAST', 'V2', 'auto', 'warm5', 'C1', 'S2', 'auto+S2',
         'Q1', 'QS2fix', 'QF2', 'QS2', 'auto+QF2', 'auto+QS2']
for cohort, packs in (('original without wicked', [n for n in ORIG if n != 'wicked']),
                      ('original (all ten)', ORIG),
                      ('held-out vk/bw/naga', HELD),
                      ('all 13 packs', ORIG + HELD)):
    P(f'## {cohort}: pooled bytes (vs V1 %)')
    P('| mode | P=1 | P=8 | P=16 | all | vs S2 | vs auto |')
    P('|---|---|---|---|---|---|---|')
    for m in modes:
        cells = []
        for ps in ((1,), (8,), (16,), PS):
            b, pc = pooled(m, packs, ps); cells.append(f'{b:,} ({pc:+.2f}%)')
        _, vs2 = pooled(m, packs, PS, 'S2'); _, va = pooled(m, packs, PS, 'auto')
        P(f'| {m} | ' + ' | '.join(cells) + f' | {vs2:+.2f}% | {va:+.2f}% |')
    P('')
    P('| mode vs S2 | median | worst | best | cases worse than S2 |')
    P('|---|---|---|---|---|')
    for m in ['Q1', 'QS2fix', 'QF2', 'QS2']:
        cs = [(n, p) for n in packs for p in PS]
        r = [100 * (B[m][c] / B['S2'][c] - 1) for c in cs]
        P(f'| {m} | {st.median(r):+.2f}% | {max(r):+.2f}% | {min(r):+.2f}% | {sum(x > 0 for x in r)} |')
    P('')

P('## Remaining gap (pooled, original without wicked / held-out)')
P('| comparison | no-wicked | held-out | all 13 |')
P('|---|---|---|---|')
for a, b in (('QF2', 'S2'), ('QF2', 'auto'), ('QF2', 'warm5'), ('QS2', 'S2'), ('QS2', 'V2'), ('QS2', 'auto'), ('QS2', 'warm5'),
             ('auto+QS2', 'auto'), ('auto+QS2', 'warm5'), ('S2', 'warm5')):
    nw = pooled(a, [n for n in ORIG if n != 'wicked'], PS, b)[1]
    h = pooled(a, HELD, PS, b)[1]
    al = pooled(a, ORIG + HELD, PS, b)[1]
    P(f'| {a} vs {b} | {nw:+.2f}% | {h:+.2f}% | {al:+.2f}% |')
P('')
choice = defaultdict(int)
for c in cases:
    choice[('V2' if B['V2'][c] < B['QS2'][c] else 'QS2', c[0] in HELD)] += 1
P('auto+QS2 picks:', dict(choice))
P('')

P('## Per case bytes')
P('| pack | P | V1 | V2 | auto | warm5 | S2 | QF2 | QS2 | QS2 pick | QF2 vs S2 | QS2 vs S2 | QS2 vs auto | QS2 vs warm5 |')
P('|---|---|---|---|---|---|---|---|---|---|---|---|---|---|')
for n in ORIG + HELD:
    for p in PS:
        c = (n, p)
        P(f"| {n} | {p} | {B['v1'][c]:,} | {B['V2'][c]:,} | {B['auto'][c]:,} | {B['warm5'][c]:,} | {B['S2'][c]:,} | {B['QF2'][c]:,} | {B['QS2'][c]:,} | {pick.get(c, '')} | "
          f"{100 * (B['QF2'][c] / B['S2'][c] - 1):+.2f}% | {100 * (B['QS2'][c] / B['S2'][c] - 1):+.2f}% | {100 * (B['QS2'][c] / B['auto'][c] - 1):+.2f}% | {100 * (B['QS2'][c] / B['warm5'][c] - 1):+.2f}% |")
P('')

P('## Bake time (single core, ms; ratio vs V1)')
P('| mode | P=1 | P=8 | P=16 |')
P('|---|---|---|---|')
for m in ['v1', 'C1', 'S2', 'Qb', 'Qx', 'Qf', 'Q1', 'QF2', 'QS2fix', 'QS2']:
    cells = []
    for p in PS:
        cs = [c for c in cases if c[1] == p]
        s = sum(T[m][c] for c in cs); s1 = sum(T['v1'][c] for c in cs)
        cells.append(f'{s:,.0f} ({s / s1:.2f}x)')
    P(f'| {m} | ' + ' | '.join(cells) + ' |')
P('')
P('| mode | worst per-case ratio vs S2 (P=8/16) | case |')
P('|---|---|---|')
for m in ['Q1', 'QF2', 'QS2']:
    cs = [c for c in cases if c[1] != 1]
    w = max(cs, key=lambda c: T[m][c] / T['S2'][c])
    P(f'| {m} | {T[m][w] / T["S2"][w]:.2f}x | {w[0]} P={w[1]} |')
P('')

P('## Decode latency (16 threads, median ms; this session)')
P('| cohort | P | V1 | S2 | E1 (ARXQ, v1 coding) | QS2 | QF2 | QS2/S2 | QF2/S2 | QS2/E1 | worst QS2/S2 case |')
P('|---|---|---|---|---|---|---|---|---|---|---|')
for cohort, packs in (('orig', ORIG), ('held', HELD)):
    for p in PS:
        cs = [(n, p) for n in packs]
        s = {m: sum(D[m][c] for c in cs) for m in names}
        w = max(cs, key=lambda c: D['Q'][c] / D['S2'][c])
        P(f"| {cohort} | {p} | {s['V1']:.1f} | {s['S2']:.1f} | {s['E1']:.1f} | {s['Q']:.1f} | {s['QF']:.1f} | {s['Q'] / s['S2']:.3f} | {s['QF'] / s['S2']:.3f} | {s['Q'] / s['E1']:.3f} | {w[0]} {D['Q'][w] / D['S2'][w]:.3f} |")
P('')
P('Reference from the V1.5a session (sum median ms, all 13 packs): ' +
  ', '.join(f"{m} {sum(D15a[m].values()):.1f}" for m in ('V1', 'FAST', 'V2', 'warm5')))
P('')
P('## Peak heap during decode (bytes, max over runs; sum over cases)')
P('| P | V1 | S2 | E1 | QS2 | QF2 | QS2/S2 | QF2/S2 | worst QS2/S2 |')
P('|---|---|---|---|---|---|---|---|---|')
for p in PS:
    cs = [c for c in cases if c[1] == p]
    s = {m: sum(M[m][c] for c in cs) for m in names}
    w = max(cs, key=lambda c: M['Q'][c] / max(1, M['S2'][c]))
    P(f"| {p} | {s['V1']:,} | {s['S2']:,} | {s['E1']:,} | {s['Q']:,} | {s['QF']:,} | {s['Q'] / s['S2']:.2f} | {s['QF'] / s['S2']:.2f} | {w[0]} {M['Q'][w] / max(1, M['S2'][w]):.2f} |")
print('\n'.join(out))
