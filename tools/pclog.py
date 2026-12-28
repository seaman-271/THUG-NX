#!/usr/bin/env python3
"""pclog.py LOG ELF [FROM TO] [-l]: names the places in the 'pc <thread> <n>:' lines of a console log.
FROM and TO are times (hh:mm:ss). -l: source lines instead of functions. The .elf must be the one of that build."""
import collections, os, re, subprocess, sys
a = [x for x in sys.argv[1:] if x != '-l']; lines = '-l' in sys.argv
log, elf = a[:2]; frm, to = (a[2:4] + ['', '99'])[:2] if len(a) > 2 else ('', '99')
T = '/opt/devkitpro/devkitA64/bin/aarch64-none-elf-'
start = -int(os.environ.get('BASE', '0'), 16) + next(int(l.split()[0], 16) for l in subprocess.run([T + 'nm', elf], capture_output=True, text=True).stdout.splitlines() if l.endswith(' _start'))
seen, hits, total = set(), collections.defaultdict(collections.Counter), collections.Counter()
for l in open(log, errors='replace'):
    m = re.match(r'\[([\d:.]+)\] (?:\w+: )?pc (.+?) (\d+): (.*)', l)
    if not m or not frm <= m[1] <= to: continue
    # A report is several lines with the same total
    if (m[2], m[1][:8]) not in seen: total[m[2]] += int(m[3])
    seen.add((m[2], m[1][:8]))
    for off, n in re.findall(r'([0-9a-f]+)/(\d+)', m[4]): hits[m[2]][int(off, 16)] += int(n)
for t, c in hits.items():
    at = sorted(c)
    out = subprocess.run([T + 'addr2line', '-f', '-C', '-e', elf] + [hex(start + x) for x in at], capture_output=True, text=True).stdout.splitlines()
    names = collections.Counter()
    for i, x in enumerate(at): names[(out[2 * i] + ' ' + out[2 * i + 1].split('/')[-1]) if lines else out[2 * i]] += c[x]
    print(f'== {t}: {total[t]} samples, {100 * sum(c.values()) / max(1, total[t]):.0f}% of them in the listed places')
    for n, k in names.most_common(30): print(f'{100 * k / total[t]:5.1f}%  {n[:150]}')
