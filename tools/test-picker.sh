#!/bin/bash
# test-picker.sh — verify the fs_posix picker backend over a REAL kernel mount.
#
# The picker FS-read is TRANSFORM'd to the kernel mount (fs_posix.c), so this test
# needs a loop disk whose data partition is actually mounted — which needs root
# (losetup -P + mount).  Run it as:   sudo ./tools/test-picker.sh
#
# It builds a tiny GPT disk with one FAT partition holding a test image file,
# loop-mounts it, points host_disk at it via KVM_HOST_DISKS, runs the picker
# backend selftest (SELFTEST=picker — fs_volume over fs_posix: enumerate →
# browse → read → ref round-trip), then cleans everything up.
set -u
cd "$(dirname "$0")/.."
ROOT=.

[ "$(id -u)" = 0 ] || { echo "must run as root (losetup/mount)"; exit 1; }
for t in sgdisk losetup mkfs.vfat; do command -v $t >/dev/null || { echo "need $t"; exit 1; }; done

IMG=$(mktemp /tmp/picker-data-XXXXXX.img)
BOOT=$(mktemp -d /tmp/picker-machine-XXXXXX)
MNT=$(mktemp -d /tmp/picker-mnt-XXXXXX)
LOOP=""
cleanup() {
    [ -n "$LOOP" ] && { mountpoint -q "$MNT" && umount "$MNT"; losetup -d "$LOOP" 2>/dev/null; }
    rm -rf "$IMG" "$BOOT"; rmdir "$MNT" 2>/dev/null
}
trap cleanup EXIT

# 64 MiB GPT disk, one Microsoft-basic-data partition starting at LBA 2048.
truncate -s 64M "$IMG"
sgdisk -n 1:2048:0 -t 1:0700 -c 1:TESTDATA "$IMG" >/dev/null
LOOP=$(losetup -fP --show "$IMG")
mkfs.vfat "${LOOP}p1" >/dev/null
mount "${LOOP}p1" "$MNT"
printf 'FLOPPY-PICKER-TEST-IMAGE-PAYLOAD' > "$MNT/test.img"
mkdir -p "$MNT/sub"; printf 'x' > "$MNT/sub/inner.bin"
sync

# Boot disk for the storage-attach path (the picker selftest fires after it).
"$ROOT/tools/make-test-boot.sh" "$BOOT"   # machine folder + its C:

echo "=== picker selftest: loop=$LOOP mounted at $MNT ==="
# Run the VMM AS ROOT (we are already root via sudo): root can open /dev/kvm, the
# loop device, the mount, and the boot image we just created — whereas dropping to
# the invoking user couldn't read the root-owned loop/files, so the boot disk
# wouldn't attach and the run would exit at "No bootable device" before the
# selftest fired.  The test only browses read-only, so running as root is safe.
env -u DISPLAY \
    META_MOUNT="$BOOT" KVM_HOST_DISKS="$LOOP" \
    SELFTEST=picker:8 KVM_RUN_SECS=16 build/kvm-vmm 2>&1 | \
    grep -iE 'host-disk-enum|picker-selftest|RESULT'
