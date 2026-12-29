#!/bin/bash
#
# Build FreeDOS kernel from tools/disks/freedos-dev/kernel/ and create a bootable
# disk image at experiments/lib/freedos-dev.img (tools/disks/build-disk.sh freedos-dev).
#
# The official `experiments/lib/freedos/FD14LITE.img` (from the zip) is used untouched as
# the base layout; we just replace KERNEL.SYS with our freshly built copy.
# Result goes to a separate image (the argument) so the official image
# is never modified.
#
# Prerequisites:
#   - OpenWatcom: tools/setup-watcom.sh
#   - nasm, mtools
#
# Usage:
#   tools/disks/freedos-dev/build-kernel.sh              # build kernel + dev image
#   tools/disks/freedos-dev/build-kernel.sh --clean      # clean kernel build artifacts
#
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "$0")/../../.." && pwd)"
WATCOM_DIR="$PROJECT_DIR/tools/watcom"
KERNEL_SRC="$PROJECT_DIR/tools/disks/freedos-dev/kernel"
BASE_IMG="$PROJECT_DIR/experiments/lib/freedos/FD14LITE.img"
OUTPUT_IMG="${1:-$PROJECT_DIR/experiments/lib/freedos-dev.img}"
[ "$OUTPUT_IMG" = --clean ] && OUTPUT_IMG=""

# ── Check prerequisites ──────────────────────────────────────

if [ ! -x "$WATCOM_DIR/binl64/wcc" ] && [ ! -x "$WATCOM_DIR/binl/wcc" ]; then
    echo "OpenWatcom not found. Run: tools/setup-watcom.sh"
    exit 1
fi

for cmd in nasm mtools mcopy mdel; do
    command -v "$cmd" >/dev/null 2>&1 || { echo "ERROR: $cmd not found"; exit 1; }
done

if [ ! -f "$BASE_IMG" ]; then
    echo "ERROR: Base image $BASE_IMG not found."
    echo "Extract the official FD14LITE.img from experiments/lib/freedos/FD14-LiteUSB.zip:"
    echo "  (cd freedos && unzip -p FD14-LiteUSB.zip FD14LITE.img > FD14LITE.img)"
    exit 1
fi

# ── Handle --clean ────────────────────────────────────────────

if [ "${1:-}" = "--clean" ]; then
    export WATCOM="$WATCOM_DIR"
    export PATH="$WATCOM/binl64:$WATCOM/binl:$PATH"
    cd "$KERNEL_SRC"
    make clobber 2>/dev/null || true
    echo "Clean done."
    exit 0
fi

# ── Build kernel ──────────────────────────────────────────────

export WATCOM="$WATCOM_DIR"
export PATH="$WATCOM/binl64:$WATCOM/binl:$PATH"

echo "[1/3] Building FreeDOS kernel..."
cd "$KERNEL_SRC"
# Touch version.h so the banner's __DATE__ picks up today's date
touch hdr/version.h
make all 2>&1 | grep -E "^(cp |Error|make:)" || true

KERNEL_SYS="$KERNEL_SRC/bin/kernel.sys"
if [ ! -f "$KERNEL_SYS" ]; then
    echo "ERROR: kernel.sys not produced"
    exit 1
fi
echo "  kernel.sys: $(stat -c%s "$KERNEL_SYS") bytes"

# ── Create image ──────────────────────────────────────────────

echo "[2/3] Creating disk image..."
cp "$BASE_IMG" "$OUTPUT_IMG"

# The FAT partition starts at LBA 63 (byte offset 63*512 = 32256)
PART_OFFSET=$((63 * 512))

# Replace KERNEL.SYS using mtools
# mtools needs offset specification: img@@offset
MTOOLS_IMG="${OUTPUT_IMG}@@${PART_OFFSET}"
MTOOLS_SKIP_CHECK=1 mdel -i "$MTOOLS_IMG" ::KERNEL.SYS 2>/dev/null || true
MTOOLS_SKIP_CHECK=1 mcopy -o -i "$MTOOLS_IMG" "$KERNEL_SYS" ::KERNEL.SYS

