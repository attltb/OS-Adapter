#!/bin/sh
# test-evdev-uinput.sh — exercise the evdev input source → guest path headless,
# without a real keyboard or a VT, via a uinput virtual keyboard.
# Run as root from the desktop:  sudo ./test-evdev-uinput.sh
#
# A uinput device "OS_ADAPTER-test-kbd" is created and types "dir"+Enter; the VMM
# (EVDEV_ONLY=OS_ADAPTER, so it opens ONLY that device, not the real keyboard)
# reads it through host_evdev → kbd_dev → i8042 → guest.  Looks for the
# "[evdev-diag] key ... (total N)" lines (the injected keys reaching the guest;
# "dir"+Enter = 4 keys = 8 down/up events) and a PASS verdict.  Display is DRM-
# headless under X — that's fine, this tests input.
set -e
cd "$(dirname "$0")/.."

[ "$(id -u)" = 0 ] || { echo "must run as root (sudo $0)"; exit 1; }

make --no-print-directory build/kvm-vmm-drm >/dev/null
cc -O2 -o /tmp/uinput_inject tools/kvm-harness/uinput_inject.c
tools/make-test-boot.sh /tmp/kvm-evtest   # machine folder + /tmp/kvm-evtest/disks/C.IMG

# Start the injector FIRST so the uinput device exists before the VMM scans
# /dev/input at startup; it types after a 12s boot delay.
/tmp/uinput_inject 12 "dir" &
INJ=$!
sleep 1

echo "=== running (evdev from uinput, 20s) ==="
EVDEV_ONLY=OS_ADAPTER EVDEV_NOGRAB=1 DBG_CLASSES=EVDEV KVM_RUN_SECS=20 \
    META_MOUNT=/tmp/kvm-evtest OSA_POOL=/tmp/kvm-evtest/disks KVM_HOST_DISKS=none build/kvm-vmm-drm 2>&1 | grep -iE "evdev|RESULT|guest_surface" || true

wait "$INJ" 2>/dev/null || true
rm -rf /tmp/kvm-evtest /tmp/uinput_inject
echo "=== expect: '[evdev] registered 1 input device(s)' + 8x '[evdev-diag] key ...' (dir+Enter) ==="
