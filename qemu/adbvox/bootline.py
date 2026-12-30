#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Set fields of the CFE boot line in a NAND dump's NVRAM (adbvox.md).

    bootline.py DUMP OUT [KEY=VALUE ...]

The NVRAM is at 0x580 of the dump's first block, version 6, with the boot
line at +4 and the checksum at +1020 (d6220/nvram.py's layout). The
gateway's own line has `d=0 s=1`: boot delay 0 is CFE's prompt that waits
forever, and silent serial keeps both CFE and the kernel off the console.
`d=1 s=0` boots the image and leaves them on it.
"""

import re
import struct
import sys
import zlib

NVRAM = 0x580
NVRAM_LENGTH = 1024
BOOTLINE = 4
BOOTLINE_LENGTH = 256
CHECKSUM = 1020


def main():
    dump, out = sys.argv[1], sys.argv[2]
    img = bytearray(open(dump, "rb").read())
    nv = bytearray(img[NVRAM:NVRAM + NVRAM_LENGTH])
    line = nv[BOOTLINE:BOOTLINE + BOOTLINE_LENGTH].split(b"\0")[0].decode()

    for arg in sys.argv[3:]:
        key, value = arg.split("=", 1)
        line, n = re.subn(r"(?<![^ ])%s=[^ ]*" % re.escape(key),
                          "%s=%s" % (key, value), line)
        if n != 1:
            raise SystemExit("bootline.py: %s is not in the boot line" % key)
    print(line)

    nv[BOOTLINE:BOOTLINE + BOOTLINE_LENGTH] = line.encode().ljust(
        BOOTLINE_LENGTH, b"\0")
    struct.pack_into(">I", nv, CHECKSUM, 0)
    struct.pack_into(">I", nv, CHECKSUM, zlib.crc32(nv) ^ 0xFFFFFFFF)
    img[NVRAM:NVRAM + NVRAM_LENGTH] = nv
    open(out, "wb").write(img)


main()
