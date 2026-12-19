#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The D6220's wl on QEMU's Malta with netgear-d6220-sources' Malta kernel and
# a board on its PCI bus (bcm-board, big-endian BAR0) at 0000:00:12.0,
# served by b43-tools/pmap/boardx.py from a capture: DIR/console.log,
# DIR/access.log (boardx's log), DIR/report.txt.
#
#   malta.sh VMLINUX INITRAMFS DIR MMIOTRACE [boardd options]
#
# VMLINUX from d6220-malta-kernel.tar.xz, INITRAMFS from malta-initramfs.sh.
# DEVID, SUBSYS, REV and BAR as run.sh's; TIMEOUT (seconds, default 900)
# ends it, and so does the guest's poweroff.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
TOOLS=$(cd "${B43_TOOLS:-$HERE/../../b43-tools}" && pwd)
QEMU=${QEMU:-qemu-system-mips}
VMLINUX=$1 INITRAMFS=$2 DIR=$3 TRACE=$4
shift 4
SUBSYS=${SUBSYS:-0x14e4:0x0646} BAR=${BAR:-0x4000}
mkdir -p "$DIR"
SOCK=$DIR/board.sock
BOARD=device-id=${DEVID:-0x4332},subsys-vendor=${SUBSYS%:*},subsys-id=${SUBSYS#*:}
BOARD=$BOARD,revision=${REV:-2},bar-size=$BAR,big-endian=on
rm -f "$SOCK"

python3 "$TOOLS/pmap/boardx.py" --socket "$SOCK" --trace "$TRACE" \
	--log "$DIR/access.log" --report "$DIR/report.txt" --bar-size "$BAR" \
	"$@" > "$DIR/boardx.out" 2>&1 &
while [ ! -S "$SOCK" ]; do
	kill -0 $! 2>/dev/null || { cat "$DIR/boardx.out" >&2; exit 1; }
	sleep 0.2
done

timeout "${TIMEOUT:-900}" "$QEMU" -M malta -cpu 34Kf -m 256 -nographic \
	-nic none -vga none -no-reboot \
	-icount shift=1,sleep=off -kernel "$VMLINUX" -initrd "$INITRAMFS" \
	-append "console=ttyS0 rdinit=/init" \
	-device "bcm-board,socket=$SOCK,$BOARD" \
	> "$DIR/console.log" 2>&1 < /dev/null || true
wait
