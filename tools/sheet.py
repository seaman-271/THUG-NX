"""sheet.py OUT.png COLS IMG... : contact sheet via ffmpeg-free pure Python (PPM in, PNG out), half size."""
import sys,zlib,struct
def ppm(p):
    b=open(p,'rb').read(); parts=b.split(None,4)[:4]; w,h=int(parts[1]),int(parts[2]); return w,h,b[-w*h*3:]
out,cols=sys.argv[1],int(sys.argv[2]); im=[ppm(p) for p in sys.argv[3:]]
W=max(i[0] for i in im)//2; H=max(i[1] for i in im)//2; rows=(len(im)+cols-1)//cols
buf=bytearray(W*cols*H*rows*3)
for n,(w,h,d) in enumerate(im):
    x0=n%cols*W; y0=n//cols*H
    for y in range(h//2):
        r=d[y*2*w*3:(y*2+1)*w*3]; q=bytearray(w//2*3)
        for c in range(3): q[c::3]=r[c::6][:w//2]
        o=((y0+y)*W*cols+x0)*3; buf[o:o+len(q)]=q
raw=b''.join(b'\0'+bytes(buf[y*W*cols*3:(y+1)*W*cols*3]) for y in range(H*rows))
ch=lambda t,d: struct.pack('>I',len(d))+t+d+struct.pack('>I',zlib.crc32(t+d))
open(out,'wb').write(b'\x89PNG\r\n\x1a\n'+ch(b'IHDR',struct.pack('>IIBBBBB',W*cols,H*rows,8,2,0,0,0))+ch(b'IDAT',zlib.compress(raw,6))+ch(b'IEND',b''))
