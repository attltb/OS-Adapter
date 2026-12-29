#!/bin/bash
#
# Download and install OpenWatcom v2 for Linux (x86_64).
# Installs to tools/watcom/ — no sudo needed.
#
# Usage:
#   tools/setup-watcom.sh          # install if not present
#   tools/setup-watcom.sh --force  # reinstall
#
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
WATCOM_DIR="$PROJECT_DIR/tools/watcom"

if [ -x "$WATCOM_DIR/binl64/wcc" ] && [ "${1:-}" != "--force" ]; then
    echo "OpenWatcom already installed at $WATCOM_DIR"
    exit 0
fi

# OpenWatcom v2 fork — official GitHub releases
# Using the "rel" (stable) build
URL="https://github.com/open-watcom/open-watcom-v2/releases/download/Current-build/ow-snapshot.tar.xz"

echo "Downloading OpenWatcom v2..."
TMP=$(mktemp -d)
trap "rm -rf $TMP" EXIT

curl -fSL "$URL" -o "$TMP/ow.tar.xz"

echo "Extracting to $WATCOM_DIR..."
rm -rf "$WATCOM_DIR"
mkdir -p "$WATCOM_DIR"
tar -xf "$TMP/ow.tar.xz" -C "$WATCOM_DIR"

# Verify
if [ -x "$WATCOM_DIR/binl64/wcc" ]; then
    echo "OK: $(ls "$WATCOM_DIR/binl64/wcc")"
elif [ -x "$WATCOM_DIR/binl/wcc" ]; then
    echo "OK: $(ls "$WATCOM_DIR/binl/wcc")"
else
    echo "ERROR: wcc not found after extraction"
    echo "Contents:"
    ls -R "$WATCOM_DIR" | head -40
    exit 1
fi

echo "Done. Set WATCOM=$WATCOM_DIR before building."
