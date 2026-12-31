#!/usr/bin/env bash
# tools/deb-vm-test.sh — the Linux package on a real Ubuntu, in QEMU (DESIGN-INSTALL-LAYOUT.md 2 단계).
#
#   tools/deb-vm-test.sh [DEB]      (default build/os-adapter_<V>-1_amd64.deb; tools/make-deb.sh — WITHOUT --manager: the server
#                                    image has no SDL2 · GLES, dpkg would leave the package unconfigured)
#
# Ubuntu 24.04's cloud image (build/vmtest/noble.img — download it once:
#   curl -L -o build/vmtest/noble.img https://cloud-images.ubuntu.com/noble/current/noble-server-cloudimg-amd64.img)
# on a throwaway overlay, UEFI (OVMF).  cloud-init runs the test on the first boot:
#   dpkg -i the package · osa-install create (/data/OSA on a second disk) ·
#   osa-install grub-linux (the real update-grub) · grep grub.cfg · dpkg -i again (the update path: the
#   package is the bundle — boot/ stays as the self-update left it, VERSION V.99 + a STALE file survive ·
#   «create» from the older package refuses that newer folder) · GRUB_DEFAULT = «OS Adapter Manager» · power off.
# The second boot (§own-grub): the install folder is on a SATA disk the firmware leaves OFF (q35 · AHCI · bootindex on the main
# disk, as the quick boot of a real PC, 2026-12-17) — our GRUB on the ESP starts it.  VIA=grub (default): Ubuntu's own signed
# GRUB, «95 Games» chosen in its menu; VIA=firmware: the install is --grub-menu no, and the firmware's «OS Adapter» entry is
# started.  A screendump after a while must be that machine / the Manager.  VIA=both runs the two at once (build/vmtest/run-*).
set -euo pipefail
cd "$(dirname "$0")/.."
DEB=${1:-build/os-adapter_$(tools/osa-version.sh)-1_amd64.deb}
VIA=${VIA:-grub}
if [ "$VIA" = both ]; then
    mkdir -p build/vmtest
    VIA=grub "$0" "$DEB" > build/vmtest/grub.out 2>&1 & A=$!
    VIA=firmware "$0" "$DEB" > build/vmtest/firmware.out 2>&1 & B=$!
    r=0; wait $A || r=1; wait $B || r=1
    for v in grub firmware; do echo "== VIA=$v"; grep -aE 'FAIL|^\[deb-vm-test\]|^DEBTEST: [a-z-]+:' build/vmtest/$v.out || true; done
    exit $r
fi
case "$VIA" in grub) MENU=yes ;; firmware) MENU=no ;; *) echo "deb-vm-test: VIA=$VIA?" >&2; exit 2 ;; esac
V=build/vmtest
[ -f "$V/noble.img" ] || { echo "deb-vm-test: no $V/noble.img (see the header)" >&2; exit 1; }
[ -f "$DEB" ] || { echo "deb-vm-test: no $DEB (tools/make-deb.sh)" >&2; exit 1; }
W=$V/run-$VIA
if [ -z "${AGAIN:-}" ]; then                # AGAIN=1: only boot 2, on what the last run installed
rm -rf -- "build/vmtest/run-$VIA"
mkdir -p "$W/seed" "$W/debfs"

qemu-img create -q -f qcow2 -b "$(realpath "$V/noble.img")" -F qcow2 "$W/disk.qcow2" 12G
cp "$DEB" "$W/debfs/os-adapter.deb"
truncate -s 1G "$W/deb.ext4"
mkfs.ext4 -q -F -L OSADEB -d "$W/debfs" "$W/deb.ext4"
truncate -s 2G "$W/data.ext4"
mkfs.ext4 -q -F -L OSADATA "$W/data.ext4"

