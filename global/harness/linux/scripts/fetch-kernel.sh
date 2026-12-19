#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Ensure the pinned Linux kernel source tree is checked out in <dest>.
# Skips network access when the pinned ref is already present locally;
# supports an optional local bare mirror at GKIW_GIT_MIRROR (default
# .bootloader/mirror/linux.git when that directory exists).

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
. "$ROOT/global/harness/linux/linux.conf"

DEST=${1:-$ROOT/.kernel/linux-6.18.y}
REPO=${LINUX_REPO}
REF=${LINUX_REF}

if [ ! -d "$DEST/.git" ]; then
	mkdir -p "$DEST"
	git -C "$DEST" init -q
	git -C "$DEST" remote add origin "$REPO"
fi

if ! git -C "$DEST" rev-parse --verify HEAD >/dev/null 2>&1; then
	MIRROR_ROOT=${GKIW_GIT_MIRROR:-$ROOT/.bootloader/mirror}
	LINUX_MIRROR="$MIRROR_ROOT/linux.git"
	if [ -d "$LINUX_MIRROR" ] || [ -n "${GKIW_GIT_MIRROR:-}" ]; then
		mkdir -p "$MIRROR_ROOT"
		if [ ! -d "$LINUX_MIRROR" ]; then
			echo "cloning Linux mirror into $LINUX_MIRROR"
			git clone --mirror "$REPO" "$LINUX_MIRROR"
		elif ! git -C "$LINUX_MIRROR" cat-file -e "${REF}^{commit}" 2>/dev/null; then
			echo "updating Linux mirror in $LINUX_MIRROR"
			git -C "$LINUX_MIRROR" remote update --prune
		fi
		git -C "$DEST" fetch --depth=1 "$LINUX_MIRROR" "$REF"
	else
		echo "fetching Linux $REF from $REPO"
		git -C "$DEST" fetch --depth=1 origin "$REF"
	fi
	git -C "$DEST" checkout -q -f --detach FETCH_HEAD
fi
