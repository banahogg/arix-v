import sys,csv,statistics as st
from collections import defaultdict
rows=[r for f in sys.argv[1:] for r in csv.reader(open(f))]
B=defaultdict(dict); T=defaultdict(dict)
for r in rows:
    B[r[2]][(r[0],int(r[1]))]=int(r[3]); T[r[2]][(r[0],int(r[1]))]=float(r[4])
base=B['v1']; cases=sorted(base)
print(f"{'variant':12s} {'all%':>7s} {'noWk%':>7s} {'P1%':>6s} {'P8%':>6s} {'P16%':>6s} {'med%':>6s} {'worst%':>7s} {'best%':>7s} {'t/v1':>5s}")
for v in B:
    if set(B[v])!=set(cases): continue
    tot=lambda f: (sum(B[v][c] for c in cases if f(c))/sum(base[c] for c in cases if f(c))-1)*100
    rat=[(B[v][c]/base[c]-1)*100 for c in cases]
    tt=sum(T[v].values())/sum(T['v1'].values())
    print(f"{v:12s} {tot(lambda c:1):7.2f} {tot(lambda c:c[0]!='wicked'):7.2f} {tot(lambda c:c[1]==1):6.2f} {tot(lambda c:c[1]==8):6.2f} {tot(lambda c:c[1]==16):6.2f} {st.median(rat):6.2f} {max(rat):7.2f} {min(rat):7.2f} {tt:5.2f}")
