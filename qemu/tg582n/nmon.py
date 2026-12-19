#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Patches the firmware's nmon.ko for the bcm6328 board.

    nmon.py IN OUT [SYMBOL=VALUE ...]

Each SYMBOL, a function of nmon.ko's .text, returns VALUE at once ("jr ra;
li v0,VALUE"). Without arguments the stubs are those of STUBS: the parts of
the gateway whose hardware the board does not have. A patched instruction
that a relocation also writes is refused.
"""
import struct
import sys

# The DSL line: BcmAdsl_attach loads the PHY's image into the DSL core,
# which the board does not have, and its failure is fatal to the stack.
STUBS = {
    'ni_dsl_init': 0,
}


def sections(d):
    shoff, = struct.unpack_from('>I', d, 32)
    shentsize, shnum, shstrndx = struct.unpack_from('>HHH', d, 46)
    sh = [struct.unpack_from('>10I', d, shoff + i * shentsize)
          for i in range(shnum)]
    names = sh[shstrndx][4]

    def name(s):
        return d[names + s[0]:d.index(b'\0', names + s[0])].decode()
    return [(name(s), s) for s in sh]


def main():
    src, dst = sys.argv[1:3]
    stubs = dict(STUBS)
    if len(sys.argv) > 3:
        stubs = {a.split('=')[0]: int(a.split('=')[1], 0)
                 for a in sys.argv[3:]}
    d = bytearray(open(src, 'rb').read())
    secs = sections(d)
    index = {n: i for i, (n, _) in enumerate(secs)}
    symtab = secs[index['.symtab']][1]
    strtab = secs[index['.strtab']][1][4]
    text = index['.text']
    syms = {}
    for off in range(symtab[4], symtab[4] + symtab[5], 16):
        name, value, size, info, other, shndx = struct.unpack_from(
            '>IIIBBH', d, off)
        if shndx == text and info & 0xf == 2:
            n = d[strtab + name:d.index(b'\0', strtab + name)].decode()
            syms[n] = value
    relocs = set()
    rel = secs[index['.rel.text']][1]
    for off in range(rel[4], rel[4] + rel[5], 8):
        relocs.add(struct.unpack_from('>I', d, off)[0])
    for sym, value in stubs.items():
        if sym not in syms:
            sys.exit('%s: no function %s' % (src, sym))
        at = syms[sym]
        if at in relocs or at + 4 in relocs:
            sys.exit('%s: a relocation writes the head of %s' % (src, sym))
        if not -0x8000 <= value < 0x8000:
            sys.exit('%s: %d does not fit li' % (sym, value))
        struct.pack_into('>II', d, secs[text][1][4] + at,
                         0x03e00008, 0x24020000 | (value & 0xffff))
    open(dst, 'wb').write(d)


if __name__ == '__main__':
    main()
