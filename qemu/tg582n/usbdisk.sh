#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# A FAT disk image for the TG582n's usb-storage stick (run.sh's USB).
#
#   usbdisk.sh OUT.img [DIR] [SIZE_MB]
#
# OUT.img is a raw FAT image, SIZE_MB big (64 by default), with DIR's files
# in it (a single README if DIR is left out). The firmware loads vfat and
# the cp437/iso8859-1/cp850 NLS tables, so FAT is what it mounts.
#
# Needs mkfs.vfat (dosfstools) and, for DIR, mcopy (mtools).
set -eu
OUT=${1:?usage: usbdisk.sh OUT.img [DIR] [SIZE_MB]}
DIR=${2:-}
SIZE=${3:-64}

command -v mkfs.vfat > /dev/null || { echo "usbdisk.sh: mkfs.vfat is missing (dosfstools)" >&2; exit 1; }

rm -f "$OUT"
dd if=/dev/zero of="$OUT" bs=1M count="$SIZE" status=none
mkfs.vfat -n USBDISK "$OUT" > /dev/null

if [ -n "$DIR" ]; then
	command -v mcopy > /dev/null || { echo "usbdisk.sh: mcopy is missing (mtools)" >&2; exit 1; }
	mcopy -i "$OUT" -s "$DIR"/* ::/
elif command -v mcopy > /dev/null; then
	printf 'TG582n USB share\n' | mcopy -i "$OUT" - ::/README.txt
fi

echo "$OUT: FAT, ${SIZE} MiB"
