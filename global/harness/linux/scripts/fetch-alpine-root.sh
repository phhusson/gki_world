#!/bin/sh
# Download and extract the Alpine aarch64 minirootfs into .bootloader/alpine-root
# if bin/busybox is not already present.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
DEST=${1:-$ROOT/.bootloader/alpine-root}
ALPINE_VER=${ALPINE_VER:-3.25.0}
ALPINE_MAJOR=${ALPINE_VER%.*}
URL=${ALPINE_URL:-https://dl-cdn.alpinelinux.org/alpine/v${ALPINE_MAJOR}/releases/aarch64/alpine-minirootfs-${ALPINE_VER}-aarch64.tar.gz}

if [ -f "$DEST/bin/busybox" ]; then
	exit 0
fi

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

echo "fetching Alpine minirootfs ${ALPINE_VER} (aarch64) from ${URL}"
curl -fsSL -o "$TMP/alpine.tar.gz" "$URL"
mkdir -p "$DEST"
tar -xzf "$TMP/alpine.tar.gz" -C "$DEST"
[ -f "$DEST/bin/busybox" ] || {
	echo "fetch-alpine-root: missing bin/busybox after extracting $URL" >&2
	exit 1
}
