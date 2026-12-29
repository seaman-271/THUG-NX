#!/usr/bin/env python3
"""hot_order.py LOG ELF [LOG ELF ...] > switch/hot_functions.ld: from the 'pc <thread> <n>:' lines of console logs, the
order in which the linker puts the functions that were seen running, the busiest first and those of one thread together.
Each .elf must be the one of its log's build. All other functions stay where they were."""
import bisect, collections, re, subprocess, sys
NM = '/opt/devkitpro/devkitA64/bin/aarch64-none-elf-nm'
seen = collections.defaultdict(collections.Counter)
for log, elf in zip(sys.argv[1::2], sys.argv[2::2]):
    syms, start = [], 0
    for l in subprocess.run([NM, '-n', '-S', elf], capture_output=True, text=True).stdout.splitlines():
        p = l.split()
        if p[-1] == '_start': start = int(p[0], 16)
        if len(p) == 4 and p[2] in 'tTwW': syms.append((int(p[0], 16), int(p[1], 16), p[3]))
    at = [s[0] for s in syms]
    for l in open(log, errors='replace'):
        m = re.match(r'\[[\d:.]+\] (?:\w+: )?pc (.+?) \d+: (.*)', l)
        for off, n in re.findall(r'([0-9a-f]+)/(\d+)', m[2]) if m else ():
            a = start + int(off, 16); i = bisect.bisect(at, a) - 1
            if i >= 0 and a < syms[i][0] + syms[i][1]: seen[m[1]][re.sub(r'\.(cold|llvm|__part|part|constprop).*', '', syms[i][2])] += int(n)
done = set()
print('/* Made by tools/hot_order.py: the functions seen running on the console come first, side by side,\n   after the start of the program, which must be at 0. */\n.text :\n{\n  *(.crt0)')
for thread, names in sorted(seen.items(), key=lambda t: -len(t[1])):
    print(f'  /* {thread} */')
    for name, _ in names.most_common():
        if name in done or not re.fullmatch(r'\w+', name) or not name.startswith('_Z'): continue
        done.add(name); print(f'  *(.text.hot.{name} .text.{name})')
print('}')
