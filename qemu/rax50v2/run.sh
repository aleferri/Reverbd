#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The RAX50v2 guest (../rax50v2.md) on the bcm63178 board, its WLAN served by
# b43-tools/pmap/boardx.py from a capture: DIR/console.log, DIR/access.log,
# DIR/report.txt.
#
#   run.sh OUT CPIO DIR MMIOTRACE [boardx options]
#
# OUT is build.sh's, CPIO initramfs.py's. The guest cannot power off, so
# QEMU is stopped at init's "rax50v2-init: done", or after TIMEOUT seconds
# (default 300).
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
TOOLS=$(cd "${B43_TOOLS:-$HERE/../../b43-tools}" && pwd)
QEMU=${QEMU:-qemu-system-arm}
OUT=$1 CPIO=$2 DIR=$3 TRACE=$4
shift 4
mkdir -p "$DIR"
SOCK=$DIR/board.sock
rm -f "$SOCK"

python3 "$TOOLS/pmap/boardx.py" --socket "$SOCK" --trace "$TRACE" \
	--log "$DIR/access.log" --report "$DIR/report.txt" \
	--bar-size 0x1000000 --window 0x84000000 --d11-offset 0x1000 \
	"$@" > "$DIR/boardx.out" 2>&1 &
while [ ! -S "$SOCK" ]; do
	kill -0 $! 2>/dev/null || { cat "$DIR/boardx.out" >&2; exit 1; }
	sleep 0.2
done

timeout --foreground "${TIMEOUT:-300}" "$QEMU" -M "bcm63178,wlan-socket=$SOCK,wlan-irq=46" -m 512 \
	-icount shift=1,sleep=off -kernel "$OUT/zImage" -dtb "$OUT/rax50v2.dtb" \
	-initrd "$CPIO" -nographic -no-reboot \
	-append "console=ttyAMA0,115200 earlycon keep_bootcon maxcpus=1 rdinit=/init SETTLE=1" \
	> "$DIR/console.log" 2>&1 &
GUEST=$!
while kill -0 "$GUEST" 2>/dev/null && ! grep -q 'rax50v2-init: done' "$DIR/console.log"; do
	sleep 1
done
kill "$GUEST" 2>/dev/null || true
wait
