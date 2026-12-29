#!/bin/bash
# stage-gpu.sh — put the GPU firmware blobs on an image's META partition.
#
# ~300 MB raw across four vendors, of which one machine ever uses a fraction.  Far
# too much to keep RAM-resident in the initramfs for a whole session, so it lives
# here and /init reaches it once META is mounted.  The DRIVERS went the other way
# (into the initramfs) so the GPU probe can start before the boot disk is even up;
# only the drivers needing blobs from here have to wait.
#
# Everything goes into ONE squashfs image rather than onto the FAT as files:
#
#   lib/firmware/{amdgpu,i915,nvidia,radeon}/   from appliance/firmware
#
# (nouveau's blobs are under nvidia/ — upstream ships no nouveau/ tree.)
#
# Why an image and not files — META is vfat, and both lookups are case-sensitive.
# A firmware name that fits 8.3 (gc_9_4_3.bin) can be stored as an uppercase short
# entry, and the kernel's lowercase request then misses.  That failure only shows
# up on real hardware, which is our most expensive place to learn anything.  The
# image also turns ~3700 small files into one, compresses the tree as a whole
# (measured: 299 MB -> 145 MB), and decompresses on demand through the page cache.
#
# Absent or unmountable = amdgpu/nouveau/radeon never come up.  i915 is unaffected
# (its modules and its 1.2 MB of DMC firmware are in the initramfs), and a machine
# with no usable driver falls back to the firmware framebuffer with CPU postfx —
# supported, just degraded, so nothing here is fatal to booting.
#
# Usage: tools/stage-gpu.sh --dir DIR
#   DIR = an install folder's boot/ (docs/platform/DESIGN-INSTALL-LAYOUT.md) — plain files.
#   (Until 2026-11-13 this wrote into an image's META partition with mtools.)
set -eu
# ★제어 터미널을 뗀다 (mtools 를 쓰던 때의 규칙 — 남겨도 해가 없다).  mtools 는 이름 충돌 질문(이미 있는 디렉터리에
#   mmd 등)을 stdin 이 아니라 /dev/tty 로 직접 묻는다.  대화형 `make new-qemu` 에서는 그 질문이 (문구는
#   2>/dev/null 로 버려진 채) 터미널을 붙잡아, q 를 눌러야 넘어갔다 — Mesa·MIDI 가 이미 실린 이미지를
#   다시 스테이징할 때마다 (재현본 마스터가 그렇다).  새 세션 + stdin EOF 면 질문은 그냥 실패하고 넘어간다.
[ -n "${STAGE_SETSID:-}" ] || exec env STAGE_SETSID=1 setsid -w "$0" "$@"
exec </dev/null

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

OUTDIR=""
while [ $# -gt 0 ]; do
    case "$1" in
        --dir)         shift; OUTDIR=$1 ;;
        *)             echo "usage: $0 --dir DIR"; exit 2 ;;
    esac
    shift
done
OUTDIR=${OUTDIR:-}
[ -n "$OUTDIR" ] || { echo "usage: $0 --dir DIR"; exit 2; }
# ★Ask the image where its app partition is.  The default used to be a copy of
# `133120 * 512`; it stayed right only as long as nobody moved the layout, and
# nothing would have told us when someone did.

command -v mksquashfs >/dev/null 2>&1 || { echo "[gpu] need squashfs-tools (mksquashfs)"; exit 2; }

. appliance/firmware/VERSION            # FWVER
FWSRC="appliance/firmware/linux-firmware-$FWVER"

[ -d "$FWSRC" ] || { echo "[gpu] no firmware tree ($FWSRC) — run appliance/firmware/fetch.sh"; exit 2; }


STAGE=$(mktemp -d); trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/lib/firmware"

# --- firmware: only the trees the DRM drivers ask for -------------------------
# Keep in sync with appliance/firmware/fetch.sh's FW_DIRS (that script extracts
# this same set; this one is the second gate, so a stale tree is visible here).
for d in amdgpu i915 nvidia radeon; do
    if [ -d "$FWSRC/$d" ]; then
        cp -a "$FWSRC/$d" "$STAGE/lib/firmware/"
    else
        echo "[gpu] WARN: $FWSRC/$d missing — that GPU family will have no firmware"
    fi
done
# WHENCE is upstream's licence/provenance manifest for every blob above.  It ships
# because we are redistributing those blobs, not for the loader's benefit.
# LICENSES/ = the full texts WHENCE names — the vendors allow redistribution only with them, so without them nothing is staged.
[ -f "$FWSRC/WHENCE" ] && [ -f "$FWSRC/LICENSES/LICENSE.amdgpu" ] || { echo "[gpu] no licence texts in $FWSRC (LICENSES/) — run appliance/firmware/fetch.sh"; exit 2; }
cp "$FWSRC/WHENCE" "$FWSRC/LICENSE" "$STAGE/lib/firmware/"
cp -a "$FWSRC/LICENSES" "$STAGE/lib/firmware/"

# --- modules do NOT come here ------------------------------------------------
# They live in the initramfs (appliance/build-initramfs.sh).  Only the firmware is
# too big for that, and only the firmware has to wait for this partition to be
# mounted — which is exactly why the split is where it is: /init can start the GPU
# probe before the boot disk is even up, and only the drivers that need blobs from
# here have to wait for it.  Staging them in both places would just let the two
# copies drift out of sync with the running kernel.

# --- build the image ----------------------------------------------------------
# zstd level 19: this is written once per image build and read on every boot, so
# spend the compression time.  -mkfs-time 0 -all-time 0: the same firmware gives the SAME image (the self-update
# downloads the gpufw piece only when its content hash changes — DESIGN-SELF-UPDATE.md §나눠 받기).
# -no-xattrs keeps it reproducible across build hosts
# (cp -a would otherwise carry the developer's SELinux/capability labels in).
SQFS=$(mktemp --suffix=.sqfs); rm -f "$SQFS"
mksquashfs "$STAGE" "$SQFS" -comp zstd -Xcompression-level 19 \
           -no-xattrs -noappend -all-root -quiet -mkfs-time 0 -all-time 0

RAW=$(du -sm "$STAGE" | cut -f1)
IMGMB=$(du -sm "$SQFS" | cut -f1)
echo "[gpu] firmware: ${RAW} MB -> ${IMGMB} MB squashfs"

# --- copy onto META -----------------------------------------------------------
# ".SQF", not ".SQFS", and that is the point: this one file DOES live on the FAT,
# so it is the one name still subject to the 8.3 rules the image exists to escape.
# A 4-character extension does not fit, so ".SQFS" would be stored as a long-name
# entry with "OSAGPU~1.SQF" behind it — working, but only because the vfat driver
# resolves the long name.  Staying inside 8.3 keeps /init's lookup independent of
# that.
mkdir -p "$OUTDIR" && mv -f "$SQFS" "$OUTDIR/OSAGPU.SQF" || { echo "[gpu] FAIL: copy into $OUTDIR failed"; exit 3; }
echo "[gpu] staged $OUTDIR/OSAGPU.SQF ($(du -h "$OUTDIR/OSAGPU.SQF" | cut -f1))"
