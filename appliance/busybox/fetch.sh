#!/bin/sh
# fetch.sh — fetch the pinned BusyBox source, checked against VERSION's sha256.  The tree is gitignored (as the kernel's).
# The tarball stays beside it: BusyBox is GPL-2.0, whoever gets our binary may ask for exactly this source.
set -e
cd "$(dirname "$0")"
. ./VERSION
SRC="busybox-$BBVER"; TARBALL="$SRC.tar.bz2"
if [ ! -f "$TARBALL" ]; then
    echo "downloading $TARBALL ..."
    curl -fL --retry 3 -o "$TARBALL.part" "https://busybox.net/downloads/$TARBALL"
    mv "$TARBALL.part" "$TARBALL"
fi
echo "$BBSHA256  $TARBALL" | sha256sum -c --quiet - || { echo "★$TARBALL is not the pinned one (VERSION)" >&2; exit 1; }
[ -d "$SRC" ] || tar xf "$TARBALL"
echo "source ready: $(pwd)/$SRC"
