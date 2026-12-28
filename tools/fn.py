"""fn.py ADDR...: a generated function's C++, without the register bookkeeping."""
import re,sys,glob
for a in sys.argv[1:]:
    for f in sorted(glob.glob('out/generated/unit_*.cpp')):
        s=open(f).read(); i=max(s.find(f'void f_{a}(Context'),s.find(f'void f_{a}_exact(Context'))
        if i>=0:
            t=s[i:s.index('\n}\n',i)+2]; t=re.sub(r'\n +(\[\[maybe.*|out\(\);|in\(\);|uint32_t r\[32\];|CRF cr.*|uint32_t lr;|Xer xer;)','',t); print(t); break
