#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""An ASUSWRT Northstar firmware's TRX taken apart: OUT/Image, the kernel
LZMA decompresses to, and OUT/rootfs, its squashfs unpacked (unsquashfs).

    trx.py TRX OUT
"""

import lzma
import os
import struct
import subprocess
import sys

TRX_MAGIC = b"HDR0"
TRX_HEADER = 28


def main():
    trx, out = sys.argv[1:]
    data = open(trx, "rb").read()
    if data[:4] != TRX_MAGIC:
        raise SystemExit(f"{trx}: not a TRX")
    length = struct.unpack_from("<I", data, 4)[0]
    offsets = [o for o in struct.unpack_from("<III", data, 16) if o]
    ends = offsets[1:] + [length]
    kernel, rootfs = (data[a:b] for a, b in zip(offsets, ends))
    os.makedirs(out, exist_ok=True)
    image = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE).decompress(kernel)
    open(os.path.join(out, "Image"), "wb").write(image)
    squashfs = os.path.join(out, "rootfs.squashfs")
    open(squashfs, "wb").write(rootfs)
    subprocess.run(["unsquashfs", "-f", "-n", "-d", os.path.join(out, "rootfs"), squashfs],
                   check=True, stdout=subprocess.DEVNULL)
    os.remove(squashfs)
    print(f"{out}/Image {len(image)} bytes, {out}/rootfs")


main()
