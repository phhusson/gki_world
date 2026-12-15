#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Fetch a minimal armhf (Debian bookworm) runtime for the dynamic userspace
# tools used by the initramfs: qmicli (QMI over QRTR), rmtfs (modem EFS),
# qrtr-lookup, and wpa_supplicant/iw for WiFi.  Pass the result as
# ARMV7_ROOT=... to build-initramfs.sh.
#
# Usage: fetch-armv7-root.sh [output-dir]   (default ~/armhf-root)

set -eu

OUT=${1:-$HOME/armhf-root}
DEBS=${DEBS:-$HOME/armhf-debs}
ARCH=armhf
SUITE=bookworm
MIRROR=${MIRROR:-http://ftp.debian.org/debian}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

mkdir -p "$OUT" "$DEBS"

echo "fetch-armv7-root: fetching $SUITE/$ARCH Packages index"
curl -fsSL "$MIRROR/dists/$SUITE/main/binary-$ARCH/Packages.xz" -o "$TMP/Packages.xz"
xz -d -c "$TMP/Packages.xz" > "$TMP/Packages"

# qmicli -> libqmi/glib/libmbim, rmtfs -> libqrtr/libudev,
# wpa_supplicant/iw -> libnl/libssl/libdbus/libpcsclite, plus the loader.
PKGS="rmtfs libqrtr1 libqmi-glib5 libqmi-utils libglib2.0-0 libqrtr-glib0
      libmbim-glib4 libc6 libgcc-s1 libudev1 libcap2 libpcre2-8-0 libffi8
      libmount1 libselinux1 libblkid1 libuuid1 zlib1g qrtr-tools
      wpasupplicant iw libnl-3-200 libnl-genl-3-200 libnl-route-3-200
      libdbus-1-3 libpcsclite1 libreadline8 libtinfo6 libssl3
      libsystemd0 libgcrypt20 libgpg-error0 liblzma5 liblz4-1 libzstd1"

echo "fetch-armv7-root: resolving packages"
python3 - "$TMP/Packages" "$MIRROR" "$DEBS" $PKGS <<'PY'
import os, sys, urllib.request
idx_path, mirror, debs = sys.argv[1], sys.argv[2], sys.argv[3]
want = set(sys.argv[4:])

def parse(path):
    out, cur = [], {}
    for line in open(path, encoding='utf-8', errors='replace'):
        line = line.rstrip('\n')
        if not line:
            if cur:
                out.append(cur)
            cur = {}
            continue
        if ': ' in line:
            k, v = line.split(': ', 1)
            cur[k] = v
    if cur:
        out.append(cur)
    return out

found = {}
for blk in parse(idx_path):
    p = blk.get('Package')
    if p in want and p not in found:
        found[p] = blk.get('Filename')

missing = want - set(found)
if missing:
    sys.exit('missing packages: ' + ', '.join(sorted(missing)))

for p in sorted(found):
    fn = found[p]
    dst = os.path.join(debs, os.path.basename(fn))
    if not os.path.exists(dst):
        urllib.request.urlretrieve(mirror + '/' + fn, dst)
    print('  %-22s %s' % (p, os.path.basename(fn)))
PY

echo "fetch-armv7-root: extracting into $OUT"
for f in "$DEBS"/*.deb; do
	dpkg-deb -x "$f" "$OUT"
done

for b in usr/bin/qmicli usr/bin/rmtfs usr/bin/qrtr-lookup lib/ld-linux-armhf.so.3; do
	[ -e "$OUT/$b" ] || {
		echo "fetch-armv7-root: missing $b after extraction" >&2
		exit 1
	}
done

echo "fetch-armv7-root: done -> $OUT"
