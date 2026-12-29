#!/usr/bin/env bash
# tools/vm-fill-volume.sh — copy a directory tree INTO a filesystem image, root-free,
# by booting our own appliance kernel in QEMU for a few seconds.
#
#   tools/vm-fill-volume.sh <volume.img> <fstype> <srcdir> [<dest path on the volume>]
#
#   <volume.img>  an already-formatted filesystem image (mkntfs -F · mkfs.exfat · …)
#   <fstype>      the kernel driver to mount it with: ntfs3 · exfat · vfat · ext4
#   <srcdir>      what to copy; it lands at <dest> (default /) on the volume
#
# Why a VM: this box cannot mount a file as a regular user (no loop mount, ntfs-3g
# refuses unprivileged FUSE, user namespaces are off) and there is no userspace
# tool that writes NTFS directories.  Our appliance kernel has ntfs3 / exfat / ext4
# built in, so: pack <srcdir> into an ext4 image (mkfs.ext4 -d — root-free), boot
# the kernel with a 2-file initramfs (busybox + a script) on both disks, `cp -r`,
# unmount cleanly, power off.  The kernel's own driver writes the volume — the same
# driver that reads it at boot, which is also the point of the test disks this is
# for (tools/make-install-disk.sh).
set -euo pipefail
cd "$(dirname "$0")/.."
VOL=${1:?usage: vm-fill-volume.sh <volume.img> <fstype> <srcdir> [dest]}
FT=${2:?fstype}
SRC=${3:?srcdir}
DEST=${4:-/}
KERNEL=build/appliance-bzImage
[ -f "$KERNEL" ] || { echo "vm-fill-volume: no $KERNEL (make appliance-kernel)" >&2; exit 1; }
[ -f "$VOL" ] && [ -d "$SRC" ] || { echo "vm-fill-volume: need <volume.img> and <srcdir>" >&2; exit 1; }

W=$(mktemp -d -p build vm-fill.XXXXXX)
trap 'rm -rf "$W"' EXIT

# 1. the source as an ext4 image (sparse files stay sparse in mke2fs -d)
need=$(du -s --block-size=1M "$SRC" | cut -f1)
truncate -s $(( need + need / 8 + 64 ))M "$W/src.ext4"
mkfs.ext4 -q -F -O ^has_journal -d "$SRC" "$W/src.ext4"

# 2. the initramfs: busybox + /init + the destination path (a file — the cmdline
#    cannot carry spaces safely)
mkdir -p "$W/rd/bin"
cp /usr/bin/busybox "$W/rd/bin/busybox"
printf '%s\n' "$DEST" > "$W/rd/fill.dest"
printf '%s\n' "$FT" > "$W/rd/fill.fs"
cat > "$W/rd/init" <<'INIT'
#!/bin/busybox sh
BB=/bin/busybox
$BB mount -t proc proc /proc; $BB mount -t sysfs sys /sys; $BB mount -t devtmpfs dev /dev 2>/dev/null
fail() { echo "FILL-FAIL: $*"; $BB poweroff -f; }
FT=$($BB cat /fill.fs); DEST=$($BB cat /fill.dest)
for _ in 1 2 3 4 5 6 7 8 9 10; do [ -b /dev/vdb ] && break; $BB sleep 0.2; done
$BB mkdir -p /src /dst
$BB mount -t ext4 -o ro /dev/vda /src || fail "mount src"
$BB mount -t "$FT" -o rw /dev/vdb /dst || fail "mount dst ($FT)"
$BB mkdir -p "/dst$DEST" || fail "mkdir $DEST"
$BB rm -rf /src/lost+found 2>/dev/null
( cd /src && for e in * .[!.]*; do [ -e "$e" ] || continue; [ "$e" = lost+found ] && continue
      $BB cp -r "$e" "/dst$DEST/" || exit 1; done ) || fail "copy"
$BB sync
$BB umount /dst || fail "umount dst"
echo "FILL-OK $($BB du -sm /src | $BB cut -f1) MB"
$BB poweroff -f
INIT
chmod +x "$W/rd/init" "$W/rd/bin/busybox"
( cd "$W/rd" && find . | cpio -o -H newc --quiet ) | gzip -1 > "$W/rd.cpio.gz"

# 3. boot it
OUT=$(timeout 900 qemu-system-x86_64 -enable-kvm -cpu host -m 1G -smp 2 -nographic -no-reboot \
        -kernel "$KERNEL" -initrd "$W/rd.cpio.gz" -append "console=ttyS0 quiet panic=-1" \
        -drive file="$W/src.ext4",format=raw,if=virtio,readonly=on \
        -drive file="$VOL",format=raw,if=virtio 2>&1 | tr -d '\r')
if ! printf '%s\n' "$OUT" | grep -q '^FILL-OK'; then
    printf '%s\n' "$OUT" | tail -20 >&2
    echo "vm-fill-volume: FAILED" >&2; exit 1
fi
echo "[vm-fill] $(printf '%s\n' "$OUT" | grep '^FILL-OK') → $VOL ($FT) at $DEST"
