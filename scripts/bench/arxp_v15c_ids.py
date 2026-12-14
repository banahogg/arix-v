# V1.5c (docs/development/arxp-v15c.md): where copy and ID-restoration bits
# go, from arixv_arxp_v15b --idstats lines (smallest variant per case).
#   python3 arxp_v15c_ids.py IDSTATS.txt
import csv,sys
from collections import defaultdict
S={}
for line in open(sys.argv[1]):
    f=line.strip().split(','); d={}
    for kv in f[3:]:
        k,v=kv.split('='); d[k]=float(v)
    S[(f[0],int(f[1]),f[2])]=d
pick={}
for (n,p,v),d in S.items():
    c=(n,p)
    if c not in pick or d['bytes']<S[pick[c]]['bytes']: pick[c]=(n,p,v)
def agg(packs):
    A=defaultdict(float)
    for c,k in pick.items():
        if c[0] in packs:
            for kk,vv in S[k].items(): A[kk]+=vv
    return A
NW=['0ad','angle','lumos','quake3e','sascha_glsl','sascha_hlsl','sascha_slang','skia','xenia']
for name,packs in (('no-wicked',NW),('wicked',['wicked']),('0ad',['0ad']),('angle',['angle']),('held',['vk','bw','naga'])):
    A=agg(packs); tot=A['bytes']*8
    if not tot: continue
    print('==',name,'payload bits',int(tot), 'copies',int(A['copies']),'insts',int(A['insts']),'idwords',int(A['words']))
    cb=sum(A['cb_'+x] for x in ('start','rep','dist','pos','len'))
    print(' copy signalling %.2f%%'%(100*cb/tot), {x:round(100*A['cb_'+x]/tot,2) for x in ('start','rep','dist','pos','len')})
    idb=0
    for r in (1,2):
        b=sum(A[f'r{r}_b_{o}'] for o in ('map','delta','fresh','near','expl')); idb+=b
        n=sum(A[f'r{r}_n_{o}'] for o in ('map','delta','fresh','near','expl'))
        print(f' role{r}: ids {int(n)} bits {b:.0f} ({100*b/tot:.2f}%) bits/id {b/max(n,1):.2f}')
        print('   outcomes (n, bits):',{o:(int(A[f'r{r}_n_{o}']), round(A[f'r{r}_b_{o}'])) for o in ('map','delta','fresh','near','expl')})
        print('   explicit would-hit:',{w:int(A[f'r{r}_w_{w}']) for w in ('fresh','nbm','nbp','rdelta','lastdef')},'small',int(A[f'r{r}_small']))
        print('   has',int(A[f'r{r}_has']),'agree',int(A[f'r{r}_agree']),'agree&hit',int(A[f'r{r}_agreehit']),'wasted delta bits',round(A[f'r{r}_wasted']))
    print(' ID restoration total %.2f%% of payload; copy+ID %.2f%%'%(100*idb/tot,100*(idb+cb)/tot))
