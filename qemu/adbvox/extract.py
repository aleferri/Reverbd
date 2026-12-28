#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Pull the kernel, NVRAM block and rootfs out of an ADB/OpenRG BCM63268
NAND dump, for the bcm63268 machine (adbvox.md).

    extract.py DUMP OUTDIR

Writes, in OUTDIR:
  vmlinux.bin    the kernel, gunzipped from the OpenRG image
  nand.bin       the dump's first NAND block (NVRAM at 0x580, for the
                 boot window at 0x18000000)
  mainfs.cramfs  the OpenRG root (Broadcom cramfs-LZMA; the guest's cramfs
                 driver reads it, host tools do not)
"""
import os
import re
import struct
import sys
import zlib

PEB = 0x20000
VID = 0x800
DATA = 0x1000


def ubi_volumes(img):
    vols = {}
    layout = []
    for off in range(0, len(img) - PEB + 1, PEB):
        if img[off:off + 4] != b'UBI#' or img[off + VID:off + VID + 4] != b'UBI!':
            continue
        vol_id = struct.unpack('>I', img[off + VID + 8:off + VID + 12])[0]
        lnum = struct.unpack('>I', img[off + VID + 12:off + VID + 16])[0]
        data = img[off + DATA:off + PEB]
        vols.setdefault(vol_id, {})[lnum] = data
        if vol_id == 0x7fffefff:
            layout.append((lnum, data))
    return vols, layout


def vol_id_of(layout, want):
    _, data = sorted(layout)[0]
    for i in range(128):
        o = i * 172
        reserved = struct.unpack('>I', data[o:o + 4])[0]
        nlen = struct.unpack('>H', data[o + 14:o + 16])[0]
        name = data[o + 16:o + 16 + nlen]
        if 0 < nlen <= 128 and reserved < 1 << 20 and name == want:
            return i
    raise SystemExit('volume %r not found' % want)


def read_vol(vols, vol_id):
    d = vols[vol_id]
    return b''.join(d[l] for l in sorted(d))


def main():
    dump, outdir = sys.argv[1], sys.argv[2]
    os.makedirs(outdir, exist_ok=True)
    img = open(dump, 'rb').read()

    open(os.path.join(outdir, 'nand.bin'), 'wb').write(img[:PEB])

    ubi = img.find(b'UBI#')
    vols, layout = ubi_volumes(img[ubi:])
    openrg = read_vol(vols, vol_id_of(layout, b'OpenRG'))

    for m in re.finditer(b'\x1f\x8b\x08', openrg):
        try:
            out = zlib.decompressobj(16 + zlib.MAX_WBITS).decompress(openrg[m.start():])
        except zlib.error:
            continue
        if b'Linux version' in out:
            open(os.path.join(outdir, 'vmlinux.bin'), 'wb').write(out)
            break
    else:
        raise SystemExit('kernel gzip not found')

    c = openrg.find(b'\x45\x3d\xcd\x28')
    if c < 0:
        raise SystemExit('cramfs not found')
    size = struct.unpack('<I', openrg[c + 4:c + 8])[0]
    open(os.path.join(outdir, 'mainfs.cramfs'), 'wb').write(openrg[c:c + size])


if __name__ == '__main__':
    main()
