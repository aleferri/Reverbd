#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Wrap a raw BCM63268 kernel (extract.py's vmlinux.bin) as an ELF the
bcm63268 machine's load_elf() takes: one PT_LOAD at the kseg0 link address,
entry there too. The leading NOPs run into the real entry.

    mkelf.py vmlinux.bin vmlinux.elf [LOAD]

LOAD defaults to 0x80010000 (the j/absolute refs in the image place it
there).
"""
import struct
import sys

DATAOFF = 0x1000


def main():
    inp, out = sys.argv[1], sys.argv[2]
    load = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x80010000
    bin = open(inp, 'rb').read()
    e = bytearray(b'\x7fELF' + bytes([1, 2, 1, 0]) + b'\x00' * 8)
    e += struct.pack('>HHIIIIIHHHHHH', 2, 8, 1, load, 0x34, 0, 0x50001001,
                     0x34, 0x20, 1, 0x28, 0, 0)
    e += struct.pack('>IIIIIIII', 1, DATAOFF, load, load, len(bin), len(bin),
                     7, 0x1000)
    e += b'\x00' * (DATAOFF - len(e))
    e += bin
    open(out, 'wb').write(e)


if __name__ == '__main__':
    main()
