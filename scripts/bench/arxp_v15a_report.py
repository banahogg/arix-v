# V1.5a report: bytes, bake time, decode latency and memory (see docs/development/arxp-v15a.md).
import csv, statistics as st
from collections import defaultdict
ORIG=['0ad','angle','lumos','quake3e','sascha_glsl','sascha_hlsl','sascha_slang','skia','wicked','xenia']
HELD=['vk','bw','naga']
PS=(1,8,16)
B=defaultdict(dict)   # B[mode][(pack,P)] = bytes
for r in csv.reader(open('final.csv')):
    B[r[2]][(r[0],int(r[1]))]=int(r[3])
B['S2']={c:min(B['C1'][c],B['C1h0'][c]) for c in B['C1']}
D=defaultdict(dict); M=defaultdict(dict)
names=['V1','FAST','V2','warm','S3','C1']
for r in csv.reader(open('decode.csv')):
    c=(r[0],int(r[1])); D[names[int(r[2])]][c]=float(r[4])
    if names[int(r[2])] in ('FAST','V2','warm'): B[names[int(r[2])]][c]=int(r[3])
for r in csv.reader(open('mem.csv')):
    M[names[int(r[2])]][(r[0],int(r[1]))]=int(r[7])
B['auto']={c:(B['V2'][c] if B['V2'][c]<=B['v1'][c] else B['v1'][c]) for c in B['v1']}
T=defaultdict(dict)
for p in PS:
    for r in csv.reader(open(f'bake-p{p}.csv')):
        c=(r[0],p); T[r[2]][c]=float(r[4])
        assert int(r[3])==B[r[2]][c], ('bake bytes differ',r)
# Search time: every attempted encode; at P=1 there is no stage 1, so C1h0 is not encoded.
T['S2']={c:T['C1'][c]+(0 if c[1]==1 else T['C1h0'][c]) for c in T['C1']}
T['S3']={c:T['v1'][c]+T['S2'][c] for c in T['C1']}
def pooled(mode,packs,ps=PS,ref='v1'):
    cs=[(n,p) for n in packs for p in ps]
    return sum(B[mode][c] for c in cs), 100*(sum(B[mode][c] for c in cs)/sum(B[ref][c] for c in cs)-1)
modes=['v1','FAST','V2','auto','warm','C1','C1h0','S2','S3']
out=[]
def P(*a): out.append(' '.join(str(x) for x in a))
for cohort,packs in (('original',ORIG),('original without wicked',[n for n in ORIG if n!='wicked']),('held-out vk/bw/naga',HELD)):
    P(f'## {cohort}: pooled bytes (vs V1 %)')
    P('| mode | P=1 | P=8 | P=16 | all |'); P('|---|---|---|---|---|')
    for m in modes:
        cells=[]
        for ps in ((1,),(8,),(16,),PS):
            b,pc=pooled(m,packs,ps); cells.append(f'{b:,} ({pc:+.2f}%)')
        P(f'| {m} | '+' | '.join(cells)+' |')
    P('')
    P('| mode | median per-case vs V1 | worst | best | cases worse than V1 | vs auto pooled | median vs auto | worst vs auto |'); P('|---|---|---|---|---|---|---|---|')
    for m in ['C1','C1h0','S2','S3']:
        cs=[(n,p) for n in packs for p in PS]
        r=[100*(B[m][c]/B['v1'][c]-1) for c in cs]; ra=[100*(B[m][c]/B['auto'][c]-1) for c in cs]
        _,pa=pooled(m,packs,PS,'auto')
        P(f'| {m} | {st.median(r):+.2f}% | {max(r):+.2f}% | {min(r):+.2f}% | {sum(x>0 for x in r)} | {pa:+.2f}% | {st.median(ra):+.2f}% | {max(ra):+.2f}% |')
    P('')
