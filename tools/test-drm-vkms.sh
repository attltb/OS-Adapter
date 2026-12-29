#!/bin/sh
# test-drm-vkms.sh — exercise the DRM-KMS modeset + vsync page-flip path headless,
# without taking the real display's DRM master, via vkms (Virtual KMS).
# Run as root from the desktop (no VT needed):  sudo ./test-drm-vkms.sh
#
# vkms is a separate virtual /dev/dri/cardN, so host_drm (pointed at it via
# DRM_DEVICE) can SetCrtc + page-flip for real — proving the whole DRM path
# except "pixels on a physical monitor".  Looks for "[drm] display acquired" (mode-
# set ok) and "[drm-diag] page-flips=" (vsync present working).
set -e
cd "$(dirname "$0")/.."

[ "$(id -u)" = 0 ] || { echo "must run as root (sudo $0)"; exit 1; }

modprobe vkms 2>/dev/null || true
# Find the vkms card by its virtual connector (the DRM driver is "vkms" but on
# newer kernels the bus device driver shows as "faux_driver", so match the
# connector name instead — vkms exposes a "Virtual" connector).
CARD=
for n in /sys/class/drm/card[0-9]; do
    if ls -d "$n"-*Virtual* >/dev/null 2>&1; then CARD="/dev/dri/$(basename "$n")"; break; fi
done
[ -n "$CARD" ] || { echo "FAIL: vkms card not found (vkms loaded? lsmod | grep vkms)"; exit 1; }
echo "vkms card = $CARD"

make --no-print-directory build/kvm-vmm-drm >/dev/null
tools/make-test-boot.sh /tmp/kvm-drmtest   # machine folder + /tmp/kvm-drmtest/disks/C.IMG

# Show who holds DRM master on each card — if a compositor grabbed the vkms card,
# our SetCrtc will get EACCES even as root (master can't be stolen).
echo "=== DRM clients (look for the vkms card's master holder) ==="
for c in /sys/kernel/debug/dri/*/clients; do
    d=$(dirname "$c"); echo "-- $c (name=$(cat "$d/name" 2>/dev/null | awk '{print $1}'))"; cat "$c" 2>/dev/null
done

echo "=== running (DRM on vkms, 8s) ==="
DRM_DEVICE="$CARD" DBG_CLASSES=DRM EVDEV_NOGRAB=1 KVM_RUN_SECS=8 \
    META_MOUNT=/tmp/kvm-drmtest OSA_POOL=/tmp/kvm-drmtest/disks KVM_HOST_DISKS=none build/kvm-vmm-drm 2>&1 | grep -iE "drm|RESULT" || true
rm -rf /tmp/kvm-drmtest
echo "=== expect: '[drm] display acquired (...): WxH ...' + '[drm-diag] page-flips=N' (N>0) ==="