cat > "$W/seed/meta-data" <<'EOF'
instance-id: osa-debtest
local-hostname: osa-debtest
EOF
cat > "$W/seed/user-data" <<'EOF'
#cloud-config
password: osa
chpasswd: { expire: false }
write_files:
  - path: /root/debtest.sh
    permissions: '0755'
    content: |
      #!/bin/sh
      say() { echo "DEBTEST: $*" > /dev/ttyS0; }
      run() { say "\$ $*"; "$@" > /tmp/out 2>&1; rc=$?; sed 's/^/DEBTEST|  /' /tmp/out > /dev/ttyS0; say "rc=$rc"; return $rc; }
      mkdir -p /mnt/deb && mount -L OSADEB /mnt/deb
      mkdir -p /data && mount -L OSADATA /data || { say FAIL data; poweroff; }
      run dpkg -i /mnt/deb/os-adapter.deb || { say FAIL dpkg; poweroff; }
      run osa-install volumes
      # §owner: as the wizard's pkexec / a «sudo osa-install» — the folder goes to that user (ubuntu, 1000)
      run env SUDO_UID=1000 osa-install create --payload /usr/share/os-adapter/payload --dest /data/OSA --bare-metal || { say FAIL create; poweroff; }
      run stat -c '%U:%G %n' /data/OSA /data/OSA/boot/VERSION /data/OSA/machines
      [ "$(stat -c %u /data/OSA/boot/VERSION)" = 1000 ] && say "owner: the installing user" || say "FAIL owner"
      ORD0=$(efibootmgr | sed -n 's/^BootOrder: //p')
      mkdir -p "/data/OSA/machines/95 Games"; osa-install grub-cfg --dest /data/OSA --bare-metal
      run osa-install grub-linux --dest /data/OSA --grub-menu @MENU@ || { say FAIL grub; poweroff; }
      run cat /etc/default/os-adapter
      E=/boot/efi/EFI/OSAdapter
      run sh -c "ls -la /data/OSA/boot $E; cat $E/menu.cfg; df -h /boot/efi"
      [ -f /data/OSA/boot/bzImage ] && ! ls $E | grep -q bzImage && cmp /usr/share/os-adapter/payload/GRUBX64.EFI $E/grubx64.efi &&
          grep -q 'osa_start "95 Games"' $E/menu.cfg && say "own-grub: our GRUB + the names on the ESP, the kernel in the folder" || say "FAIL own-grub"
      inmenu() { grep -q "OSAdapter/menu.cfg" /boot/grub/grub.cfg && echo yes || echo no; }
      [ "$(inmenu)" = @MENU@ ] && say "menu: in Ubuntu's GRUB = @MENU@" || say "FAIL menu"
      # §boot-names: a change by the user (no root) — the service takes the names over, and nothing else of the folder
      F=/run/os-adapter/boot-names; names() { sed -n 's/^menuentry "\(.*\)" {$/\1/p' $E/menu.cfg | tr '\n' ','; }
      until_names() { for _ in $(seq 50); do [ "$(names)" = "$1" ] && return 0; sleep 0.1; done; return 1; }
      cp /data/OSA/boot/GRUBX64.EFI /root/g; echo tampered > /data/OSA/boot/GRUBX64.EFI
      cat > /tmp/u.sh <<'U'
      cd /data/OSA && mkdir machines/Alpha && printf '95 Games\nAlpha\n' > manager/MACHINES.LST && osa-install grub-cfg --dest /data/OSA --bare-metal && printf '\n' > /run/os-adapter/boot-names
      U
      run su ubuntu -s /bin/sh /tmp/u.sh
      until_names "95 Games,Alpha,OS Adapter Manager," && say "boot-names: a new machine, by the user" || say "FAIL boot-names new «$(names)»"
      run su ubuntu -s /bin/sh -c "printf 'Alpha\n95 Games\n' > /data/OSA/manager/MACHINES.LST; osa-install grub-cfg --dest /data/OSA --bare-metal; printf x > $F"
      until_names "Alpha,95 Games,OS Adapter Manager," && say "boot-names: the user's order" || say "FAIL boot-names order «$(names)»"
      cmp /root/g $E/grubx64.efi && say "boot-names: only the names" || say "FAIL boot-names took the folder's GRUB"
      # thirty changes one after another: the last one is what the menu says
      su ubuntu -s /bin/sh -c "for i in \$(seq 30); do mkdir /data/OSA/machines/m\$i; osa-install grub-cfg --dest /data/OSA --bare-metal; echo > $F; rmdir /data/OSA/machines/m\$i; done; osa-install grub-cfg --dest /data/OSA --bare-metal; echo > $F"
      until_names "Alpha,95 Games,OS Adapter Manager," && say "boot-names: many in a row, the last one counts" || say "FAIL boot-names burst «$(names)»"
      run systemctl --no-pager status os-adapter-boot.socket || say "FAIL boot-names socket"
      systemctl show -p Wants sockets.target | grep -q os-adapter-boot.socket && say "boot-names: listens after every start" || say "FAIL boot-names not wanted"
      run journalctl --no-pager -u os-adapter-boot.service -n 6
      cp /root/g /data/OSA/boot/GRUBX64.EFI; rmdir /data/OSA/machines/Alpha; rm /data/OSA/manager/MACHINES.LST; osa-install grub-cfg --dest /data/OSA --bare-metal; echo > $F
      until_names "95 Games,OS Adapter Manager," || say "FAIL boot-names back"
      # §boot-name: «OS Adapter» in the firmware's boot menu, last in the order — what was there keeps its place
      run efibootmgr
      run cat /boot/efi/EFI/OSAdapter/grub.cfg
      N=$(efibootmgr | sed -n 's/^Boot\([0-9A-F]*\)\* OS Adapter.*/\1/p')
      case "$N:$(efibootmgr | sed -n 's/^BootOrder: //p')" in
          ????:"$ORD0,$N") say "boot-name: Boot$N, last" ;; *) say "FAIL boot-name «$N» was $ORD0" ;; esac
      run sh -c 'grep -n -A12 "30_os-adapter" /boot/grub/grub.cfg'
      run ls -la /data/OSA /data/OSA/boot /data/OSA/boot/grub
      say "an install of 2026-12-17 (its kernel on the ESP): the package upgrade brings it over"
      B=/data/OSA/boot; K0=$(sha512sum < $B/bzImage)
      KN=bzImage-$(sha512sum $B/bzImage | cut -c1-12); IN=initramfs-$(sha512sum $B/initramfs.gz | cut -c1-12).gz
      cp $B/bzImage $E/$KN && cp $B/initramfs.gz $E/$IN && rm $B/bzImage $B/initramfs.gz $E/next.env
      printf '%s\n%s\n' $KN $IN > $B/KERNEL; mv /data/OSA/manager/BOOTESP.INI /data/OSA/manager/BOOTPLACE.INI; echo old > $E/grubx64.efi
      run dpkg -i /mnt/deb/os-adapter.deb
      [ "$(sha512sum < $B/bzImage)" = "$K0" ] && [ -f $B/initramfs.gz ] && [ ! -e $B/KERNEL ] && ! ls $E | grep -q 'bzImage\|initramfs' && [ -f $E/next.env ] &&
          cmp /usr/share/os-adapter/payload/GRUBX64.EFI $E/grubx64.efi && [ "$(efibootmgr | sed -n 's/^BootOrder: //p')" = "$ORD0,$N" ] &&
          say "own-grub: 2026-12-17 install brought over, the order as before" || say "FAIL migration"
      say "update path"
      touch /data/OSA/boot/STALE
      V0=$(cat /data/OSA/boot/VERSION); echo $V0.99 > /data/OSA/boot/VERSION   # as if it self-updated
      run dpkg -i /mnt/deb/os-adapter.deb
      run sh -c 'ls /data/OSA/boot; grep -c menuentry /data/OSA/boot/grub/machines.cfg'
      [ -e /data/OSA/boot/STALE ] && [ "$(cat /data/OSA/boot/VERSION)" = $V0.99 ] &&
          say "bundle only: boot/ untouched" || say "FAIL the upgrade touched boot/"
      run osa-install create --payload /usr/share/os-adapter/payload --dest /data/OSA --bare-metal &&
          say "FAIL an older create replaced a newer folder"
      echo "$V0" > /data/OSA/boot/VERSION; rm -f /data/OSA/boot/STALE
      [ "$(inmenu)" = @MENU@ ] && say "menu: kept by the upgrade" || say "FAIL menu after the upgrade"
      say "polkit"
      run pkaction --action-id org.os-adapter.install --verbose
      say "remove (postrm): the GRUB block goes, the install folder stays"
      [ "$(efibootmgr | grep -c 'OS Adapter')" = 1 ] && say "boot-name: one entry after the upgrade" || say "FAIL boot-name doubled"
      run dpkg -r os-adapter
      [ "$(efibootmgr | sed -n 's/^BootOrder: //p')" = "$ORD0" ] && ! efibootmgr | grep -q 'OS Adapter' && [ ! -e /boot/efi/EFI/OSAdapter ] &&
          say "boot-name: removed, the order as before" || say "FAIL boot-name left over"
      [ ! -e /run/os-adapter/boot-names ] && ! systemctl cat os-adapter-boot.socket >/dev/null 2>&1 && say "boot-names: the service is gone" || say "FAIL boot-names left over"
      [ -f /data/OSA/boot/bzImage ] && [ -f /data/OSA/boot/initramfs.gz ] && [ "$(inmenu)" = no ] &&
          say "removed: the folder is whole, Ubuntu's menu is clean" || say "FAIL remove"
      run sh -c 'grep -c "OS Adapter install folder" /boot/grub/grub.cfg; ls /data/OSA; ls /etc/default/os-adapter'   # 0: the conffile stays, empty
      say "install again: postinst finds the folder (conf kept on remove) and puts the block back"
      run dpkg -i /mnt/deb/os-adapter.deb
      run sh -c 'grep -c "OS Adapter install folder" /boot/grub/grub.cfg'
      say "purge: the conf goes too"
      run dpkg -P os-adapter
      run sh -c 'ls /etc/default/os-adapter /etc/grub.d/30_os-adapter; grep -c "30_os-adapter" /boot/grub/grub.cfg; ls /data/OSA'
      say "install + set up again for boot 2"
      run dpkg -i /mnt/deb/os-adapter.deb
      run osa-install grub-linux --dest /data/OSA --grub-menu @MENU@
      [ @MENU@ = no ] || { printf 'GRUB_TIMEOUT=20\nGRUB_TIMEOUT_STYLE=menu\n' > /etc/default/grub.d/99-osatest.cfg; run update-grub; }
      [ @MENU@ = yes ] || { rm -r "/data/OSA/machines/95 Games"; osa-install grub-cfg --dest /data/OSA --bare-metal; osa-install boot-place-sync --dir /data/OSA; }
      # §ins-move: to the system's volume and back — boot 2 starts what was moved
      run osa-install move --payload /usr/share/os-adapter/payload --from /data/OSA --dest /var/lib/os-adapter && [ "$(inmenu)" = @MENU@ ] && grep -q /var/lib/os-adapter /etc/default/os-adapter && run osa-install move-forget --dest /data/OSA &&
          run osa-install move --payload /usr/share/os-adapter/payload --from /var/lib/os-adapter --dest /data/OSA && [ "$(inmenu)" = @MENU@ ] && [ -e /var/lib/os-adapter/OSADAPTER.OLD ] && say "move: there and back" || say "FAIL move"
      @VIA@
      say OK
      sync; poweroff
