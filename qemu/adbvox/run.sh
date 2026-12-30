#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Boot the gateway's kernel on the bcm63268 machine without its boot chain,
# the way RGLoader starts it (adbvox.md).
#
#   run.sh VMLINUX DUMP ROOT
#
# VMLINUX is mkelf.py's ELF of extract.py's kernel, DUMP the NAND dump the
# machine serves as the flash, ROOT extract.py's "offset,size" of that
# image's root inside the OpenRG volume. The kernel reads the root from the
# flash itself, through UBI, so there is no -initrd. maxcpus=1: TP1 is woken
# by a software interrupt the one modelled CPU does not have, and __cpu_up()
# waits for it without a timeout. TIMEOUT (seconds, default 900) ends the run.
set -eu
QEMU=${QEMU:-qemu-system-mips}
VMLINUX=$1 DUMP=$2 ROOT=$3
OFFSET=${ROOT%,*}
APPEND="console=ttyS0,115200 maxcpus=1 RG_MAINFS=2"
APPEND="$APPEND RG_MAINFS_OFFSET=${OFFSET#0x} mainfs_in_mtd.part=$ROOT"
export BCM_NAND="$DUMP"
exec timeout "${TIMEOUT:-900}" "$QEMU" -M bcm63268 -m 256M -nographic \
	-kernel "$VMLINUX" -append "$APPEND"
