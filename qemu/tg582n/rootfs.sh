#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The TG582n's rootfs with nmon.ko patched (nmon.py) and OV on top.
#
#   rootfs.sh ROOTFS OUT [OV]
#
# ROOTFS is the firmware's rootfs as Decrypt-Firmware's dec unpacks it (the
# "...B0.73.dir"). MKSQUASHFS is mksquashfs 4.2 built with the LZMA SDK 4.65,
# Decrypt-Firmware's squashfs4.2_OpenWrt-patched and lzma465, as the
# firmware's own: LzmaCompress() ends a block without an end marker, which
# the kernel's decoder wants; mksquashfs 4.6's lzma (liblzma) writes one.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOTFS=$1 OUT=$2 OV=${3:-}
MKSQUASHFS=${MKSQUASHFS:-mksquashfs}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
cp -a "$ROOTFS/." "$TMP/"
python3 "$HERE/nmon.py" "$ROOTFS/nmon/nmon.ko" "$TMP/nmon/nmon.ko"
[ -n "$OV" ] && cp -a "$OV/." "$TMP/"
rm -f "$OUT"
"$MKSQUASHFS" "$TMP" "$OUT" -comp lzma -b 131072 -noappend -no-xattrs \
	-no-progress > /dev/null