runcmd:
  - [ /root/debtest.sh ]
EOF
if [ "$VIA" = firmware ]; then   # boot 2 = the firmware's «OS Adapter» entry (§boot-name), not Ubuntu's GRUB
    sed -i 's|@VIA@|run sh -c '"'"'efibootmgr -n $(efibootmgr \| sed -n "s/^Boot\\([0-9A-F]*\\)\\* OS Adapter.*/\\1/p")'"'"'|' "$W/seed/user-data"
else sed -i '/@VIA@/d' "$W/seed/user-data"; fi
sed -i "s/@MENU@/$MENU/g" "$W/seed/user-data"
xorriso -as mkisofs -quiet -output "$W/seed.iso" -volid cidata -joliet -rock "$W/seed" 2>/dev/null

cp /usr/share/OVMF/OVMF_VARS_4M.fd "$W/vars.fd"
fi
QEMU=(qemu-system-x86_64 -enable-kvm -cpu host -M q35 -m 2G -smp 2
      -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd
      -drive if=pflash,format=raw,file="$W/vars.fd"
      -drive file="$W/disk.qcow2",if=none,id=d0,format=qcow2,cache=unsafe -device virtio-blk-pci,drive=d0,bootindex=0
      -vga std -display none -no-reboot)

if [ -z "${AGAIN:-}" ]; then
echo "[deb-vm-test] boot 1: cloud-init installs and sets up (a few minutes)"
timeout 900 "${QEMU[@]}" -drive file="$W/seed.iso",media=cdrom -drive file="$W/deb.ext4",if=virtio,format=raw,cache=unsafe \
    -drive file="$W/data.ext4",if=virtio,format=raw,cache=unsafe \
    -serial file:"$W/boot1.log" -nic user,model=virtio-net-pci >/dev/null 2>&1 || true
