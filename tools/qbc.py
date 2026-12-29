"""qbc.py SOURCE.qs HEADER.h: compile the port's own scripts into the game's token format.

The language is that of the game, as tools/qb.py prints it: names, %parameter, 'text', numbers,
(1,2) pairs, (1,2,3) vectors, { } structures, [ ] arrays, <...> for all parameters. ; starts a comment."""
import re, struct, sys, zlib

OP = {'{': 3, '}': 4, '[': 5, ']': 6, '=': 7, '.': 8, ',': 9, '-': 10, '+': 11, '/': 12, '*': 13, '(': 14, ')': 15,
      '<': 18, '<=': 19, '>': 20, '>=': 21, 'begin': 0x20, 'repeat': 0x21, 'break': 0x22, 'script': 0x23,
      'endscript': 0x24, 'if': 0x25, 'else': 0x26, 'elseif': 0x27, 'endif': 0x28, 'return': 0x29, '<...>': 0x2C,
      'or': 0x32, 'and': 0x33, 'not': 0x39, 'switch': 0x3C, 'endswitch': 0x3D, 'case': 0x3E, 'default': 0x3F, ':': 0x42}
WORD = re.compile(r"""\s*(?:(<\.\.\.>)|'([^']*)'|(\(-?[\d.]+(?:,-?[\d.]+){1,2}\))|(-?\d+\.\d+)|(-?\d+)|(%?[A-Za-z_]\w*)|([<>]=|[{}\[\]=.,+*/()<>:-]))""")
crc = lambda s: zlib.crc32(s.lower().encode()) ^ 0xFFFFFFFF


def compile_line(line):
    out, at = b'', 0
    line = line.rstrip()
    while at < len(line):
        m = WORD.match(line, at)
        if not m: sys.exit(f'qbc: cannot read: {line[at:]}')
        at = m.end()
        every, text, pair, real, whole, name, sign = m.groups()
        if every: out += b'\x2c'
        elif text is not None: out += b'\x1b' + struct.pack('<I', len(text) + 1) + text.encode('latin1') + b'\0'
        elif pair:
            v = [*map(float, pair[1:-1].split(','))]
            out += (b'\x1f' if len(v) == 2 else b'\x1e') + struct.pack(f'<{len(v)}f', *v)
        elif real: out += b'\x1a' + struct.pack('<f', float(real))
        elif whole: out += b'\x17' + struct.pack('<i', int(whole))
        elif sign: out += bytes([OP[sign]])
        elif name in OP: out += bytes([OP[name]])
        else: out += (b'\x2d' if name[0] == '%' else b'') + b'\x16' + struct.pack('<I', crc(name.lstrip('%')))
    return out


def main(source, header):
    code = b'\x01'
    for line in open(source):
        line = line.split(';')[0].strip()
        if line: code += compile_line(line) + b'\x01'
    code += b'\0'
    with open(header, 'w') as f:
        f.write('// SPDX-License-Identifier: GPL-2.0-or-later\n// Made by tools/qbc.py from switch/runtime/scripts/port.qs. Do not edit.\n'
                '#pragma once\n#include <cstdint>\n')
        f.write(f'inline constexpr uint8_t kPortScripts[{len(code)}] = {{\n')
        for i in range(0, len(code), 24): f.write('    ' + ','.join(map(str, code[i:i + 24])) + ',\n')
        f.write('};\n')


main(*sys.argv[1:3])
