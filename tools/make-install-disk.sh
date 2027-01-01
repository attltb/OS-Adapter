#!/usr/bin/env bash
# tools/make-install-disk.sh — a test disk for INSTALL-FOLDER boot
# (docs/platform/DESIGN-INSTALL-LAYOUT.md ①): what a computer we were installed on
# looks like, in one image QEMU + OVMF can boot (appliance/run-disk-qemu.sh).
#
#   tools/make-install-disk.sh --install DIR --out IMG [--fs ntfs|ext4|exfat]
#                              [--vol-dir "/OS Adapter"] [--size-mb N] [--part-name NAME]
#
#   --vol-dir /    DIR IS the volume (its top level) — the appliance image and the boot USB
#                  (② in the design: the whole volume is ours)
#   --part-name    GPT partition name (default "Basic data partition" — a host's data volume)
#
#   GPT:  1  ESP (FAT, 64 MB)  — a standalone GRUB whose config is DIR's loader.cfg
#                                (the stand-in for «the host's GRUB + our /etc/grub.d snippet»)
#         2  the HOST volume    — NTFS (default) · ext4 · exFAT, named like a Windows
#                                data partition, with DIR copied in at --vol-dir
#
# No partition of ours: the kernel, initramfs and machines are files on the host
# volume, found by its filesystem UUID.  DIR is an install folder
# (tools/make-install-dir.sh); this writes its boot/grub/loader.cfg for the new volume.
#
# Root-free: the volume is formatted as a file and filled by booting our own kernel
# (tools/vm-fill-volume.sh — ntfs3 / exfat write it); ext4 is filled by mkfs.ext4 -d.
set -euo pipefail
cd "$(dirname "$0")/.."
FS=ntfs INST="" OUT="" VDIR="/OS Adapter" SIZE_MB="" PNAME="Basic data partition"
while [ $# -gt 0 ]; do
    case "$1" in
        --fs)      FS=$2; shift 2 ;;
        --install) INST=${2%/}; shift 2 ;;
        --out)     OUT=$2; shift 2 ;;
        --vol-dir) VDIR=$2; shift 2 ;;
        --size-mb) SIZE_MB=$2; shift 2 ;;
        --part-name) PNAME=$2; shift 2 ;;
        *) echo "make-install-disk: unknown arg $1" >&2; exit 1 ;;
    esac
done
[ -d "$INST/boot" ] && [ -d "$INST/machines" ] && [ -n "$OUT" ] \
    || { sed -n '2,20p' "$0"; exit 1; }
case "$VDIR" in /*) ;; *) VDIR="/$VDIR" ;; esac

W=$(tools/scratch.sh install-disk $(( $(du -sm "$INST" | cut -f1) * 2 + 200 )) $$)      # memory when it fits (§disk-wear)
trap 'rm -rf "$W"' EXIT

# ---- the host volume ----------------------------------------------------------
# Apparent size: the fill copies files in full (a sparse C.IMG lands fully allocated).
need=$(du -s --apparent-size --block-size=1M "$INST" | cut -f1)
# + room for snapshots / captures the run writes (the image file stays sparse)
VOL_MB=${SIZE_MB:-$(( need + need / 6 + 1024 ))}
VOL="$W/vol.img"
truncate -s ${VOL_MB}M "$VOL"
case "$FS" in
    ntfs)  mkntfs -F -Q -L OSHOST "$VOL" >/dev/null 2>&1 ;;
    exfat) mkfs.exfat -L "$( [ "$VDIR" = / ] && echo OSADAPTER || echo OSHOST )" "$VOL" >/dev/null ;;
    ext4)  : ;;                                          # made below, filled at once
    *) echo "make-install-disk: --fs ntfs|ext4|exfat" >&2; exit 1 ;;
esac
if [ "$FS" = ext4 ]; then
    # mkfs.ext4 -d needs the tree at its final path; hard links keep it cheap.
    UUID=$(cat /proc/sys/kernel/random/uuid)
    tools/make-install-dir.sh "$INST" --loader-only --vol-uuid "$UUID" --vol-dir "$VDIR" >/dev/null
    if [ "$VDIR" = / ]; then
        cp -al "$INST" "$W/root" 2>/dev/null || { rm -rf "$W/root"; cp -a "$INST" "$W/root"; }      # (another file system: links fail half-way)
    else
        mkdir -p "$W/root$(dirname "$VDIR")"
        cp -al "$INST" "$W/root$VDIR" 2>/dev/null || { rm -rf "$W/root$VDIR"; cp -a "$INST" "$W/root$VDIR"; }
    fi
    mkfs.ext4 -q -F -L OSHOST -U "$UUID" -d "$W/root" "$VOL"
else
    UUID=$(blkid -o value -s UUID "$VOL")
    tools/make-install-dir.sh "$INST" --loader-only --vol-uuid "$UUID" --vol-dir "$VDIR" >/dev/null
    tools/vm-fill-volume.sh "$VOL" "$( [ "$FS" = ntfs ] && echo ntfs3 || echo exfat )" "$INST" "$VDIR"
fi
echo "[install-disk] host volume: $FS ${VOL_MB} MB  UUID=$UUID  folder=$VDIR"

# ---- the ESP: a standalone GRUB = «the host's GRUB» ----------------------------
GCFG="$W/grub.cfg"
{
    echo "serial --unit=0 --speed=115200"
    echo "terminal_input  serial console"
    echo "terminal_output serial console"
    echo "set timeout_style=hidden"
    echo "set timeout=1"
    cat "$INST/boot/grub/loader.cfg"
} > "$GCFG"
grub-mkstandalone -O x86_64-efi -o "$W/BOOTX64.EFI" "boot/grub/grub.cfg=$GCFG"
ESP="$W/esp.img"
truncate -s 64M "$ESP"
mkfs.vfat -F 32 -n ESP "$ESP" >/dev/null 2>&1 || mkfs.vfat -n ESP "$ESP" >/dev/null
MTOOLS_SKIP_CHECK=1 mmd -i "$ESP" ::/EFI ::/EFI/BOOT
MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP" "$W/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI

# ---- the disk -------------------------------------------------------------------
ESP_LBA=2048 ESP_SEC=$(( 64 * 2048 ))
VOL_LBA=$(( ESP_LBA + ESP_SEC )) VOL_SEC=$(( VOL_MB * 2048 ))
rm -f "$OUT"
truncate -s $(( (VOL_LBA + VOL_SEC + 2048) * 512 )) "$OUT"
sgdisk -o "$OUT" >/dev/null
sgdisk -n 1:$ESP_LBA:+$ESP_SEC -t 1:ef00 -c 1:"EFI system partition" "$OUT" >/dev/null
if [ "$FS" = ext4 ]; then T=8300; else T=0700; fi
sgdisk -n 2:$VOL_LBA:+$VOL_SEC -t 2:$T -c 2:"$PNAME" "$OUT" >/dev/null
dd if="$ESP" of="$OUT" bs=1M seek=$(( ESP_LBA / 2048 )) conv=notrunc,sparse status=none
dd if="$VOL" of="$OUT" bs=1M seek=$(( VOL_LBA / 2048 )) conv=notrunc,sparse status=none
echo "[install-disk] $OUT  ($(du -h --apparent-size "$OUT" | cut -f1), $(du -h "$OUT" | cut -f1) on disk)"
echo "[install-disk]   boot:  IMG=$OUT appliance/run-disk-qemu.sh"
