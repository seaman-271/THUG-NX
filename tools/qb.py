"""qb.py extract FILE.prg DIR | qb.py dump FILE.qb...: unpack the game's archives, print its scripts."""
import sys,os,re,struct,zlib,glob
def lzss(d,n):
    r=bytearray(4096); p=4078; o=bytearray(); i=0
    r[:4078]=b' '*4078
    while len(o)<n and i<len(d):
        f=d[i]; i+=1
        for b in range(8):
            if len(o)>=n or i>=len(d): break
            if f>>b&1: c=d[i]; i+=1; o.append(c); r[p]=c; p=p+1&4095
            else:
                a=d[i]|(d[i+1]&0xF0)<<4; l=(d[i+1]&15)+3; i+=2
                for k in range(l): c=r[a+k&4095]; o.append(c); r[p]=c; p=p+1&4095
    return bytes(o[:n])
def entries(d):
    e='>' if d[4:6]==b'\xab\xcd' else '<'; n=struct.unpack(e+'I',d[8:12])[0]; i=12
    for _ in range(n):
        a,c,l,_,_h=struct.unpack(e+'2I2HI',d[i:i+16]); i+=16
        nm=d[i:i+l].split(b'\0')[0].decode(); i+=l
        s=c or a; b=d[i:i+s]; i+=s+3&~3
        yield nm,(lzss(b,a) if c else b)
crc=lambda s: zlib.crc32(s.lower().replace('/','\\').encode())^0xffffffff
def names(dirs):
    t={}
    for f in glob.glob('out/files/**/*.qb',recursive=True)+dirs:
        d=open(f,'rb').read()
        for m in re.finditer(rb'\x2b(....)([\x20-\x7e]{1,80})\0',d,re.S):
            t[struct.unpack('<I',m[1])[0]]=m[2].decode()
        for w in re.findall(rb'[A-Za-z_][A-Za-z0-9_]{1,60}',d): t.setdefault(crc(w.decode()),w.decode())
    b=open('out/sys/main.dol','rb').read()
    for w in re.findall(rb'[A-Za-z_][A-Za-z0-9_]{1,60}',b): t.setdefault(crc(w.decode()),w.decode())
    for w in 'L1 R1 L2 R2 Z X Square Circle Triangle Up Down Left Right Press Release Tap Hold Trigger Scr Params isngc isps2 isxbox UpLeft UpRight DownLeft DownRight PressTwoAnyOrder TripleInOrder AirTricks InOrder Black White'.split(): t.setdefault(crc(w),w)
    return t
OP={1:'\n',3:'{',4:'}',5:'[',6:']',7:'=',8:'.',9:',',10:'-',11:'+',12:'/',13:'*',14:'(',15:')',18:'<',19:'<=',20:'>',21:'>=',0x20:'begin',0x21:'repeat',0x22:'break',0x23:'script',0x24:'endscript',0x25:'if',0x26:'else',0x27:'elseif',0x28:'endif',0x29:'return',0x2c:'<...>',0x2d:'%',0x32:'or',0x33:'and',0x34:'xor',0x39:'not',0x3c:'switch',0x3d:'endswitch',0x3e:'case',0x3f:'default',0x42:':'}
def dump(d,t):
    i=0; o=[]
    while i<len(d):
        k=d[i]; i+=1
        if k==0: break
        if k==2: i+=4; o.append('\n')
        elif k==0x16: v=struct.unpack('<I',d[i:i+4])[0]; i+=4; o.append(t.get(v,'#%08x'%v))
        elif k==0x17: o.append(str(struct.unpack('<i',d[i:i+4])[0])); i+=4
        elif k==0x18: o.append('0x%x'%struct.unpack('<I',d[i:i+4])[0]); i+=4
        elif k==0x1a: o.append('%g'%struct.unpack('<f',d[i:i+4])[0]); i+=4
        elif k in(0x1b,0x1c): l=struct.unpack('<I',d[i:i+4])[0]; i+=4; o.append(repr(d[i:i+l-1].decode('latin1'))); i+=l
        elif k==0x1e: o.append('(%g,%g,%g)'%struct.unpack('<3f',d[i:i+12])); i+=12
        elif k==0x1f: o.append('(%g,%g)'%struct.unpack('<2f',d[i:i+8])); i+=8
        elif k==0x2b: i=d.index(0,i+4)+1
        elif k==0x2e: o.append('jump'); i+=4
        elif k in(0x2f,0x37,0x40,0x41): n=struct.unpack('<I',d[i:i+4])[0]; i+=4+ (6*n if k!=0x2f or 1 else 0); o.append('random'+str(n))
        else: o.append(OP.get(k,'?%02x'%k))
    return re.sub(r'\n\s*\n+','\n',' '.join(o))
if __name__=='__main__':
    if sys.argv[1]=='extract':
        for nm,b in entries(open(sys.argv[2],'rb').read()):
            p=os.path.join(sys.argv[3],os.path.basename(nm.replace('\\','/'))); open(p,'wb').write(b)
    else:
        t=names(sys.argv[2:])
        for f in sys.argv[2:]: open(f+'.txt','w').write(dump(open(f,'rb').read(),t))
