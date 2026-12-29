#!/usr/bin/env bash
# tools/boot-place-selftest.sh — §own-grub on this box, no root, no ESP: OSA_BOOTPLACE_TEST=DIR stands in for the mounted
# EFI system partition (DESIGN-INSTALL-LAYOUT.md §own-grub).  Checks what is written there: our GRUB · its grub.cfg · the
# names for the Linux's GRUB · a machine list changed · the self-update's swap · a newer GRUB · another install's place ·
# an install of 2026-12-17 (kernel on the ESP) brought over.  (Booting it: tools/own-grub-qemu-test.sh.)
set -euo pipefail
cd "$(dirname "$0")/.."
OI=$(realpath build/osa-install); W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
fail() { echo "PLACE: FAIL — $*"; exit 1; }; ok() { echo "PLACE: ok — $*"; }
I="$W/OS Adapter"; E=$W/esp/EFI/OSAdapter; T=$W/esp
mkdir -p "$W/esp/EFI/ubuntu" "$E" "$W/pay"; echo stays > "$W/esp/EFI/ubuntu/grub.cfg"
mk() { mkdir -p "$1/EFI"; head -c 900000 /dev/urandom > "$1/bzImage"; head -c 700000 /dev/urandom > "$1/initramfs.gz"
       head -c 300000 /dev/urandom > "$1/GRUBX64.EFI"; echo "$2" > "$1/VERSION"; }
