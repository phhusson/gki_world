#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build qmicli from libqmi git for armhf, against the gki_world armhf sysroot.
#
# The stock initramfs ships libqmi 1.32.2, whose qmicli has no
# --wds-bind-subscription / --wds-get-bind-subscription.  The libqmi messages
# exist (WDS 0x00AF/0x00B0, since 1.37); only the qmicli front-end was
# missing.  patches/qmicli-wds-bind-subscription.patch adds both.
#
# Usage:
#   global/harness/linux/build-qmicli.sh
#   QMI_SYSROOT=~/armhf-sysroot ARMV7_ROOT=~/armhf-root ...
#
# Requires meson+ninja for the host, an arm-linux-gnueabihf cross compiler and
# an armhf Debian sysroot with glib/qrtr-glib/mbim-glib development files.

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
LIBQMI_REPO=${LIBQMI_REPO:-https://gitlab.freedesktop.org/mobile-broadband/libqmi.git}
# Pinned so the patch keeps applying; override to test a newer tree.
LIBQMI_COMMIT=${LIBQMI_COMMIT:-1cad48593c8335b9b18992f97bf5320b110a112a}
SRC=${LIBQMI_SRC:-$HOME/libqmi-src}
BUILD=${LIBQMI_BUILD:-$SRC/build-armhf}
SYSROOT=${QMI_SYSROOT:-$HOME/armhf-sysroot}
OUT=${QMI_OUT:-$HOME/qmicli-armhf}
CROSS_BIN=${CROSS_BIN:-$HOME/arm-cross/usr/bin}
CROSS_LIB=${CROSS_LIB:-$HOME/arm-cross/usr/lib/x86_64-linux-gnu}
MESON=${MESON:-meson}
NINJA=${NINJA:-ninja}

# The cross binutils' ld is a host binary that dlopens libbfd from the
# toolchain tree; meson probes it before any target is built.
if [ -d "$CROSS_LIB" ]; then
	LD_LIBRARY_PATH=$CROSS_LIB${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
	export LD_LIBRARY_PATH
fi

[ -x "$CROSS_BIN/arm-linux-gnueabihf-gcc" ] || {
	echo "build-qmicli: no arm-linux-gnueabihf-gcc in $CROSS_BIN" >&2
	exit 1
}
[ -f "$SYSROOT/usr/lib/arm-linux-gnueabihf/pkgconfig/glib-2.0.pc" ] || {
	echo "build-qmicli: no glib-2.0.pc in $SYSROOT" >&2
	exit 1
}
command -v "$MESON" >/dev/null 2>&1 || {
	echo "build-qmicli: meson not found (set MESON=...)" >&2
	exit 1
}

if [ ! -d "$SRC/.git" ]; then
	echo "build-qmicli: cloning $LIBQMI_REPO"
	git clone "$LIBQMI_REPO" "$SRC"
fi

echo "build-qmicli: checking out $LIBQMI_COMMIT"
git -C "$SRC" fetch --tags origin 2>/dev/null || true
git -C "$SRC" checkout --force "$LIBQMI_COMMIT"
git -C "$SRC" reset --hard "$LIBQMI_COMMIT"

for patch in "$ROOT"/global/harness/linux/patches/*qmicli*.patch; do
	[ -f "$patch" ] || continue
	echo "build-qmicli: applying $(basename "$patch")"
	git -C "$SRC" apply "$patch"
done

# Meson probes the linker before building and does not pass LD_LIBRARY_PATH
# through to the cross binutils in every case.  Wrap the tools so the host
# libbfd/libctf shipped with the cross toolchain is always found.
CROSS_WRAP=$SRC/.gkiw-cross
mkdir -p "$CROSS_WRAP"
for tool in gcc g++ ar strip; do
	cat > "$CROSS_WRAP/arm-linux-gnueabihf-$tool" <<EOF
#!/bin/sh
LD_LIBRARY_PATH=$CROSS_LIB\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}
export LD_LIBRARY_PATH
exec $CROSS_BIN/arm-linux-gnueabihf-$tool "\$@"
EOF
	chmod +x "$CROSS_WRAP/arm-linux-gnueabihf-$tool"
done

CROSS_FILE=$SRC/cross-armhf-gkiw.ini
cat > "$CROSS_FILE" <<EOF
[binaries]
c = '$CROSS_WRAP/arm-linux-gnueabihf-gcc'
cpp = '$CROSS_WRAP/arm-linux-gnueabihf-g++'
ar = '$CROSS_WRAP/arm-linux-gnueabihf-ar'
strip = '$CROSS_WRAP/arm-linux-gnueabihf-strip'
pkgconfig = '$(command -v pkg-config)'
glib-mkenums = '$SYSROOT/usr/bin/glib-mkenums'
gdbus-codegen = '$SYSROOT/usr/bin/gdbus-codegen'
glib-genmarshal = '$SYSROOT/usr/bin/glib-genmarshal'

[built-in options]
c_args = ['--sysroot=$SYSROOT']
c_link_args = ['--sysroot=$SYSROOT', '-L$SYSROOT/usr/lib/arm-linux-gnueabihf', '-L$SYSROOT/lib', '-Wl,-rpath-link,$SYSROOT/usr/lib/arm-linux-gnueabihf']

[properties]
sys_root = '$SYSROOT'
pkg_config_libdir = ['$SYSROOT/usr/lib/arm-linux-gnueabihf/pkgconfig', '$SYSROOT/usr/share/pkgconfig']

[host_machine]
system = 'linux'
cpu_family = 'arm'
cpu = 'armv7'
endian = 'little'
EOF

export PKG_CONFIG_SYSROOT_DIR=$SYSROOT
export PKG_CONFIG_LIBDIR=$SYSROOT/usr/lib/arm-linux-gnueabihf/pkgconfig:$SYSROOT/usr/share/pkgconfig

rm -rf "$BUILD"
"$MESON" setup "$BUILD" "$SRC" \
	--cross-file "$CROSS_FILE" \
	--prefix=/usr \
	--libdir=lib/arm-linux-gnueabihf \
	--buildtype=release \
	-Dcollection=full \
	-Dudev=false \
	-Dintrospection=false \
	-Dgtk_doc=false \
	-Dman=false \
	-Dbash_completion=false \
	-Dfirmware_update=false \
	-Dmbim_qmux=false \
	-Dmm_runtime_check=false \
	-Drmnet=false

"$NINJA" -C "$BUILD"

rm -rf "$OUT"
DESTDIR="$OUT" "$NINJA" -C "$BUILD" install

echo "build-qmicli: qmicli:"
file "$OUT/usr/bin/qmicli"
echo "build-qmicli: libqmi:"
ls -l "$OUT/usr/lib/arm-linux-gnueabihf/libqmi-glib.so"* 2>/dev/null || true

if [ -n "${ARMV7_ROOT:-}" ]; then
	[ -d "$ARMV7_ROOT/usr/bin" ] || {
		echo "build-qmicli: no such ARMV7_ROOT: $ARMV7_ROOT" >&2
		exit 1
	}
	echo "build-qmicli: installing into $ARMV7_ROOT"
	install -m 0755 "$OUT/usr/bin/qmicli" "$ARMV7_ROOT/usr/bin/qmicli"
	mkdir -p "$ARMV7_ROOT/usr/lib/arm-linux-gnueabihf"
	cp -a "$OUT"/usr/lib/arm-linux-gnueabihf/libqmi-glib.so* \
		"$ARMV7_ROOT/usr/lib/arm-linux-gnueabihf/"
fi

echo "build-qmicli: done"
