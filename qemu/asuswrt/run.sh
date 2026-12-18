#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The RT-AC56U's firmware on the bcm4708 board with the virtual chip on
# PCIe 0, served by b43-tools/pmap/boardx.py from a capture, as
# ../northstar/run.sh: DIR/console.log, DIR/access.log, DIR/report.txt.
#
#   run.sh UIMAGE INITRAMFS DIR MMIOTRACE [boardd options]
#
# The initramfs goes where kernel.py's command line has it, 32 MB.
# DEVID, SUBSYS, REVISION and TIMEOUT as in ../northstar/run.sh.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
TOOLS=$(cd "${B43_TOOLS:-$HERE/../../b43-tools}" && pwd)
QEMU=${QEMU:-qemu-system-arm}
UIMAGE=$1 INITRAMFS=$2 DIR=$3 TRACE=$4
shift 4
mkdir -p "$DIR"
SOCK=$DIR/board.sock
BOARD=device-id=${DEVID:-0xa8db},subsys-vendor=0x14e4,subsys-id=${SUBSYS:-0x0646},revision=${REVISION:-0}
BOARD=$BOARD,bar-size=0x4000
rm -f "$SOCK"

python3 "$TOOLS/pmap/boardx.py" --socket "$SOCK" --trace "$TRACE" \
	--log "$DIR/access.log" --report "$DIR/report.txt" --bar-size 0x4000 \
	"$@" > "$DIR/boardx.out" 2>&1 &
while [ ! -S "$SOCK" ]; do sleep 0.2; done

timeout --foreground "${TIMEOUT:-900}" "$QEMU" -M bcm4708 -m 128M -nographic \
	-icount shift=1,sleep=off -kernel "$UIMAGE" \
	-device loader,file="$INITRAMFS",addr=0x2000000,force-raw=on \
	-device "bcm-board,socket=$SOCK,bus=pcie0,$BOARD" \
	> "$DIR/console.log" 2>&1 || true
wait
