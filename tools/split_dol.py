#!/usr/bin/env python3
"""split_dol.py IN OUT: mark the hand-written paired-single routines as code.

THUG (GTDE52) links them into the first data section, behind the constructor
list. Only the section table changes: every byte keeps its guest address.
"""
import struct, sys

START = 0x8024C800
b = bytearray(open(sys.argv[1], "rb").read())
h = list(struct.unpack(">54I", b[:216]))
d = next(i for i in range(7, 18) if h[36 + i] and h[18 + i] <= START < h[18 + i] + h[36 + i])
t = next(i for i in range(7) if not h[36 + i])
off, addr, size = h[d], h[18 + d], h[36 + d]
cut = START - addr
h[t], h[18 + t], h[36 + t] = off + cut, START, size - cut
h[36 + d] = cut
b[:216] = struct.pack(">54I", *h)
open(sys.argv[2], "wb").write(b)
print(f"code {START:#x}-{addr + size:#x} moved from data section {d} to text section {t}")
