#!/usr/bin/env bash
# tools/make-own-grub.sh OUT.efi — OS Adapter's GRUB for the EFI system partition (\EFI\OSAdapter\grubx64.efi), from the kit
# build/grub-osa (tools/grub-sb-vm-build.sh: Ubuntu's 2.14 + tools/grub/*.patch).  Every module is built in: under Secure
# Boot (lockdown) none is loaded from disk, and peimage is how this build hands the kernel to shim's verifier («cannot load
# image» without it).  The config = the grub.cfg next to the .efi; started by shim $cmdpath is empty, so it is then found by
# its path (the early config runs in the rescue parser: no `if`).  Its SBAT lines = upstream · Ubuntu · ours.  Signed by
# tools/make-release.sh.
set -euo pipefail
cd "$(dirname "$0")/.."
GK=${OSA_GRUB_KIT:-build/grub-osa}
[ -x "$GK/grub-mkimage" ] && grep -q ahci_start "$GK/x86_64-efi/ahci.mod" 2>/dev/null && [ -f "$GK/sbat.csv" ] ||
    { echo "make-own-grub: no (or an old) $GK — run tools/grub-sb-vm-build.sh" >&2; exit 1; }
CFG=$(mktemp); trap 'rm -f "$CFG"' EXIT
cat > "$CFG" <<'CFG'
configfile $cmdpath/grub.cfg
search --no-floppy --file --set=root /EFI/OSAdapter/grub.cfg
set prefix=($root)/EFI/OSAdapter
configfile ($root)/EFI/OSAdapter/grub.cfg
CFG
"$GK/grub-mkimage" -d "$GK/x86_64-efi" -O x86_64-efi -o "$1" -p /EFI/OSAdapter --sbat "$GK/sbat.csv" -c "$CFG" \
    ahci all_video ata boot btrfs cat chain configfile echo efifwsetup ext2 exfat fat font gettext gfxterm gzio halt help iso9660 \
    linux loadenv ls lsefi minicmd normal ntfs part_gpt part_msdos peimage probe reboot regexp scsi search search_fs_uuid \
    search_fs_file search_label serial sleep terminal test true video
