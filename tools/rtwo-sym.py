#!/usr/bin/env python3
"""Symbolicate the low-28-bit addresses that patch 0086 draws on the rtwo screen.

usage: rtwo-sym.py KERNEL HEX...   (e.g. 7a1b2c4; 0x-prefixed full addresses work too)
Reads LC_SYMTAB of the Mach-O kernel (kernel.development.sweet) directly.
"""
import bisect
import struct
import sys


def symbols(path):
    d = open(path, 'rb').read()
    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from('<IiiIIIII', d, 0)
    assert magic == 0xfeedfacf, 'not a 64-bit Mach-O'
    off, syms = 32, []
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', d, off)
        if cmd == 0x2:  # LC_SYMTAB
            symoff, nsyms, stroff, _ = struct.unpack_from('<IIII', d, off + 8)
            for i in range(nsyms):
                strx, typ, sect, _, value = struct.unpack_from('<IBBHQ', d, symoff + 16 * i)
                if typ & 0xe0 or (typ & 0x0e) != 0x0e or not sect:
                    continue  # stabs, or not defined in a section
                name = d[stroff + strx:d.index(b'\0', stroff + strx)].decode()
                syms.append((value, name))
        off += size
    syms.sort()
    return syms


def lookup(syms, addrs, a):
    i = bisect.bisect_right(addrs, a) - 1
    return '?' if i < 0 else '%s+0x%x' % (syms[i][1], a - syms[i][0])


def full(text):
    v = int(text, 16)
    return v if v >> 32 else 0xfffffe0000000000 | v  # 0086 prints the low 28 bits


if __name__ == '__main__':
    syms = symbols(sys.argv[1])
    addrs = [s[0] for s in syms]
    assert addrs, 'no symbols'
    # self-check: a symbol's own address resolves to itself
    assert lookup(syms, addrs, syms[len(syms) // 2][0]).endswith('+0x0')
    for t in sys.argv[2:]:
        print('%-10s %s' % (t, lookup(syms, addrs, full(t))))
