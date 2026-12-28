"""dol.py: main.dol for other scripts: secs, word(addr), text(). Use with exec."""
import struct,sys
d=open('out/sys/main.dol','rb').read(); secs=[]
for i in range(18):
    o,a,n=(struct.unpack('>I',d[b+4*i:b+4*i+4])[0] for b in (0,0x48,0x90))
    if n: secs.append((a,o,n))
def word(a):
    for s,o,n in secs:
        if s<=a<s+n: return struct.unpack('>I',d[o+a-s:o+a-s+4])[0]
def text():
    for i,(s,o,n) in enumerate(secs):
        if 0x80003000<=s<0x80250000:
            for k in range(0,n-3,4): yield s+k,struct.unpack('>I',d[o+k:o+k+4])[0]
