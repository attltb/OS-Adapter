#!/usr/bin/env bash
# tools/make-payload.sh — the installer's PAYLOAD (docs/platform/DESIGN-INSTALL-LAYOUT.md 1 단계):
# what a package / the Windows installer ships.
#
#   tools/make-payload.sh [--no-assets]        → build/payload/
#
#   build/payload/          = an install folder's boot/ (kernel · initramfs · assets · FreeDOS),
#                             without grub/ — the installer writes loader.cfg · machines.cfg
#   build/payload/EFI/BOOTX64.EFI  a standalone GRUB that reads the grub.cfg NEXT TO IT
#                             ($cmdpath/grub.cfg — `osa-install usb` writes that one)
set -euo pipefail
cd "$(dirname "$0")/.."
NA=""
[ "${1:-}" = --no-assets ] && NA=--no-assets
# Made in a scratch folder (memory · tools/scratch.sh), then build/payload gets only the files whose content changed (§disk-wear:
# it was 840 MB of writing each time, for a program of 7 MB).  A run that fails leaves no build/payload; what was there waits in .old.
DEST=build/payload
STAGE=$(tools/scratch.sh payload 1000 $$); trap 'rm -rf -- "$STAGE"' EXIT
OUT=$STAGE/boot
# This script only packs: the boot image is built before it (`make install-payload` does both).  `make pivot` does not build it,
# and an older one packs without a word (2026-12-29: the test USB got the program from before the change).
NEWER=$(find src appliance -newer build/appliance-initramfs.gz -type f \( -name '*.[ch]' -o -name '*.sh' -o -name 'appliance-init' \) 2>/dev/null | head -3)
[ -z "$NEWER" ] || { echo "make-payload: the boot image is older than $(echo $NEWER) — make install-payload" >&2; exit 1; }
if [ -d "$DEST" ]; then rm -rf -- "$DEST.old"; mv "$DEST" "$DEST.old"; fi
tools/make-install-dir.sh "$STAGE" --bare-metal $NA >/dev/null
if [ -z "$NA" ]; then         # what is shipped is whole: a part that could not be staged stops here (2026-12-18: three were silently left out)
    for d in MESA MIDI FFMPEG GLIDE PRINTER FREEDOS OSAGPU.SQF; do
        [ -e "$STAGE/boot/$d" ] || { echo "make-payload: boot/$d was not staged (its message is above) — or --no-assets" >&2; exit 1; }
    done
fi
rm -rf -- "${OUT:?}/grub"
mkdir -p "$OUT/EFI"
EMB=$STAGE/grub-embed.cfg
cat > "$EMB" <<'EOF'
if [ -f "$cmdpath/grub.cfg" ]; then
  configfile "$cmdpath/grub.cfg"
fi
EOF
# --modules: preloaded, so GRUB can name the partition it was started from at startup —
# without part_gpt + fat in the core image $cmdpath comes out EMPTY (measured 11-24: only
# «(hd0)», no partitions) and the grub.cfg next to the .EFI is never found.
grub-mkstandalone -O x86_64-efi --modules="part_gpt part_msdos fat" -o "$OUT/EFI/BOOTX64.EFI" "boot/grub/grub.cfg=$EMB"
echo "[payload] $DEST ($(du -sh "$OUT" | cut -f1))"

# OS Adapter's GRUB for a computer's EFI system partition (§own-grub · §mok-win): \EFI\OSAdapter\grubx64.efi, started by the
# firmware, by the payload's signed shim (Secure Boot) or by a Linux's GRUB that hands a machine over.
tools/make-own-grub.sh "$OUT/EFI/grubx64-sb.efi"
cp "$OUT/EFI/grubx64-sb.efi" "$OUT/GRUBX64.EFI"      # (the folder's own: a self-update brings it, and the appliance puts it on the ESP)
echo "[payload] $DEST/EFI/grubx64-sb.efi (our GRUB $(cat build/grub-osa/VERSION) — unsigned until make-release.sh)"
# §mok on a Windows-only computer: no other system's shim to borrow, so the payload carries one — Ubuntu's
# Microsoft-signed shim (shim-signed: «.signed.latest», what Ubuntu itself installs) and its MokManager (signed by
# Canonical, which that shim trusts).  The shim starts grubx64.efi next to it = grubx64-sb.efi (project-signed,
# trusted once the project MOK is enrolled).  DESIGN-INSTALL-LAYOUT.md §mok-win.
SHIMD=/usr/lib/shim
for f in shimx64.efi.signed.latest mmx64.efi; do
  [ -f "$SHIMD/$f" ] || { echo "make-payload: no $SHIMD/$f (shim-signed)" >&2; exit 1; }
done
cp "$SHIMD/shimx64.efi.signed.latest" "$OUT/EFI/SHIMX64.EFI"
cp "$SHIMD/mmx64.efi" "$OUT/EFI/MMX64.EFI"
# who signed it (its Authenticode signers' CA names): the installer checks the firmware db trusts one of them before it
# writes anything — a PC without the Microsoft «third-party» UEFI CA (Secured-core · only the 2023 CAs) would refuse it
# silently at the next start (DESIGN-INSTALL-LAYOUT.md §mok-win).  One name per line.
python3 - "$OUT/EFI/SHIMX64.EFI" > "$OUT/EFI/SHIMX64.CA" <<'PYCA'
import re, struct, sys
b = open(sys.argv[1], 'rb').read()
pe = struct.unpack_from('<I', b, 0x3c)[0]
off, sz = struct.unpack_from('<II', b, pe + 24 + 112 + 8 * 4)
names = sorted(set(m.decode('latin1') for m in re.findall(rb'Microsoft[ A-Za-z]*UEFI CA 20\d\d', b[off:off + sz])))
print('\n'.join(names))
PYCA
[ -s "$OUT/EFI/SHIMX64.CA" ] || { echo "make-payload: SHIMX64.EFI carries no Microsoft UEFI CA signature" >&2; exit 1; }
echo "[payload] $DEST/EFI/SHIMX64.EFI · MMX64.EFI (shim-signed $(dpkg-query -W -f '${Version}' shim-signed 2>/dev/null))"
mkdir -p "$DEST.old"
if command -v rsync >/dev/null; then rsync -a --checksum --delete "$OUT/" "$DEST.old/"      # (a changed file is a new one: hard links to the old stay as they were)
else rm -rf -- "$DEST.old"; cp -a "$OUT" "$DEST.old"; fi
chmod 755 "$DEST.old"; mv "$DEST.old" "$DEST"
