#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""OUT/uImage.NAME: trx.py's Image with an initramfs on its command line
and an nvram in ram_nvram_buf, as a uImage QEMU loads at 0x8000.

    kernel.py OUT NAME RAM_NVRAM_BUF BCMUTILS NVRAM [key=value ...]

RAM_NVRAM_BUF is the symbol's address in /proc/kallsyms, BCMUTILS the GPL
tree's shared/bcmutils.c (its crc8_table), NVRAM and the key=value pairs
what ../northstar/nvram-image.py takes.
"""

import os
import struct
import subprocess
import sys
import tempfile
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
TEXT = 0xC0008000
LOAD = 0x8000
CMDLINE_START = b"root=/dev/mtdblock"
INITRD = 0x02000000, 0x00800000
CMDLINE = b"initrd=%#010x,%#010x console=ttyS0,115200 rdinit=/init" % INITRD
IH_MAGIC, IH_OS_LINUX, IH_ARCH_ARM, IH_TYPE_KERNEL = 0x27051956, 5, 2, 2


def uimage(image):
    header = struct.pack(">IIIIIIIBBBB32s", IH_MAGIC, 0, int(time.time()), len(image),
                         LOAD, LOAD, zlib.crc32(image), IH_OS_LINUX, IH_ARCH_ARM,
                         IH_TYPE_KERNEL, 0, b"asuswrt")
    return header[:4] + struct.pack(">I", zlib.crc32(header)) + header[8:] + image


def main():
    out, name, nvram_buf, bcmutils, nvram, *pairs = sys.argv[1:]
    image = bytearray(open(os.path.join(out, "Image"), "rb").read())
    at = image.find(CMDLINE_START)
    if at < 0:
        raise SystemExit("no command line to replace")
    end = image.index(b"\0", at)
    if len(CMDLINE) > end - at:
        raise SystemExit("the command line has no room for the initramfs")
    image[at:end] = CMDLINE.ljust(end - at, b"\0")
    with tempfile.TemporaryDirectory() as tmp:
        system_map, patched, nvramed = (os.path.join(tmp, f) for f in ("System.map", "Image", "Image.nv"))
        open(system_map, "w").write(f"{TEXT:08x} T _text\n{int(nvram_buf, 16):08x} T ram_nvram_buf\n")
        open(patched, "wb").write(image)
        subprocess.run([sys.executable, os.path.join(HERE, "..", "northstar", "nvram-image.py"),
                        patched, system_map, bcmutils, nvram, nvramed, *pairs], check=True)
        image = open(nvramed, "rb").read()
    path = os.path.join(out, f"uImage.{name}")
    open(path, "wb").write(uimage(image))
    print(path)


main()
