#!/usr/bin/env bash
# tools/own-grub-qemu-test.sh — §own-grub booted (QEMU + OVMF, all cases at once, about half a minute): Ubuntu's SIGNED GRUB
# with the entries osa-install writes → OS Adapter's GRUB → a SATA disk the firmware left off → our kernel.  The install folder
# and everything on the ESP are osa-install's own output; only a serial console is added.  Needs build/osa-install ·
# build/grub-osa · the appliance kernel · grub-efi-amd64-signed (or HOSTGRUB=FILE).  Logs: build/own-grub-test/.
set -euo pipefail
cd "$(dirname "$0")/.."
W=$(realpath -m build/own-grub-test); OI=$(realpath build/osa-install); HG=${HOSTGRUB:-/usr/lib/grub/x86_64-efi-signed/grubx64.efi.signed}
[ -f "$HG" ] || { echo "own-grub-test: no $HG" >&2; exit 1; }
rm -rf -- build/own-grub-test; mkdir -p "$W/pay/EFI" "$W/vol" "$W/esp/EFI/OSAdapter" "$W/esp/EFI/ubuntu" "$W/esp/EFI/BOOT" "$W/bin"
ln build/appliance-bzImage "$W/pay/bzImage" 2>/dev/null || cp build/appliance-bzImage "$W/pay/bzImage"
cp build/appliance-initramfs.gz "$W/pay/initramfs.gz"; echo 1.0 > "$W/pay/VERSION"; tools/make-own-grub.sh "$W/pay/GRUBX64.EFI"
VU=0a5ada97-0000-4000-8000-000000000001; I="$W/vol/OS Adapter"; EU=7E57-0001
"$OI" create --payload "$W/pay" --dest "$I" --vol-uuid $VU --vol-rel "/OS Adapter" >/dev/null
mkdir -p "$I/machines/95 Games" "$I/machines/게임 PC" "$I/machines/Alpha"; "$OI" grub-cfg --dest "$I" --kernel-args loglevel=7
printf '[boot]\nvolume = %s\n' $EU > "$I/manager/BOOTESP.INI"; OSA_BOOTPLACE_TEST=$W/esp "$OI" boot-place-sync --dir "$I"
cp "$HG" "$W/esp/EFI/ubuntu/grubx64.efi"
# the Linux's grub.cfg: what update-grub gets from our script
printf "OSA_INSTALL_DIR='/x'\nOSA_VOL_UUID='%s'\nOSA_VOL_REL='/OS Adapter'\nOSA_BOOT_UUID='%s'\nOSA_GRUB_MENU='yes'\n" $VU $EU > "$W/conf"
ln -sf "$OI" "$W/bin/osa-install"; "$OI" grubd-script | sed "s#^CONF=.*#CONF=$W/conf#" > "$W/30"; PATH="$W/bin:$PATH" sh "$W/30" > "$W/entries" 2>/dev/null
SER='serial --unit=0 --speed=115200\nterminal_output serial console\n'
sed -i "1s/^/$SER/" "$W/esp/EFI/OSAdapter/grub.cfg"
truncate -s 100M "$W/vol.raw"; mkfs.ext4 -q -F -U $VU -d "$W/vol" "$W/vol.raw"
rm -rf "$W/vol/OS Adapter/machines/Alpha"; "$OI" grub-cfg --dest "$I" --kernel-args loglevel=7; truncate -s 100M "$W/vol-noalpha.raw"; mkfs.ext4 -q -F -U $VU -d "$W/vol" "$W/vol-noalpha.raw"
# case: name · who the firmware starts · the menu entry · SATA off|on|none · volume
run() { run1 "$@"        # OVMF itself can stop before it starts anything (2 of 21 starts, 2026-12-18): said, once more
    grep -aq 'BdsDxe: starting' "$W/$1/ser" || { echo "OWNGRUB: note — $1: the VM's firmware started nothing; again"; rm -rf -- "${W:?}/$1"; run1 "$@"; }; }
