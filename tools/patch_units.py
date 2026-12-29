#!/usr/bin/env python3
"""patch_units.py names DIR: in the recompiled units, give the functions that runtime/src/native.cpp
and thug.cpp replace the name f_<address>_exact. Can run twice."""
import glob, os, re, sys
d = sys.argv[2]
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
names = [a for f in ('native', 'thug') for a in re.findall(r'^(?:NATIVE|HOOK)\(([0-9a-f]{8}),', open(f'{root}/switch/runtime/src/{f}.cpp').read(), re.M)]
done = 0
for f in sorted(glob.glob(d + '/unit_*.cpp')):
    s = t = open(f).read()
    s = re.sub(r'^void f_([0-9a-f]{8})_exact\(', lambda m: m[0] if m[1] in names else f'void f_{m[1]}(', s, flags=re.M)  # no longer replaced
    for a in names:
        s, n = re.subn(rf'^void f_{a}\(Context& __restrict c\) {{', f'void f_{a}_exact(Context& __restrict c) {{', s, flags=re.M)
        done += n or s.count(f'\nvoid f_{a}_exact(')
    if s != t: open(f, 'w').write(s)
# Units patched by an older version: the flag "widescreen" (0x8005a5a0) is the game's own again.
for f in glob.glob(d + '/unit_*.cpp'):
    s = open(f).read(); t = s.replace('r[0] = (uint32_t)fepor_wide;', 'r[0] = ld32(m, (r[9] + 0xffffe474u));')
    if s != t: open(f, 'w').write(t)
# The film decoder's unit reaches the locked cache directly, see ppc.h.
for f in glob.glob(d + '/unit_*.cpp'):
    s = open(f).read()
    if re.search(r'^void f_801f477c(?:_exact)?\(', s, re.M) and '#define FEPOR_LC_UNIT' not in s: open(f, 'w').write('#define FEPOR_LC_UNIT\n' + s)
# The passes over all meshes of a scene follow a pointer to look at one flag of each: fetch the later ones in advance.
walk = re.compile(r'(    r\[9\] = ld32\(m, \(r\[28\] \+ 0x50u\)\);\n    r\[\d+\] = ld32\(m, \((r\[\d+\]) \+ r\[9\]\)\);\n)(?!    ahead)(?=    r\[0\] = \(uint32_t\)ld16\(m, \(r\[\d+\] \+ 0x4u\)\);)')
for f in glob.glob(d + '/unit_*.cpp'):
    s = open(f).read(); t = walk.sub(r'\1    ahead(m, (\2 + r[9] + 48u));\n', s)
    if s != t: open(f, 'w').write(t)
# Spine transfers, acid drops and leaving a ramp: the GameCube wants L1 and R1 at once, the PlayStation 2 L2 or R2.
pairs = 0
for f in glob.glob(d + '/unit_*.cpp'):
    s = open(f).read(); t = s
    for a in ('8019379c', '8019d0e0'):
        i = s.find(f'\nvoid f_{a}(')
        if i < 0: continue
        j = s.find('\n}\n', i)
        body, n = re.subn(r'r\[0\] = ld32\(m, \((r\[2[67]\]) \+ 0x(?:98|104)u\)\);', r'r[0] = ld32(m, (\1 + 0xbcu)) | ld32(m, (\1 + 0x128u));  // L2 or R2', s[i:j])
        s = s[:i] + body + s[j:]
        pairs += body.count('// L2 or R2')
    if s != t: open(f, 'w').write(s)
assert pairs == 10, pairs
print('native names', done, 'of', len(names))
sys.exit(done != len(names))