mk "$W/pay" 1.0
"$OI" create --payload "$W/pay" --dest "$I" --bare-metal --vol-uuid 1111-2222 --vol-rel "/OS Adapter" >/dev/null
cp "$I/boot/bzImage" "$W/k0"
sync1() { OSA_BOOTPLACE_TEST=$T "$OI" boot-place-sync --dir "$I"; }
sync1; [ ! -e "$E/grub.cfg" ] && ok "no ESP recorded = nothing written" || fail "wrote unasked"
printf '[boot]\nvolume = 7E57-0001\n' > "$I/manager/BOOTESP.INI"; sync1
cmp "$W/pay/GRUBX64.EFI" "$E/grubx64.efi" && ok "our GRUB" || fail grub
cmp "$W/k0" "$I/boot/bzImage" && [ -z "$(ls "$E" | grep -E 'bzImage|initramfs')" ] && ok "the kernel stays in the folder" || fail kernel
[ "$(stat -c %s "$E/next.env")" = 1024 ] && [ -z "$(grub-editenv "$E/next.env" list)" ] && ok "hand-over file" || fail next
grep -q '^  osa_start "OS Adapter Manager"$' "$E/menu.cfg" && ! grep -qE 'osa_root|bzImage' "$E/menu.cfg" && ok "the Linux's menu reads nothing of the folder" || fail menu
grep -q '1111-2222' "$E/grub.cfg" && grep -q 'osa_dir="/OS Adapter"' "$E/grub.cfg" && ok "our grub.cfg finds the folder" || fail cfg
grub-script-check "$E/menu.cfg" && grub-script-check "$E/grub.cfg" && ok "GRUB syntax" || fail syntax
S() { (cd "$E" && stat -c '%n %Y %i' *); }
S0=$(S); sync1; [ "$S0" = "$(S)" ] && ok "nothing changed = nothing written" || fail rewrite
mkdir -p "$I/machines/95 Games"; "$OI" grub-cfg --dest "$I" --bare-metal; sync1
grep -q '^  osa_start "95 Games"$' "$E/menu.cfg" && [ -f "$E/menu.prev" ] && ok "a new machine is in the menu" || fail machine
# the self-update's swap: the previous version's entry · the new version's GRUB
stage() { mk "$I/boot.new" "$1"; cp -r "$I/boot/grub" "$I/boot.new/"; echo "$1" > "$I/boot.new/.staged"; }
grep -q 'previous version' "$E/menu.cfg" && fail "previous version too early"
stage 1.1; [ "$(OSA_BOOTPLACE_TEST=$T "$OI" update-swap --dir "$I")" = 1.1 ] || fail swap
grep -q 'osa_start "OS Adapter Manager (previous version)"' "$E/menu.cfg" && cmp "$I/boot/GRUBX64.EFI" "$E/grubx64.efi" && ok "swap: previous version · new GRUB" || fail "after swap"
grub-script-check "$E/menu.cfg" || fail syntax2
# no ESP: the update goes on all the same — the kernel is the folder's
stage 1.2; mv "$W/esp" "$W/gone"; [ "$(OSA_BOOTPLACE_TEST=$T "$OI" update-swap --dir "$I" 2>/dev/null)" = 1.2 ] && ok "no ESP: updated" || fail "update needs the ESP"
mv "$W/gone" "$W/esp"; sync1; cmp "$I/boot/GRUBX64.EFI" "$E/grubx64.efi" && ok "the ESP follows later" || fail later
# a folder without its own GRUB (before 2026-12-18): the one on the ESP stays, the menu follows
mv "$I/boot/GRUBX64.EFI" "$W/g"; mkdir "$I/machines/Zed"; "$OI" grub-cfg --dest "$I" --bare-metal; sync1
cmp "$W/g" "$E/grubx64.efi" && grep -q "osa_start \"Zed\"" "$E/menu.cfg" && ok "no GRUB in the folder: the ESP keeps its own" || fail "no GRUB in the folder"
mv "$W/g" "$I/boot/GRUBX64.EFI"
# a 2026-12-17 install: the kernel and the old menu on the ESP
h() { sha512sum "$1" | cut -c1-12; }
KN=bzImage-$(h "$I/boot/bzImage"); IN=initramfs-$(h "$I/boot/initramfs.gz").gz; cp "$I/boot/bzImage" "$W/k1"
mv "$I/boot/bzImage" "$E/$KN"; mv "$I/boot/initramfs.gz" "$E/$IN"; printf '%s\n%s\n' "$KN" "$IN" > "$I/boot/KERNEL"
mv "$I/manager/BOOTESP.INI" "$I/manager/BOOTPLACE.INI"; rm "$E/next.env"; sync1
cmp "$W/k1" "$I/boot/bzImage" && [ ! -e "$I/boot/KERNEL" ] && [ ! -e "$E/$KN" ] && [ ! -e "$E/$IN" ] && [ -f "$I/manager/BOOTESP.INI" ] &&
    [ ! -e "$I/manager/BOOTPLACE.INI" ] && [ -f "$E/next.env" ] && ok "a 2026-12-17 install: the kernel is back in the folder" || fail "migration: $(ls "$E" "$I/boot")"
# the same with a damaged kernel on the ESP: nothing is deleted
mv "$I/boot/bzImage" "$E/$KN"; mv "$I/boot/initramfs.gz" "$E/$IN"; printf '%s\n%s\n' "$KN" "$IN" > "$I/boot/KERNEL"; echo x >> "$E/$KN"
sync1 >"$W/e" && fail "a damaged kernel was taken" || { [ -e "$E/$KN" ] && [ -e "$E/$IN" ] && ok "damaged: left alone ($(cat "$W/e"))" || fail "deleted"; }
truncate -s -2 "$E/$KN"; sync1; cmp "$W/k1" "$I/boot/bzImage" || fail "repair"
# another install took the place over
sed -i 's/^# install .*/# install someone-else/' "$E/grub.cfg" "$E/menu.cfg"; S0=$(S); sync1 >"$W/e" && fail "took over" || { [ "$S0" = "$(S)" ] && ok "another install's: $(cat "$W/e")" || fail other; }
[ "$(cat "$W/esp/EFI/ubuntu/grub.cfg")" = stays ] && [ "$(ls "$W/esp/EFI" | wc -l)" = 2 ] && ok "other folders untouched" || fail others
echo "PLACE: OK"
