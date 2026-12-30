#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Pull the kernel, NVRAM block and rootfs out of an ADB/OpenRG BCM63268
NAND dump, for the bcm63268 machine (adbvox.md).

    extract.py DUMP OUTDIR [IMAGE]

The OpenRG volume holds one image per slot, a gzipped kernel and the root
after it. IMAGE picks one, the last by default, which is the one the
gateway booted in the dump this was written against.

Writes, in OUTDIR:
  vmlinux.bin    the image's kernel, gunzipped (its entry is not the link
                 address: mkelf.py takes it)
  nand.bin       the dump's first NAND block (NVRAM at 0x580, for the
                 boot window at 0x18000000)
  mainfs.cramfs  the OpenRG root (Broadcom cramfs-LZMA; the guest's cramfs
                 driver reads it, host tools do not)

and prints the root's offset and size inside the volume, which is what
RGLoader passes the kernel and what run.sh wants.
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


CRAMFS = b'\x45\x3d\xcd\x28'


def roots_of(vol):
    """(offset, size) of each image's root in the volume, in order."""
    out = []
    for m in re.finditer(re.escape(CRAMFS), vol):
        size = struct.unpack('<I', vol[m.start() + 4:m.start() + 8])[0]
        out.append((m.start(), size))
    return out


def kernel_before(vol, end):
    """The image's kernel is the last gzip before its root."""
    for m in reversed([m for m in re.finditer(b'\x1f\x8b\x08', vol)
                       if m.start() < end]):
        try:
            out = zlib.decompressobj(16 + zlib.MAX_WBITS).decompress(
                vol[m.start():])
        except zlib.error:
            continue
        if b'Linux version' in out:
            return m.start(), out
    raise SystemExit('kernel gzip not found')


def main():
    dump, outdir = sys.argv[1], sys.argv[2]
    image = int(sys.argv[3], 0) if len(sys.argv) > 3 else -1
    os.makedirs(outdir, exist_ok=True)
    img = open(dump, 'rb').read()

    open(os.path.join(outdir, 'nand.bin'), 'wb').write(img[:PEB])

    ubi = img.find(b'UBI#')
    vols, layout = ubi_volumes(img[ubi:])
    openrg = read_vol(vols, vol_id_of(layout, b'OpenRG'))

    roots = roots_of(openrg)
    if not roots:
        raise SystemExit('no root found')
    root, size = roots[image]
    koff, kernel = kernel_before(openrg, root)

    open(os.path.join(outdir, 'vmlinux.bin'), 'wb').write(kernel)
    open(os.path.join(outdir, 'mainfs.cramfs'), 'wb').write(openrg[root:root + size])
    i = roots.index((root, size))
    print('image %d of %d: kernel at 0x%08X, root at 0x%08X,%d'
          % (i, len(roots), koff, root, size))


if __name__ == '__main__':
    main()
