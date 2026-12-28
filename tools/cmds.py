"""cmds.py REGEX: script commands of the game (name, function) in main.dol; crc NAME prints a script checksum."""
import re,struct,sys,zlib
exec(open('tools/dol.py').read().split('def text')[0])
crc=lambda s:zlib.crc32(s.lower().replace('/','\\').encode())^0xffffffff
def cstr(a):
    for s,o,n in secs:
        if s<=a<s+n:
            e=d.find(b'\0',o+a-s); return d[o+a-s:e]
def cmds():
    for s,o,n in secs:
        for k in range(0,n-8,4):
            a,b=struct.unpack('>II',d[o+k:o+k+8])
            if 0x80240000<=a<0x80420000 and 0x80003000<=b<0x80250000 and b%4==0:
                t=cstr(a)
                if t and re.fullmatch(rb'[A-Za-z_][A-Za-z0-9_]{3,60}',t): yield t.decode(),b
if __name__=='__main__':
    for t,b in cmds():
        if re.search(sys.argv[1],t,re.I): print(hex(b),t)
