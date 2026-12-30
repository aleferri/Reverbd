#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The gateway's own boot on the bcm63268 machine: the first-stage nandloader
# from the NAND's first block, which reads cferam out of the flash's JFFS2,
# and CFE, which boots the kernel from it (adbvox.md).
#
#   cfe.sh DUMP [DIR]
#
# DUMP is the raw NAND dump the machine serves as the flash, with a boot line
# that boots (bootline.py). DIR takes the first block and the ELF of it the
# machine loads where the chip's ROM would, the current directory by default.
# TIMEOUT (seconds, default 900) ends the run.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
QEMU=${QEMU:-qemu-system-mips}
DUMP=$1 DIR=${2:-.}
mkdir -p "$DIR"
dd if="$DUMP" of="$DIR/nandloader.bin" bs=131072 count=1 2>/dev/null
python3 "$HERE/mkelf.py" "$DIR/nandloader.bin" "$DIR/nandloader.elf" 0x80000000
export BCM_NAND="$DUMP"
exec timeout "${TIMEOUT:-900}" "$QEMU" -M bcm63268 -m 256M -nographic \
	-kernel "$DIR/nandloader.elf"
