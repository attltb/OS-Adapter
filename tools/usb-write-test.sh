#!/usr/bin/env bash
# tools/usb-write-test.sh — run `osa-install usb` for real, root-free, on a QEMU USB stick
# (docs/platform/DESIGN-INSTALL-LAYOUT.md 1 단계 · ② 부팅 USB).
#
#   tools/usb-write-test.sh [--size-mb N] [--keep-partitions] [--bare-metal] [--seed DIR]
#                           [--kernel-args "..."] [OUT.img]        (default build/usbtest/usb.img)
#
# This box cannot touch a block device without root, so the write runs where we ARE root:
# our appliance kernel in QEMU with a 3-file-tree initramfs (busybox + osa-install + the
# util-linux / dosfstools / exfatprogs binaries and their libraries), the payload on a
# read-only virtio disk, and OUT attached as a REMOVABLE usb-storage device — so the
# removable / system-disk guards are the real ones (no --allow-fixed).
#
#   --keep-partitions   OUT starts with a FAT32 partition holding a file (a used stick):
#                       the write must erase it.
#   --bare-metal        exactly what real hardware gets (no --test-serial) — `make usb-image`
#   --seed · --kernel-args   as in tools/make-bare-usb.sh
# Then boot the result:  IMG=OUT appliance/run-disk-qemu.sh   (headless: serial log)
set -euo pipefail
cd "$(dirname "$0")/.."
SIZE_MB=1024 USED=0 OUT=build/usbtest/usb.img SEED="" KARGS="" SERIAL=--test-serial BARE=""
while [ $# -gt 0 ]; do
    case "$1" in
        --size-mb) SIZE_MB=$2; shift 2 ;;
        --keep-partitions) USED=1; shift ;;
        --bare-metal) SERIAL="" BARE=--bare-metal; shift ;;
        --seed) SEED=$2; shift 2 ;;
        --kernel-args) KARGS=$2; shift 2 ;;
        *) OUT=$1; shift ;;
    esac
done
KERNEL=build/appliance-bzImage
[ -f "$KERNEL" ] && [ -x build/osa-install ] && [ -f build/payload/EFI/BOOTX64.EFI ] ||
    { echo "usb-write-test: need $KERNEL, build/osa-install, build/payload (make install-payload)" >&2; exit 1; }
mkdir -p build/usbtest
rm -rf -- build/usbtest/w
W=build/usbtest/w
mkdir -p "$W/rd/bin" "$W/rd/lib"

# the stick
rm -f -- "$OUT"
truncate -s ${SIZE_MB}M "$OUT"
if [ "$USED" = 1 ]; then
    printf 'label: dos\nstart=2048, type=c\n' | sfdisk --quiet "$OUT"
    truncate -s $(( SIZE_MB - 2 ))M "$W/old.fat"
    mkfs.vfat -F 32 -n OLDSTICK "$W/old.fat" >/dev/null
    echo "an old file on the stick" > "$W/OLDFILE.TXT"
    MTOOLS_SKIP_CHECK=1 mcopy -i "$W/old.fat" "$W/OLDFILE.TXT" ::/OLDFILE.TXT
    dd if="$W/old.fat" of="$OUT" bs=1M seek=1 conv=notrunc,sparse status=none
fi

# the payload, read-only
need=$(du -s --block-size=1M build/payload | cut -f1)
truncate -s $(( need + need / 8 + 64 ))M "$W/payload.ext4"
mkfs.ext4 -q -F -O ^has_journal -d build/payload "$W/payload.ext4"