run1() { local n=$1 first=$2 pick=$3 sata=$4 vol=$5 d="$W/$1" bi="" dsk=(); mkdir -p "$d"
    truncate -s 100M "$d/esp"; printf 'label: gpt\nstart=2048,type=uefi\n' | sfdisk -q "$d/esp"; mkfs.vfat -F 32 -i 7E570001 --offset 2048 "$d/esp" 100000 >/dev/null 2>&1
    { printf "$SER"; echo 'set timeout=0'; cat "$W/entries"; echo "set default=\"$pick\""; echo 'set timeout=0'; } > "$d/host.cfg"
    mcopy -s -i "$d/esp@@1M" "$W/esp/EFI" ::/ ; mcopy -o -i "$d/esp@@1M" "$d/host.cfg" ::/EFI/ubuntu/grub.cfg
    mcopy -i "$d/esp@@1M" "$W/esp/EFI/$first/grubx64.efi" ::/EFI/BOOT/BOOTX64.EFI
    [ "$first" = ubuntu ] || mcopy -i "$d/esp@@1M" "$W/esp/EFI/OSAdapter/grub.cfg" ::/EFI/BOOT/grub.cfg
    cp /usr/share/OVMF/OVMF_VARS_4M.fd "$d/vars"; [ "$sata" = off ] && bi=,bootindex=0
    [ "$sata" = none ] || { cp "$vol" "$d/vol"; dsk=(-drive if=none,id=y,format=raw,file="$d/vol" -device ide-hd,drive=y,bus=a1.0); }
    timeout 60 qemu-system-x86_64 -enable-kvm -cpu host -M q35 -m 1024 -display none -vga std -nic none -no-reboot -serial file:"$d/ser" \
        -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file="$d/vars" \
        -drive if=none,id=e,format=raw,file="$d/esp" -device nvme,drive=e,serial=esp$bi -device ahci,id=a1 "${dsk[@]}" >/dev/null 2>&1 & local q=$!
    for _ in $(seq 100); do sleep .2; grep -aqE 'Command line:|Kernel panic' "$d/ser" 2>/dev/null && break; [ "$sata" = none ] && grep -aq 'was not found' "$d/ser" 2>/dev/null && break; done
    sleep .5; kill $q 2>/dev/null; wait $q 2>/dev/null || true; }
run digit  ubuntu "95 Games" off "$W/vol.raw" & run korean ubuntu "게임 PC" off "$W/vol.raw" & run mgr ubuntu "OS Adapter Manager" off "$W/vol.raw" &
run on ubuntu "95 Games" on "$W/vol.raw" & run gone ubuntu "Alpha" off "$W/vol-noalpha.raw" & run direct OSAdapter - off "$W/vol.raw" & run nodisk ubuntu "95 Games" none - & wait
bad=0; chk() { if eval "$2"; then echo "OWNGRUB: ok — $1"; else echo "OWNGRUB: FAIL — $1 ($W)"; bad=1; fi; }
cl() { grep -a -m1 -o 'Command line:.*' "$W/$1/ser" | tr -d '\r' || true; }
left() { mcopy -o -i "$W/$1/esp@@1M" ::/EFI/OSAdapter/next.env "$W/$1/next" && grub-editenv "$W/$1/next" list | sed "s/^osa_next=$//"; }
menu() { grep -aq 'Firmware settings' "$W/$1/ser"; }                        # our GRUB drew its menu
chk "a name that starts with a digit"        '[[ $(cl digit)  == *"osa.machine=95 Games"* ]] && ! menu digit'
chk "a Korean name"                          '[[ $(cl korean) == *"osa.machine=게임 PC"* ]] && ! menu korean'
chk "the Manager"                            '[[ $(cl mgr)    == *"osa.vol="* && $(cl mgr) != *osa.machine* ]] && ! menu mgr'
chk "no error message on the way"            '! grep -aq "no such device" "$W/digit/ser"'
chk "SATA on already"                        '[[ $(cl on)     == *"osa.machine=95 Games"* ]] && ! menu on'
chk "the name is used up"                    '[ -z "$(left digit)$(left korean)$(left mgr)$(left on)$(left gone)" ]'
chk "a machine that is gone: our menu shows" 'menu gone'
chk "from the firmware: our menu, then the first entry" 'menu direct && [[ $(cl direct) == *"osa.machine=95 Games"* ]]'
chk "no disk: told, not stuck"               'grep -aq "was not found" "$W/nodisk/ser"'
[ $bad = 0 ] && echo "OWNGRUB: OK"; exit $bad
