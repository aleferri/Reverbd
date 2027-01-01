#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The TG582n's kernel and nmon.ko (wl 5.100.96) on the bcm6328 board with a
# board on its PCIe port (bcm-board) at 0000:02:00.0, served by
# b43-tools/pmap/boardx.py from a capture: DIR/console.log, DIR/access.log
# (boardx's log), DIR/report.txt.
#
#   run.sh VMLINUX FLASH DIR MMIOTRACE [boardd options]
#
# VMLINUX from kernel.py, or "-" to run the bootloader in the flash, which
# flash.py then has to have put there (its BOOT): it sizes the RAM and
# starts the kernel itself, and MEMSIZE is not used. FLASH from flash.py.
# DEVID is the PCI device ID,
# 0x4358 (the 43227) by default, SUBSYS the subsystem's, 0x103c:0x182c (the
# HP card whose capture and SROM the board takes), REV the revision, 0; BAR
# the size of BAR0, 0x4000. RAM is the board's, 128M by default (with the
# gateway's 64M busybox dies in ld-uClibc.so after the configuration's ADSL
# step, tg582n.md); MEMSIZE what the bootloader gives the kernel, the RAM
# but its last MiB, which nmon keeps for itself.
#
# PRESS is a button to press, its GPIO line and the virtual second:
# 24@30 is the WPS button 30 s after power-on.
#
# NET is the network backend of the LAN port, "none" by default (the port
# has no cable and its EPHY no link); "socket,connect=127.0.0.1:5555" puts
# lan.py on the other end of it, "user" QEMU's own network.
#
# USB is a disk image (raw) for a usb-storage stick on the EHCI; the
# firmware's usbmgr mounts it and the SMB plug-in serves it. usbdisk.sh
# builds a FAT image. The stick is read/write: what the guest writes lands
# in the image.
#
# Virtual time runs on instructions (-icount, sleep=off). TIMEOUT (seconds,
# default 1800) ends it.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
TOOLS=$(cd "${B43_TOOLS:-$HERE/../../b43-tools}" && pwd)
QEMU=${QEMU:-qemu-system-mips}
VMLINUX=$1 FLASH=$2 DIR=$3 TRACE=$4
shift 4
SUBSYS=${SUBSYS:-0x103c:0x182c} BAR=${BAR:-0x4000}
RAM=${RAM:-128M} MEMSIZE=${MEMSIZE:-0x7f00000} NET=${NET:-none}
mkdir -p "$DIR"
SOCK=$DIR/board.sock
BOARD=device-id=${DEVID:-0x4358},subsys-vendor=${SUBSYS%:*},subsys-id=${SUBSYS#*:}
BOARD=$BOARD,revision=${REV:-0},bar-size=$BAR
rm -f "$SOCK"

python3 "$TOOLS/pmap/boardx.py" --socket "$SOCK" --trace "$TRACE" \
	--log "$DIR/access.log" --report "$DIR/report.txt" --bar-size "$BAR" \
	"$@" > "$DIR/boardx.out" 2>&1 &
while [ ! -S "$SOCK" ]; do
	kill -0 $! 2>/dev/null || { cat "$DIR/boardx.out" >&2; exit 1; }
	sleep 0.2
done

USBOPT=
[ -z "${USB:-}" ] || USBOPT="-drive if=none,id=usb0,file=$USB,format=raw -device usb-storage,drive=usb0,removable=on"

KERNELOPT="-kernel $VMLINUX -append memsize=$MEMSIZE"
[ "$VMLINUX" != - ] || KERNELOPT=

timeout "${TIMEOUT:-1800}" "$QEMU" -M "bcm6328${PRESS:+,press=$PRESS}" -m "$RAM" -nographic \
	-icount shift=1,sleep=off $KERNELOPT -nic "$NET" \
	-device "loader,file=$FLASH,addr=0x18000000,force-raw=on" \
	-device "bcm-board,socket=$SOCK,bus=pcie0,$BOARD" \
	$USBOPT \
	> "$DIR/console.log" 2>&1 || true
wait
