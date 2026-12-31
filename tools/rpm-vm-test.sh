#!/usr/bin/env bash
# tools/rpm-vm-test.sh — build the RPM on Fedora and try it there, in QEMU (DESIGN-INSTALL-LAYOUT.md 2 단계).
#
#   tools/rpm-vm-test.sh [DEST]   (DEST = the install folder to try; default /var/lib/os-adapter)
#
# Fedora 44's cloud image (build/vmtest/fedora.img —
#   https://dl.fedoraproject.org/pub/fedora/linux/releases/44/Cloud/x86_64/images/Fedora-Cloud-Base-Generic-44-1.7.x86_64.qcow2)
# · cloud-init: dnf install rpm-build · rpmbuild (installer/linux/os-adapter.spec over tools/make-deb.sh --tree) ·
# dnf install the rpm · osa-install volumes · install (create + grub-linux = grub2-mkconfig, BLS) · grep grub.cfg ·
# reinstall (the update path) · GRUB default = the Manager · power off; boot 2 = Fedora's GRUB → the Manager.
# The built RPM lands in build/rpm/.  Logs + shots: build/vmtest/rpm/.
set -euo pipefail
cd "$(dirname "$0")/.."
DEST=${1:-/var/lib/os-adapter}
V=build/vmtest
[ -f "$V/fedora.img" ] || { echo "rpm-vm-test: no $V/fedora.img (see the header)" >&2; exit 1; }
rm -rf -- build/vmtest/rpm build/rpmsrc
W=$V/rpm
mkdir -p "$W/seed" build/rpmsrc build/rpm
tools/make-deb.sh --tree build/rpmsrc/stage >/dev/null
sed "s/^Version:.*/Version:        $(tools/osa-version.sh)/" installer/linux/os-adapter.spec > build/rpmsrc/os-adapter.spec
truncate -s 512M "$W/xfer.ext4"
mkfs.ext4 -q -F -L OSARPM -d build/rpmsrc "$W/xfer.ext4"
qemu-img create -q -f qcow2 -b "$(realpath "$V/fedora.img")" -F qcow2 "$W/disk.qcow2" 12G
printf 'instance-id: osa-rpmtest\nlocal-hostname: osa-rpmtest\n' > "$W/seed/meta-data"
cat > "$W/seed/user-data" <<EOF
#cloud-config
write_files:
  - path: /root/rpmtest.sh
    permissions: '0755'
    content: |
      #!/bin/sh
      say() { echo "RPMTEST: \$*" > /dev/ttyS0; }
      run() { say "\\\$ \$*"; "\$@" > /tmp/out 2>&1; rc=\$?; sed 's/^/RPMTEST|  /' /tmp/out > /dev/ttyS0; say "rc=\$rc"; return \$rc; }
      mkdir -p /x && mount -L OSARPM /x
      run sh -c 'cat /etc/fedora-release; findmnt -no SOURCE,FSTYPE,FSROOT / /boot'
      dnf install -y -q rpm-build > /tmp/dnf.log 2>&1; say "dnf rpm-build rc=\$?"
      run rpmbuild -bb --define "_sourcedir /x" --define "_rpmdir /x/out" /x/os-adapter.spec || { say FAIL rpmbuild; poweroff; }
      run sh -c 'dnf install -y /x/out/x86_64/os-adapter-*.rpm'
      run osa-install volumes
      run osa-install install --payload /usr/share/os-adapter/payload --dest $DEST || { say "FAIL install"; sync; umount /x; poweroff; }
      run sh -c 'grep -n -A3 "OS Adapter install folder" /boot/grub2/grub.cfg; grep -c "menu_auto_hide\\|timeout_style=menu" /boot/grub2/grub.cfg'
      say "update path"
      run sh -c 'dnf reinstall -y /x/out/x86_64/os-adapter-*.rpm'
      sed -i 's/^GRUB_DEFAULT=.*/GRUB_DEFAULT="OS Adapter Manager"/' /etc/default/grub
      grep -q '^GRUB_DEFAULT' /etc/default/grub || echo 'GRUB_DEFAULT="OS Adapter Manager"' >> /etc/default/grub
      run grub2-mkconfig -o /boot/grub2/grub.cfg
      run grub2-editenv - unset saved_entry
      say OK
      sync; umount /x; poweroff
runcmd:
  - [ /root/rpmtest.sh ]
EOF
xorriso -as mkisofs -quiet -output "$W/seed.iso" -volid cidata -joliet -rock "$W/seed" 2>/dev/null
cp /usr/share/OVMF/OVMF_VARS_4M.fd "$W/vars.fd"
QEMU=(qemu-system-x86_64 -enable-kvm -cpu host -m 2G -smp 2
      -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd
      -drive if=pflash,format=raw,file="$W/vars.fd"
      -drive file="$W/disk.qcow2",if=virtio,format=qcow2,cache=unsafe -vga std -display none -no-reboot)
echo "[rpm-vm-test] boot 1"
timeout 1200 "${QEMU[@]}" -drive file="$W/seed.iso",media=cdrom -drive file="$W/xfer.ext4",if=virtio,format=raw,cache=unsafe \
    -serial file:"$W/boot1.log" -nic user,model=virtio-net-pci >/dev/null 2>&1 || true
tr -d '\r' < "$W/boot1.log" | grep -a '^RPMTEST' > "$W/rpmtest.log" || true
grep -v "RPMTEST|  \(Generating\|Adding boot\|Found \|done\|Warning: os-prober\)" "$W/rpmtest.log"
debugfs -R "rdump /out $(realpath build/rpm)" "$W/xfer.ext4" >/dev/null 2>&1 || true
grep -q '^RPMTEST: OK' "$W/rpmtest.log" || { echo "[rpm-vm-test] boot 1 FAILED" >&2; exit 1; }
echo "[rpm-vm-test] boot 2: Fedora's GRUB -> OS Adapter Manager"
"${QEMU[@]}" -serial file:"$W/boot2.log" -qmp unix:"$W/qmp.sock",server,nowait >/dev/null 2>&1 &
QPID=$!
# Fedora keeps its own entry as default (BLS · saved_entry): pick «OS Adapter Manager» by key — the
# menu is Fedora's entry, then ours (grub.cfg order) — and screendump the GRUB menu + the Manager.
python3 - "$W/qmp.sock" "$(realpath "$W")" <<'PY'
import json, socket, sys, time
for _ in range(100):
    try:
        s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); break
    except OSError: time.sleep(0.1)
f = s.makefile('rw')
def cmd(c):
    f.write(json.dumps(c) + "\n"); f.flush()
    while True:
        r = json.loads(f.readline())
        if "return" in r or "error" in r: return r
f.readline(); cmd({"execute": "qmp_capabilities"})
def key(k): cmd({"execute": "send-key", "arguments": {"keys": [{"type": "qcode", "data": k}]}}); time.sleep(0.3)
def shot(n): cmd({"execute": "screendump", "arguments": {"filename": sys.argv[2] + "/" + n + ".ppm"}})
time.sleep(7); key("down"); shot("menu")      # GRUB's menu (a key stops the countdown)
key("ret"); time.sleep(35); shot("shot")
cmd({"execute": "quit"})
PY
wait $QPID 2>/dev/null || true
for n in menu shot; do python3 -c "from PIL import Image; Image.open('$W/$n.ppm').save('$W/$n.png')"; done
echo "[rpm-vm-test] shots: $W/menu.png $W/shot.png"
