#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# OUT/initramfs.gz: init, the firmware's busybox, wl, epi_ttcp and the
# modules wl.ko needs, from trx.py's OUT/rootfs; VAR=value pairs go to
# /etc/env for init.
#
#   initramfs.sh OUT [VAR=value ...]
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$1
shift
ROOT=$OUT/rootfs
MODS=$ROOT/lib/modules/2.6.36.4brcmarm/kernel/drivers/net
T=$(mktemp -d)
mkdir -p $T/bin $T/usr/sbin $T/lib/modules $T/proc $T/sys $T/dev $T/tmp $T/etc
cp -a $ROOT/bin/busybox $T/bin/
for a in sh echo mount mknod ifconfig insmod sleep devmem cat grep cut head tr printf; do
	ln -s busybox $T/bin/$a
done
for l in ld-uClibc.so.0 libc.so.0 libcrypt.so.0 libm.so.0 libgcc_s.so.1; do
	cp -a $ROOT/lib/$l $T/lib/
done
cp -a $ROOT/usr/lib/libptcsrv.so $T/lib/
cp -a $ROOT/usr/sbin/wl $ROOT/usr/sbin/epi_ttcp $T/usr/sbin/
cp $MODS/emf.ko $MODS/igs.ko $MODS/dpsta/dpsta.ko $MODS/wl.ko $T/lib/modules/
for kv in "$@"; do echo "$kv"; done > $T/etc/env
cp "$HERE/init" $T/init
chmod +x $T/init
(cd $T && find . | cpio -o -H newc 2>/dev/null | gzip -9) > "$OUT/initramfs.gz"
rm -rf "$T"
echo "$OUT/initramfs.gz"
