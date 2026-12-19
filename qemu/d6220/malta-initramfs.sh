#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The Malta's initramfs from the D6220 firmware's root (the JFFS2 after the
# .chk's header, as jefferson extracts it): its busybox, wlctl, libraries
# and /etc/wlan; the Malta kit's wl-stubs.ko and wl.ko (malta/wl-ko.sh's),
# loaded by /init, then RC, then a shell.
#
#   malta-initramfs.sh ROOT WL_STUBS WL RC OUT [MARK]
#
# MARK is mark.c built with -DMARK_DEV='"0000:00:12.0"', for RC's `mark N`.
set -eu
ROOT=$1 STUBS=$2 WL=$3 RC=$4 OUT=$5 MARK=${6:-}
OUT=$(realpath "$OUT")
R=$(mktemp -d)
trap 'rm -rf "$R"' EXIT
mkdir -p "$R/bin" "$R/usr/bin" "$R/proc" "$R/sys" "$R/dev" "$R/tmp" \
	"$R/var/tmp" "$R/etc"
cp -a "$ROOT/bin/busybox" "$ROOT/bin/wlctl" "$R/bin/"
cp -a "$ROOT/lib" "$R/"
cp -a "$ROOT/etc/wlan" "$R/etc/"
rm -rf "$R/lib/modules"
mkdir -p "$R/lib/modules"
cp "$STUBS" "$R/lib/modules/wl-stubs.ko"
cp "$WL" "$R/lib/modules/wl.ko"
for a in sh mount insmod sleep cat; do ln -s busybox "$R/bin/$a"; done
ln -s ../../bin/busybox "$R/usr/bin/taskset"
ln -s wlctl "$R/bin/wl"
[ -z "$MARK" ] || cp "$MARK" "$R/bin/mark"
cp "$RC" "$R/etc/rc.wl"
cat > "$R/init" <<'EOF'
#!/bin/sh
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev
insmod /lib/modules/wl-stubs.ko
insmod /lib/modules/wl.ko
sh /etc/rc.wl
exec sh
EOF
chmod +x "$R/init"
(cd "$R" && find . | cpio -o -H newc --quiet) | gzip > "$OUT"