echo "  KERNEL.SYS replaced in $OUTPUT_IMG"

# Patch FDCONFIG.SYS: our from-source kernel builds reintroduce a
# FreeDOS parser bug that rejects DEVICE= lines without a trailing
# space (MS-DOS accepts them; FD14LITE's shipping kernel.sys compiled
# May 2021 doesn't have this bug, but the current source + recent
# OpenWatcom v2 beta does).  Symptom without this patch:
#   CONFIG.SYS error in line 9
#   >>>DEVICE=\FREEDOS\BIN\HIMEMX.EXE
#   Bad or missing Command Interpreter: …COMMAND.COM…
# and install flow can't start.  TODO: fix the parser in
# tools/disks/freedos-dev/kernel/kernel/config.c so this workaround can retire.
echo "  Patching FDCONFIG.SYS DEVICE= trailing-space (parser workaround)..."
FDCFG_TMP="$(mktemp)"
MTOOLS_SKIP_CHECK=1 mcopy -i "$MTOOLS_IMG" ::fdconfig.sys "$FDCFG_TMP"
python3 - "$FDCFG_TMP" <<'PY'
import sys
path = sys.argv[1]
with open(path, 'rb') as f:
    data = f.read()
needle = b'DEVICE=\\FREEDOS\\BIN\\HIMEMX.EXE\r\n'
repl   = b'DEVICE=\\FREEDOS\\BIN\\HIMEMX.EXE \r\n'
if needle in data:
    data = data.replace(needle, repl)
    with open(path, 'wb') as f:
        f.write(data)
    print("    DEVICE=HIMEMX.EXE trailing space added")
else:
    # Already patched (idempotent) or unexpected content.
    print("    no change (already patched or content differs)")
PY
MTOOLS_SKIP_CHECK=1 mcopy -o -i "$MTOOLS_IMG" "$FDCFG_TMP" ::fdconfig.sys
rm -f "$FDCFG_TMP"

# Patch FDIPKG.BAT with debug instrumentation.  The shipping version
# silently returns errorlevel 1 from vfdutil /u or fdinst install and
# the outer FDINS600 then only surfaces a generic "Unable to install
# '<pkg>' package." frame — not enough to tell which tool failed or
# whether the target drive write is working.  Our replacement logs
# every branch to %FDRIVE%\IPKG.LOG and pauses on failure.  The log
# file's very existence on %FDRIVE% also exercises (and exposes any
# bug in) our virtual-drive write path.
echo "  Patching FDIPKG.BAT with debug logging..."
FDIPKG_EXPECTED_SHA="8f88f1094519676a90025a802f13e55f148d3d9ed812be7eb777f8dc622981a2"
FDIPKG_TMP="$(mktemp)"
MTOOLS_SKIP_CHECK=1 mcopy -i "$MTOOLS_IMG" ::/freedos/setup/fdipkg.bat "$FDIPKG_TMP"
FDIPKG_SHA="$(sha256sum "$FDIPKG_TMP" | awk '{print $1}')"
if [ "$FDIPKG_SHA" = "$FDIPKG_EXPECTED_SHA" ]; then
    MTOOLS_SKIP_CHECK=1 mcopy -t -o -i "$MTOOLS_IMG" \
        "$PROJECT_DIR/tools/freedos-patches/fdipkg-debug.bat" \
        ::/freedos/setup/fdipkg.bat
    echo "    replaced with debug version (CRLF-translated)"
else
    echo "    WARNING: FDIPKG.BAT sha $FDIPKG_SHA does not match"
    echo "             expected $FDIPKG_EXPECTED_SHA — skipped"
    echo "             (FD14 image updated? refresh expected sha)"
fi
rm -f "$FDIPKG_TMP"

# ── Verify ────────────────────────────────────────────────────

echo "[3/3] Verifying..."
MTOOLS_SKIP_CHECK=1 mdir -i "$MTOOLS_IMG" :: | grep -i kernel

echo ""
echo "Done: $OUTPUT_IMG"
