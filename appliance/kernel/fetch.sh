#!/bin/sh
# fetch.sh — fetch the pinned thin-appliance kernel source (DESIGN §7).
# Source tree is gitignored (only this script + config + build.sh are committed).
set -e
cd "$(dirname "$0")"
. ./VERSION                    # sets KVER (e.g. 6.12.93)

SRC="linux-$KVER"
TARBALL="$SRC.tar.xz"
URL="https://cdn.kernel.org/pub/linux/kernel/v6.x/$TARBALL"

if [ -d "$SRC" ]; then echo "already have $SRC"; exit 0; fi

if [ ! -f "$TARBALL" ]; then
    echo "downloading $URL ..."
    curl -fL --retry 3 -o "$TARBALL.part" "$URL"
    mv "$TARBALL.part" "$TARBALL"
fi

echo "extracting $TARBALL ..."
tar xf "$TARBALL"
echo "source ready: $(pwd)/$SRC"
