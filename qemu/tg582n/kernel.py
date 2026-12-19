#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The TG582n firmware's kernel, its vmlinux, from the bank (flash.py's BANK).

    kernel.py BANK VMLINUX

The kernel partition (0x70000 in the bank, 0xb0000 in the flash) holds a
header that names the image "LINU", then the kernel's ELF as an LZMA stream
(LZMA_alone: properties, dictionary, the size).
"""
import lzma
import sys

KERNEL = 0x70000


def main():
    bank, out = sys.argv[1:3]
    data = open(bank, 'rb').read()[6:]
    at = data.find(b'LINU', KERNEL, KERNEL + 0x100)
    if at < 0:
        sys.exit('%s: no LINU header at 0x%x' % (bank, KERNEL))
    for start in range(at + 4, at + 0x20):
        if data[start] != 0x5d:
            continue
        try:
            elf = lzma.LZMADecompressor(lzma.FORMAT_ALONE).decompress(
                data[start:start + 0xd0000])
        except lzma.LZMAError:
            continue
        if elf[:4] == b'\x7fELF':
            open(out, 'wb').write(elf)
            return
    sys.exit('%s: no LZMA kernel after the LINU header' % bank)


if __name__ == '__main__':
    main()
