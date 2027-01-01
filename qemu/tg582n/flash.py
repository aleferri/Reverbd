#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The TG582n's 8 MiB SPI flash for the bcm6328 board.

    flash.py BANK ROOTFS RIP OUT [BOOT]

BANK is the firmware's bank as Decrypt-Firmware's dec leaves it (the file
before the squashfs, "...B4"): its six-byte "MUTE" header, then what the
bootloader writes from 0x40000 on, userfs (JFFS2), the kernel and the rootfs.
ROOTFS, if not "-", is a squashfs made with mksquashfs -comp lzma that takes
the rootfs's place at 0x180000: the kernel's squashfs reads LZMA under
compression 1 and the magic as the firmware has it. Its decoder keeps the
smallest dictionary it has seen and refuses a block that asks for more, so
the metadata blocks' headers name the data blocks' dictionary, the block
size, as in the firmware's own image. RIP, if not "-", is the
128 KiB of RIP2 at 0x20000 (rip.py). BOOT, if given, is the bootloader: a
dump of the gateway's flash, or of its first 128 KiB, whose first 128 KiB go
at 0. With it the machine boots as the gateway does, from its reset vector;
without it those 128 KiB stay erased and the machine needs -kernel.
"""
import struct
import sys

FLASH = 0x800000
BANK = 0x40000
ROOTFS = 0x180000
RIP = 0x20000


def metadata_dict(sq):
    """Every metadata block's LZMA dictionary becomes the block size"""
    block_size, = struct.unpack_from('<I', sq, 12)
    fragments, = struct.unpack_from('<I', sq, 16)
    inodes, = struct.unpack_from('<I', sq, 4)
    no_ids, = struct.unpack_from('<H', sq, 26)
    (id_table, _, inode_table, dir_table, frag_table,
     lookup_table) = struct.unpack_from('<6Q', sq, 48)
    starts = set()

    def index(table, entries, size):
        if table == 2 ** 64 - 1 or not entries:
            return
        for n in range((entries * size + 8191) // 8192):
            starts.add(struct.unpack_from('<Q', sq, table + 8 * n)[0])
    index(frag_table, fragments, 16)
    index(lookup_table, inodes, 8)
    index(id_table, no_ids, 4)
    pos, end = inode_table, min(starts | {len(sq)})
    while pos < end:
        starts.add(pos)
        length = struct.unpack_from('<H', sq, pos)[0] & 0x7fff
        pos += 2 + length
    for pos in starts:
        hdr, = struct.unpack_from('<H', sq, pos)
        if not hdr & 0x8000 and sq[pos + 2] == 0x5d:
            struct.pack_into('<I', sq, pos + 3, block_size)


def main():
    bank, rootfs, rip, out = sys.argv[1:5]
    boot = sys.argv[5] if len(sys.argv) > 5 else '-'
    data = open(bank, 'rb').read()
    if data[1:5] != b'MUTE':
        sys.exit('%s: not dec\'s bank' % bank)
    img = bytearray(b'\xff' * BANK) + bytearray(data[6:])
    if len(img) != FLASH:
        sys.exit('%s: %d bytes, not a bank of 8 MiB flash' % (bank, len(data)))
    if rootfs != '-':
        sq = bytearray(open(rootfs, 'rb').read())
        if sq[:4] != b'hsqs' or sq[20:22] != b'\x02\x00':
            sys.exit('%s: not a little-endian LZMA squashfs' % rootfs)
        if len(sq) > FLASH - ROOTFS:
            sys.exit('%s: %d bytes, the rootfs has %d' %
                     (rootfs, len(sq), FLASH - ROOTFS))
        metadata_dict(sq)
        sq[:4] = img[ROOTFS:ROOTFS + 4]
        sq[20:22] = b'\x01\x00'
        img[ROOTFS:] = sq + b'\xff' * (FLASH - ROOTFS - len(sq))
    if rip != '-':
        r = open(rip, 'rb').read()
        if len(r) != BANK - RIP:
            sys.exit('%s: %d bytes, not 128 KiB' % (rip, len(r)))
        img[RIP:BANK] = r
    if boot != '-':
        b = open(boot, 'rb').read()
        if len(b) < RIP:
            sys.exit('%s: %d bytes, the bootloader has %d' %
                     (boot, len(b), RIP))
        img[:RIP] = b[:RIP]
    open(out, 'wb').write(img)


if __name__ == '__main__':
    main()