tr -d '\r' < "$W/boot1.log" | grep -a '^DEBTEST' > "$W/debtest.log" || true
cat "$W/debtest.log"
grep -q '^DEBTEST: OK' "$W/debtest.log" || { echo "[deb-vm-test] boot 1 FAILED ($W/boot1.log)" >&2; exit 1; }
fi

echo "[deb-vm-test] boot 2 (VIA=$VIA): the install folder is on a SATA disk the firmware left off"
"${QEMU[@]}" -device ahci,id=a1 -drive file="$W/data.ext4",if=none,id=data,format=raw,cache=unsafe -device ide-hd,drive=data,bus=a1.0 -serial file:"$W/boot2.log" -qmp unix:"$W/qmp.sock",server,nowait >/dev/null 2>&1 &
QPID=$!
qmp() { python3 - "$W/qmp.sock" "$1" <<'PY'
import json, socket, sys
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); f = s.makefile('rw')
f.readline(); f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n"); f.flush(); f.readline()
f.write(sys.argv[2] + "\n"); f.flush(); print(f.readline().strip())
PY
}
rm -f "$W"/shot-*.ppm "$W"/shot-*.png
for t in 5 10 20 35; do
    sleep $(( t - ${prev:-0} )); prev=$t
    if [ $t = 10 ] && [ "$VIA" = grub ]; then     # as the user: Ubuntu · Advanced options · ▶ 95 Games (shot-5 = that menu)
        for k in down down ret; do qmp "{\"execute\":\"send-key\",\"arguments\":{\"keys\":[{\"type\":\"qcode\",\"data\":\"$k\"}]}}" >/dev/null; sleep 0.4; done
    fi
    qmp "{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"$(realpath "$W")/shot-$t.ppm\"}}" >/dev/null || true
