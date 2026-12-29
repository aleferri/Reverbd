#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Build the QEMU binary the TG582n board needs (qemu-system-mips, bcm6328,
# USB host included). Lives in qemu/tg582n/ next to run.sh: it unpacks QEMU
# 8.2.2, applies ../qemu-8.2.2.patch, copies the board files in, configures
# and builds. Prints the binary at the end. The same script builds another
# board by changing -t (its arch) from its own tg582n-style subdir.
#
#   build.sh [-q QEMU_DIR] [-s SRC] [-w WORK] [-t TARGETS] [-j N]
#
#   -q  reverbd's qemu/ dir (the board files + qemu-8.2.2.patch). Default:
#       auto-detected whether the script sits in a board subdir (qemu/tg582n/,
#       it then uses the parent ../), in qemu/, or in reverbd/; else $PWD.
#   -s  QEMU 8.2.2 source, one of:
#         a .tar.xz/.tar.gz   an unpacked source tree (dir)
#         git                 shallow-clone v8.2.2 from github (needs net for
#                             meson subprojects)
#         download            fetch the official qemu-8.2.2 source tarball
#       Default: a qemu_8.2.2*.orig.tar.xz / qemu-8.2.2.tar.* in QEMU_DIR or
#       $PWD; if none, the script says where to get one.
#   -w  work dir for the unpacked tree and build (default: ./qemu-tg582n).
#   -t  --target-list (default: mips-softmmu; the TG582n needs only this).
#   -j  parallel jobs (default: nproc).
set -eu

QEMU_DIR= SRC= WORK=$PWD/qemu-tg582n TARGETS=mips-softmmu JOBS=
while getopts q:s:w:t:j:h opt; do
	case $opt in
	q) QEMU_DIR=$OPTARG ;;
	s) SRC=$OPTARG ;;
	w) WORK=$OPTARG ;;
	t) TARGETS=$OPTARG ;;
	j) JOBS=$OPTARG ;;
	*) sed -n '2,25p' "$0"; exit 1 ;;
	esac
done

die() { echo "${0##*/}: $*" >&2; exit 1; }
have() { command -v "$1" > /dev/null 2>&1; }

# reverbd's qemu/ dir: the one holding qemu-8.2.2.patch and the board files.
# Found whether this script lives in a board subdir (qemu/tg582n/ -> ..), in
# qemu/ itself, or alongside it (e.g. in reverbd/ -> ../qemu).
if [ -z "$QEMU_DIR" ]; then
	SELF=$(cd "$(dirname "$0")" && pwd)
	for c in "$SELF" "$SELF/.." "$SELF/../qemu" "$PWD" "$PWD/qemu" "$PWD/../qemu"; do
		[ -f "$c/qemu-8.2.2.patch" ] && { QEMU_DIR=$(cd "$c" && pwd); break; }
	done
	[ -n "$QEMU_DIR" ] || die "cannot find qemu-8.2.2.patch; pass -q with reverbd's qemu/ dir"
fi
PATCH=$QEMU_DIR/qemu-8.2.2.patch
[ -f "$PATCH" ] || die "qemu-8.2.2.patch not found in '$QEMU_DIR' (pass -q)"
[ -f "$QEMU_DIR/bcm63xx_ehci.c" ] || die "bcm63xx_ehci.c missing: is the USB patch applied to reverbd?"

# Build tools. The library dependencies (glib, pixman, libfdt, ...) are left
# to QEMU's configure, which detects them and reports what is missing;
# apt install libglib2.0-dev libpixman-1-dev libfdt-dev flex bison covers them.
for t in patch tar ninja cc meson; do
	have "$t" || die "$t is missing (meson: apt install meson or pip install meson; ninja: ninja-build)"
done

mkdir -p "$WORK"
TREE=$WORK/qemu-8.2.2

