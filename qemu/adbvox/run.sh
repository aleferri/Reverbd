#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Boot the ADB/OpenRG kernel on the bcm63268 machine (adbvox.md).
#
#   run.sh VMLINUX NAND [MAINFS]
#
# VMLINUX is mkelf.py's ELF, NAND extract.py's first block. With MAINFS
# (the cramfs) the kernel mounts it as root and runs OpenRG's init; without
# it the boot stops where the real root would be mounted. TIMEOUT (seconds,
# default 900) ends the run.
set -eu
QEMU=${QEMU:-qemu-system-mips}
VMLINUX=$1 NAND=$2 MAINFS=${3:-}
APPEND="console=ttyS0,115200 maxcpus=1"
set -- -M bcm63268 -m 128M -nographic -icount shift=1,sleep=off \
    -kernel "$VMLINUX" \
    -device "loader,file=$NAND,addr=0x18000000,force-raw=on"
if [ "$MAINFS" ]; then
    APPEND="$APPEND root=/dev/ram0 rootfstype=cramfs rw init=/bin/init"
    set -- "$@" -initrd "$MAINFS"
fi
exec timeout "${TIMEOUT:-900}" "$QEMU" "$@" -append "$APPEND"
