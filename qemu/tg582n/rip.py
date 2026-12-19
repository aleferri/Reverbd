#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The TG582n's RIP2, the 128 KiB of the flash at 0x20000 (mtdss).

    rip.py OUT [ID=VALUE ...]

nmon.ko's rip2_init() reads it whole: the version byte 2 in the last word,
then 18-byte items downwards from 22 bytes before the end, each the 16-bit
ID, the data's flash address, two attribute words and the data's length, all
big-endian. An item counts while attribute 1 has bit 29; with bit 31 its data
has no CRC after it. The data starts at the RIP's first byte.

VALUE is text, or hexadecimal bytes after "0x". The defaults are a DANT-T
(the board name the firmware's archive names) whose MAC addresses start at
02:00:00:63:28:00. There is no WLAN address (0x8d): b6w takes the one in
the board's SROM and reports one in the RIP as unexpected.
"""
import struct
import sys

SIZE = 0x20000
BASE = 0x20000
ITEM = 18

DEFAULTS = [
    (0x0002, '0x0000'),                     # chipset features: none
    (0x0004, 'TG582n-QEMU '),               # FIA, 12
    (0x0012, '0x' + '00' * 16),             # product code
    (0x0028, '0x0000'),                     # variant
    (0x002c, '0x000000000000'),
    (0x0032, '0x020000632800'),             # LAN MAC
    (0x0038, 'THOM'),                       # company
    (0x003c, '0x00000000'),                 # factory
    (0x0040, 'DANT-T\0\0'),                 # board name, 8
    (0x0048, '0x00000040'),                 # memory configuration
    (0x004c, '0x020000632801'),             # USB MAC
    (0x0083, '0x0000000000'),
    (0x0088, '0x0000000000'),
]


def value(text):
    if text.startswith('0x'):
        return bytes.fromhex(text[2:])
    return text.encode()


def main():
    out = sys.argv[1]
    items = dict(DEFAULTS)
    for arg in sys.argv[2:]:
        rid, val = arg.split('=', 1)
        items[int(rid, 0)] = val
    rip = bytearray(b'\xff' * SIZE)
    rip[SIZE - 4] = 2
    data = 0
    index = SIZE - 4 - ITEM
    for rid, text in sorted(items.items()):
        blob = value(text)
        if data + len(blob) > index:
            sys.exit('rip.py: the items do not fit')
        rip[data:data + len(blob)] = blob
        struct.pack_into('>HIIII', rip, index, rid, BASE + data,
                         0xffffffff, 0xffffffff, len(blob))
        data += len(blob)
        index -= ITEM
    open(out, 'wb').write(rip)


if __name__ == '__main__':
    main()