# resolve the source into $TREE
URL=https://download.qemu.org/qemu-8.2.2.tar.xz
if [ -z "$SRC" ]; then
	for c in "$QEMU_DIR"/qemu-8.2.2.tar.* "$QEMU_DIR"/qemu_8.2.2*.orig.tar.xz \
	         "$PWD"/qemu-8.2.2.tar.* "$PWD"/qemu_8.2.2*.orig.tar.xz; do
		[ -f "$c" ] && { SRC=$c; break; }
	done
	[ -n "$SRC" ] || die "no QEMU source found. Use -s with a tarball or a dir,
  -s git to clone v8.2.2 from github, or -s download to fetch:
    $URL"
fi

case $SRC in
git)
	have git || die "git is missing"
	rm -rf "$TREE"
	git clone --depth 1 --branch v8.2.2 https://github.com/qemu/qemu.git "$TREE"
	;;
download)
	DL=$WORK/qemu-8.2.2.tar.xz
	if have curl; then curl -fL "$URL" -o "$DL"
	elif have wget; then wget -O "$DL" "$URL"
	else die "need curl or wget for -s download"; fi
	rm -rf "$TREE"; mkdir -p "$TREE"
	tar xf "$DL" -C "$TREE" --strip-components=1
	;;
*.tar.*)
	rm -rf "$TREE"; mkdir -p "$TREE"
	tar xf "$SRC" -C "$TREE" --strip-components=1
	;;
*)
	[ -d "$SRC" ] || die "source '$SRC' is neither a tarball nor a directory"
	TREE=$SRC
	;;
esac
[ -f "$TREE/configure" ] || die "'$TREE' is not a QEMU source tree"

# apply the patch (skip if already applied)
cd "$TREE"
if patch -p1 -f --dry-run -s < "$PATCH" > /dev/null 2>&1; then
	patch -p1 < "$PATCH"
elif patch -p1 -R -f --dry-run -s < "$PATCH" > /dev/null 2>&1; then
	echo "qemu-8.2.2.patch already applied, skipping"
else
	die "qemu-8.2.2.patch does not apply cleanly to '$TREE'"
fi

# copy the board files; FILE:DEST, DEST relative to the tree. The arm files
# are only built with an arm target, so copying them for a mips build is a
# no-op; the mips/misc/pci-host/usb files are what the TG582n needs.
for pair in \
	bcm_board_link.c:hw/misc bcm_board.c:hw/misc bcm_soc_board.c:hw/misc \
	bcm_board_link.h:include/hw/misc bcm_soc_board.h:include/hw/misc \
	bcm63178.c:hw/arm bcm_dongle.c:hw/arm bcm4708.c:hw/arm bcm63138.c:hw/arm \
	bcm4708_pcie.c:hw/pci-host bcm4708_pcie.h:include/hw/pci-host \
	bcm63138_pcie.c:hw/pci-host bcm63138_pcie.h:include/hw/pci-host \
	bcm63xx_uart.c:hw/char bcm63xx_uart.h:include/hw/char \
	bcm63xx_ehci.c:hw/usb \
	bcm63268.c:hw/mips bcm6328.c:hw/mips bcm4704.c:hw/mips \
	bcm63268_pcie.c:hw/pci-host bcm63268_pcie.h:include/hw/pci-host \
	bcm47xx_pci.c:hw/pci-host bcm47xx_pci.h:include/hw/pci-host
do
	f=${pair%:*} d=${pair#*:}
	cp "$QEMU_DIR/$f" "$TREE/$d/"
done

# configure and build
rm -rf "$TREE/build"
mkdir "$TREE/build"
cd "$TREE/build"
../configure --target-list="$TARGETS" --enable-fdt=system --disable-install-blobs

# ninja targets from the softmmu target list (X-softmmu -> qemu-system-X)
set --
for t in $(echo "$TARGETS" | tr ',' ' '); do
	case $t in *-softmmu) set -- "$@" "qemu-system-${t%-softmmu}" ;; esac
done
ninja ${JOBS:+-j "$JOBS"} "$@"

echo ""
for t in "$@"; do
	[ -f "$t" ] && echo "built: $TREE/build/$t"
done