done
if [ "$VIA" = grub ]; then                # the machine chosen in Ubuntu's menu was started: its folder has that start's files
    qmp '{"execute":"quit"}' >/dev/null 2>&1 || kill $QPID; wait $QPID 2>/dev/null || true
    made=$(debugfs -R 'ls "/OSA/machines/95 Games"' "$W/data.ext4" 2>/dev/null | tr -s ' \n' ' ')
    case "$made" in *[A-Za-z]*) echo "[deb-vm-test] own-grub: «95 Games» was started ($made)" ;;
        *) echo "[deb-vm-test] FAIL own-grub: no sign of «95 Games»" >&2; exit 1 ;; esac
else
    # §owner — Power Off from the Manager (P): appliance-init gives back what the appliance wrote as root
    qmp '{"execute":"send-key","arguments":{"keys":[{"type":"qcode","data":"p"}]}}' >/dev/null 2>&1 || true
    for _ in $(seq 30); do kill -0 $QPID 2>/dev/null || break; sleep 1; done
    kill -0 $QPID 2>/dev/null && { echo "[deb-vm-test] FAIL: the Manager did not power off"; qmp '{"execute":"quit"}' >/dev/null 2>&1 || kill $QPID; }
    wait $QPID 2>/dev/null || true
    _root=$(for d in /OSA /OSA/boot /OSA/manager; do debugfs -R "ls -l $d" "$W/data.ext4" 2>/dev/null; done |
            awk '$1 ~ /^[0-9]+$/ && $NF != "." && $NF != ".." && $4 == 0 {print $NF}' | tr '\n' ' ')
    [ -z "$_root" ] && echo "[deb-vm-test] owner: nothing root-owned left in the install folder after Power Off" ||
        { echo "[deb-vm-test] FAIL owner: root-owned after Power Off: $_root" >&2; exit 1; }
fi
for f in "$W"/shot-*.ppm; do python3 -c "from PIL import Image; Image.open('$f').save('${f%.ppm}.png')"; done
echo "[deb-vm-test] shots: $(ls "$W"/shot-*.png | tr '\n' ' ')"