P('## Per case bytes')
P('| pack | P | V1 | FAST | V2 | auto | warm5 | C1 | C1h0 | S2 | S2 vs V1 | S2 vs auto |'); P('|---|---|---|---|---|---|---|---|---|---|---|---|')
for n in ORIG+HELD:
    for p in PS:
        c=(n,p)
        P(f'| {n} | {p} | '+' | '.join(f'{B[m][c]:,}' for m in ['v1','FAST','V2','auto','warm','C1','C1h0','S2'])+f' | {100*(B["S2"][c]/B["v1"][c]-1):+.2f}% | {100*(B["S2"][c]/B["auto"][c]-1):+.2f}% |')
P('')
P('## Bake time (single core, encode only, seconds; sums over packs)')
P('| cohort | P | V1 | C1 | C1h0 | S2 = C1+C1h0 | S3 = V1+S2 | C1/V1 | S2/V1 | S3/V1 |'); P('|---|---|---|---|---|---|---|---|---|---|')
for cohort,packs in (('original',ORIG),('held-out',HELD)):
    for p in PS:
        cs=[(n,p) for n in packs]
        s={m:sum(T[m][c] for c in cs)/1000 for m in ['v1','C1','C1h0','S2','S3']}
        P(f"| {cohort} | {p} | {s['v1']:.2f} | {s['C1']:.2f} | {s['C1h0'] if p>1 else 0:.2f} | {s['S2']:.2f} | {s['S3']:.2f} | {s['C1']/s['v1']:.2f} | {s['S2']/s['v1']:.2f} | {s['S3']/s['v1']:.2f} |")
P('')
P('## Decode latency (Ryzen cores 0-15, workers min(P,16), median of 13 runs, ms)')
P('| cohort | P | V1 | FAST | V2 | warm5 | S3 pick | C1 | S3/V1 sum | median S3/V1 per case | worst S3/V1 | peak KiB V1 / S3 |'); P('|---|---|---|---|---|---|---|---|---|---|---|---|')
for cohort,packs in (('original',ORIG),('held-out',HELD)):
    for p in PS:
        cs=[(n,p) for n in packs]
        s={m:sum(D[m][c] for c in cs) for m in names}
        r=[D['S3'][c]/D['V1'][c] for c in cs]
        mk=lambda m:max(M[m][c] for c in cs)//1024
        P(f"| {cohort} | {p} | {s['V1']:.1f} | {s['FAST']:.1f} | {s['V2']:.1f} | {s['warm']:.1f} | {s['S3']:.1f} | {s['C1']:.1f} | {s['S3']/s['V1']:.3f} | {st.median(r):.3f} | {max(r):.3f} | {mk('V1')} / {mk('S3')} |")
P('')
P('## Per case decode (ms, median) V1 / S3 pick')
P('| pack | P=1 | P=8 | P=16 |'); P('|---|---|---|---|')
for n in ORIG+HELD:
    P(f'| {n} | '+' | '.join(f"{D['V1'][(n,p)]:.2f} / {D['S3'][(n,p)]:.2f}" for p in PS)+' |')
P('')
picks=defaultdict(int)
for r in csv.reader(open('final.csv')):
    if r[2]=='S3': picks[r[12]]+=1
P('S3 picks:', dict(picks))
print('\n'.join(out))
# Auto with the new V1 candidate: min(V2, S2), V2 on ties (encoder-only; same decoders as today's auto).
B['auto+']={c:(B['V2'][c] if B['V2'][c]<=B['S2'][c] else B['S2'][c]) for c in B['v1']}
print('\n## auto+ = smaller of V2 and S2 (V2 on ties)')
print('| cohort | auto | auto+ | auto+ vs auto | V1-format packs chosen |'); print('|---|---|---|---|---|')
for cohort,packs in (('original',ORIG),('original without wicked',[n for n in ORIG if n!='wicked']),('held-out',HELD)):
    cs=[(n,p) for n in packs for p in PS]
    a=sum(B['auto'][c] for c in cs); b=sum(B['auto+'][c] for c in cs)
    v1a=sum(B['auto'][c]!=B['V2'][c] for c in cs); v1b=sum(B['auto+'][c]!=B['V2'][c] for c in cs)
    print(f'| {cohort} | {a:,} | {b:,} | {100*(b/a-1):+.2f}% | {v1a} -> {v1b} of {len(cs)} |')
