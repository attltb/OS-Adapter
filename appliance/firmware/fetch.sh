#!/bin/sh
# fetch.sh — fetch the pinned GPU firmware blobs (linux-firmware).
#
# Mirrors appliance/kernel/fetch.sh: a pinned tag, a cached tarball, an extracted
# tree that is gitignored.  The point of pinning is that the appliance's GPU
# support must not depend on what the BUILD MACHINE happens to have installed.
#
# That dependency is what this replaces.  build-initramfs.sh used to copy
# /lib/firmware/amdgpu/{raven,raven2,picasso}* off the developer's own machine —
# so AMD support was silently limited to this one GPU family, and reproducing a
# build needed the same distro packages.  Here the blobs come from a fixed
# upstream release and every build gets the identical set.
#
# Only the GPU trees are extracted.  The full tarball is ~609 MB compressed and
# ~2.5 GB expanded, nearly all of it for hardware classes the appliance does not
# drive (wifi, bluetooth, DSP, cellular).  The subset below is what the DRM
# drivers in appliance/kernel/config-fragment ask the firmware loader for:
#
#   amdgpu/   amdgpu    — MANDATORY; the driver fails to init without it
#   i915/     i915      — DMC/GuC/HuC; display works without it, power mgmt does not
#   nvidia/   nouveau   — per-chipset; Turing+ needs the GSP blobs here.  Note the
#                         directory is nvidia/, NOT nouveau/ — upstream has no
#                         nouveau/ tree, and asking for one makes tar fail outright.
#   radeon/   radeon    — pre-GCN AMD parts amdgpu does not claim
#   rtl_nic/  r8169     — **NIC 도 펌웨어를 쓴다** (2026-08-22).  GPU 만 생각하고
#                         빠뜨렸다가 실기에서 물렸다: 이 개발기의 온보드 Realtek
#                         (`10ec:8168` rev 15)이 `ethtool -i` 로 답하는 값이
#                         `rtl8168h-2_0.0.2` 다 — 즉 실제로 로드한다.  316 KB 41개라
#                         GPU 트리와 달리 **initramfs 에 직접** 실어도 된다(META 마운트
#                         이전에 probe 하는 빌트인 드라이버가 요청하므로 그래야 한다).
set -e
cd "$(dirname "$0")"
. ./VERSION                    # sets FWVER (e.g. 20260622)

SRC="linux-firmware-$FWVER"
TARBALL="$SRC.tar.xz"
URL="https://cdn.kernel.org/pub/linux/kernel/firmware/$TARBALL"

# The GPU trees we extract.  Keep in sync with the DRM drivers built as modules.
FW_DIRS="amdgpu i915 nvidia radeon rtl_nic"

if [ -d "$SRC" ] && [ -d "$SRC/LICENSES" ]; then echo "already have $SRC"; exit 0; fi

if [ ! -f "$TARBALL" ]; then
    echo "downloading $URL (~609 MB) ..."
    curl -fL --retry 3 -o "$TARBALL.part" "$URL"
    mv "$TARBALL.part" "$TARBALL"
fi

# Extract only the GPU trees.  The paths carry the archive's own leading
# "linux-firmware-<ver>/" component.  WHENCE (the upstream manifest) comes along
# because it is the licence/provenance record for every blob we redistribute, and LICENSES/ because it holds the full
# texts WHENCE names («See LICENSE.amdgpu for details») — the vendors allow redistribution only with them.
#
# tar's exit status is deliberately NOT the test here.  It fails the whole run if
# any single member is missing, and which trees upstream ships does move — this
# script asked for a nouveau/ directory that has never existed (nouveau's blobs
# are under nvidia/) and got no extraction at all plus a message blaming the
# tarball.  Extract, then check what actually landed, and name what did not.
echo "extracting firmware trees from $TARBALL ($FW_DIRS) ..."
EXTRACT=""
for d in $FW_DIRS; do EXTRACT="$EXTRACT $SRC/$d"; done
# shellcheck disable=SC2086
tar xf "$TARBALL" $EXTRACT "$SRC/WHENCE" "$SRC/LICENSE" "$SRC/LICENSES" || true

missing=""
for d in $FW_DIRS LICENSES; do
    [ -d "$SRC/$d" ] || missing="$missing $d"
done
if [ -n "$missing" ]; then
    echo "fetch: these trees are not in $TARBALL:$missing" >&2
    echo "fetch: upstream may have reorganised them — check the tarball's layout" >&2
    echo "fetch: and update FW_DIRS above (a GPU family with no firmware here" >&2
    echo "fetch: silently falls back to the firmware framebuffer on real HW)." >&2
    exit 1
fi

echo "firmware ready: $(pwd)/$SRC"
for d in $FW_DIRS; do
    echo "  $d: $(du -sh "$SRC/$d" | cut -f1)"
done
