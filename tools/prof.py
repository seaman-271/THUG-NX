"""prof.py LOG FROM TO: names the sampled functions in a game.log between two times (HH:MM:SS); needs build/sym.txt (nm -C -n of the test .elf)."""
import bisect,collections,re,sys
S=[(int(l.split(None,2)[0],16),l.split(None,2)[2].strip()) for l in open('build/sym.txt') if l.split()[1] in 'tTwW']
S=[x for x in S if not x[1].startswith('$')]; K=[a for a,_ in S]; T=collections.defaultdict(collections.Counter)
for l in open(sys.argv[1],errors='replace'):
    m=re.match(r'\[(\d\d:\d\d:\d\d).*?\] pc (.+?) \d+: (.*)',l)
    if m and sys.argv[2]<=m[1]<=sys.argv[3]:
        for p in m[3].split():
            a,n=p.split('/'); T[m[2]][S[bisect.bisect_right(K,int(a,16))-1][1]]+=int(n)
for t,c in T.items():
    s=sum(c.values()); print(f'== {t}: {s} samples')
    for n,k in c.most_common(int(sys.argv[4]) if len(sys.argv)>4 else 16): print(f'{100*k/s:5.1f}%  {n[:130]}')