# the machines to add, read-only (make-bare-usb.sh --seed · --kernel-args)
ADD=()
if [ -n "$SEED" ] || [ -n "$KARGS" ]; then
    mkdir -p "$W/add"
    # machines · disks, and the user's own folders beside them (CD images …)
    for d in "${SEED:-/nonexistent}"/*/; do case "$(basename "$d")" in boot|manager|\*) ;; *) cp -rl "${d%/}" "$W/add/" ;; esac; done
    printf '%s' "$KARGS" > "$W/add/kargs"
    need=$(du -s --apparent-size --block-size=1M "$W/add" | cut -f1)
    truncate -s $(( need + need / 8 + 64 ))M "$W/add.ext4"
    mkfs.ext4 -q -F -O ^has_journal -d "$W/add" "$W/add.ext4"
    ADD=(-drive "file=$W/add.ext4,format=raw,if=virtio,readonly=on")
fi

# the initramfs: busybox + osa-install + its tools + their libraries
cp /usr/bin/busybox "$W/rd/bin/"
TOOLS="build/osa-install $(command -v sfdisk) $(command -v mkfs.vfat) $(command -v mkfs.exfat) $(command -v blkid) $(command -v lsblk)"
for t in $TOOLS; do
    cp "$t" "$W/rd/bin/"
    ldd "$t" | awk '/=>/ {print $3} /^\t\/lib/ {print $1}' | while read -r l; do
        [ -n "$l" ] && [ -f "$l" ] && mkdir -p "$W/rd$(dirname "$l")" && cp --update=none "$l" "$W/rd$l"
    done
done
mkdir -p "$W/rd/lib64"
cp --update=none /lib64/ld-linux-x86-64.so.2 "$W/rd/lib64/" 2>/dev/null || true
mkdir -p "$W/rd/etc"; cp -L /etc/localtime "$W/rd/etc/"          # the zone the installer gives the stick (§host-clock)
printf "SERIAL=%s\nBARE=%s\n" "$SERIAL" "$BARE" > "$W/rd/conf"
cat > "$W/rd/init" <<'INIT'
#!/bin/busybox sh
BB=/bin/busybox
. /conf
$BB mkdir -p /proc /sys /dev /tmp /payload /add /vol /usr/bin /sbin
$BB mount -t proc proc /proc; $BB mount -t sysfs sys /sys; $BB mount -t devtmpfs dev /dev
$BB --install -s /bin
export PATH=/bin
fail() { echo "USBTEST-FAIL: $*"; $BB poweroff -f; }
for _ in $($BB seq 1 50); do [ -b /dev/vda ] && [ -b /dev/sda ] && break; $BB sleep 0.2; done
$BB mount -t ext4 -o ro /dev/vda /payload || fail "mount payload"
echo "--- disks as the wizard sees them"
/bin/osa-install disks
echo "--- before"
/bin/blkid
/bin/osa-install usb --device /dev/sda --payload /payload --yes $SERIAL || fail "osa-install usb"
if [ -b /dev/vdb ]; then
    $BB mount -t ext4 -o ro /dev/vdb /add && $BB mount -t exfat /dev/sda2 /vol || fail "mount for the machines"
    for d in /add/*/; do [ "$d" = "/add/*/" ] || [ "$d" = /add/lost+found/ ] || $BB cp -r "${d%/}" /vol/ || fail "copy $d"; done
    K=$($BB cat /add/kargs)
    /bin/osa-install grub-cfg --dest /vol $BARE ${K:+--kernel-args "$K"} || fail "grub-cfg"
    $BB umount /vol
fi
echo "--- after"
/bin/blkid
echo "USBTEST-OK"
$BB poweroff -f
INIT
chmod +x "$W/rd/init" "$W/rd/bin/"*
( cd "$W/rd" && find . | cpio -o -H newc --quiet ) | gzip -1 > "$W/rd.cpio.gz"

timeout 600 qemu-system-x86_64 -enable-kvm -cpu host -m 1G -smp 2 -nographic -no-reboot \
    -kernel "$KERNEL" -initrd "$W/rd.cpio.gz" -append "console=ttyS0 quiet panic=-1" \
    -drive file="$W/payload.ext4",format=raw,if=virtio,readonly=on ${ADD[@]+"${ADD[@]}"} \
    -device qemu-xhci -drive if=none,id=stick,file="$OUT",format=raw \
    -device usb-storage,drive=stick,removable=on 2>&1 | tr -d '\r' | tee build/usbtest/write.log | grep -v '^\[ *[0-9.]*\]' || true
grep -q '^USBTEST-OK' build/usbtest/write.log || { echo "usb-write-test: FAILED (build/usbtest/write.log)" >&2; exit 1; }
rm -rf -- build/usbtest/w
echo "[usb-write-test] $OUT written · boot it: IMG=$OUT appliance/run-disk-qemu.sh"
