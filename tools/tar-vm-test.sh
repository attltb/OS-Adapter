#!/usr/bin/env bash
# tools/tar-vm-test.sh — the Linux tar bundle on a real Ubuntu, in QEMU (DESIGN-INSTALL-LAYOUT.md 2 단계).
#
#   tools/tar-vm-test.sh [TARBALL]   (default build/os-adapter-$(tools/osa-version.sh)-linux-x86_64.tar.gz; tools/make-tarball.sh)
#
# One boot (tools/deb-vm-test.sh's image): unpack · sudo ./install.sh · osa-install create + grub-linux ·
# grep grub.cfg · ./install.sh again (the update path) · ./uninstall.sh · nothing of ours left but the
# install folder.  Log: build/vmtest/tar/tartest.log.
set -euo pipefail
cd "$(dirname "$0")/.."
TB=${1:-build/os-adapter-$(tools/osa-version.sh)-linux-x86_64.tar.gz}
V=build/vmtest
[ -f "$V/noble.img" ] && [ -f "$TB" ] || { echo "tar-vm-test: need $V/noble.img and $TB" >&2; exit 1; }
rm -rf -- build/vmtest/tar
W=$V/tar
mkdir -p "$W/seed" "$W/fs"
cp "$TB" "$W/fs/osa.tar.gz"
truncate -s 1G "$W/xfer.ext4"
mkfs.ext4 -q -F -L OSATAR -d "$W/fs" "$W/xfer.ext4"
qemu-img create -q -f qcow2 -b "$(realpath "$V/noble.img")" -F qcow2 "$W/disk.qcow2" 12G
printf 'instance-id: osa-tartest\nlocal-hostname: osa-tartest\n' > "$W/seed/meta-data"
cat > "$W/seed/user-data" <<'EOF'
#cloud-config
write_files:
  - path: /root/tartest.sh
    permissions: '0755'
    content: |
      #!/bin/sh
      say() { echo "TARTEST: $*" > /dev/ttyS0; }
      run() { say "\$ $*"; "$@" > /tmp/out 2>&1; rc=$?; sed 's/^/TARTEST|  /' /tmp/out > /dev/ttyS0; say "rc=$rc"; return $rc; }
      mkdir -p /mnt/t && mount -L OSATAR /mnt/t
      mkdir -p /root/b && cd /root/b && tar xzf /mnt/t/osa.tar.gz && cd os-adapter-*
      run ./install.sh || { say FAIL install; poweroff; }
      run sh -c 'ls -la /usr/local/bin/osa-* /etc/grub.d/30_os-adapter /usr/share/polkit-1/actions/org.os-adapter.install.policy'
      run osa-install create --payload /usr/local/share/os-adapter/payload --dest /var/lib/os-adapter --bare-metal || { say FAIL create; poweroff; }
      run osa-install grub-linux --dest /var/lib/os-adapter
      run sh -c 'grep -c "OS Adapter install folder" /boot/grub/grub.cfg'
      run sh -c 'mkdir /var/lib/os-adapter/machines/Alpha; osa-install grub-cfg --dest /var/lib/os-adapter --bare-metal; su nobody -s /bin/sh -c "echo > /run/os-adapter/boot-names"; sleep 3; grep Alpha /boot/efi/EFI/OSAdapter/menu.cfg' || say "FAIL boot-names"
      say "update path"
      run ./install.sh
      say "uninstall"
      run ./uninstall.sh
      run sh -c 'ls /usr/local/bin/osa-install /etc/grub.d/30_os-adapter /etc/default/os-adapter /usr/local/share/os-adapter 2>&1; grep -c "OS Adapter install folder" /boot/grub/grub.cfg; ls /var/lib/os-adapter'
      run sh -c '! ls /etc/systemd/system/os-adapter-boot.* /run/os-adapter/boot-names /etc/systemd/system/sockets.target.wants/os-adapter-boot.socket' || say "FAIL boot-names left over"
      say OK
      poweroff
runcmd:
  - [ /root/tartest.sh ]
EOF
xorriso -as mkisofs -quiet -output "$W/seed.iso" -volid cidata -joliet -rock "$W/seed" 2>/dev/null
cp /usr/share/OVMF/OVMF_VARS_4M.fd "$W/vars.fd"
timeout 900 qemu-system-x86_64 -enable-kvm -cpu host -m 2G -smp 2 \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
    -drive if=pflash,format=raw,file="$W/vars.fd" \
    -drive file="$W/disk.qcow2",if=virtio,format=qcow2,cache=unsafe \
    -drive file="$W/seed.iso",media=cdrom -drive file="$W/xfer.ext4",if=virtio,format=raw,cache=unsafe \
    -vga std -display none -no-reboot -serial file:"$W/serial.log" -nic user,model=virtio-net-pci >/dev/null 2>&1 || true
tr -d '\r' < "$W/serial.log" | grep -a '^TARTEST' > "$W/tartest.log" || true
cat "$W/tartest.log"
grep -q '^TARTEST: OK' "$W/tartest.log" || { echo "[tar-vm-test] FAILED" >&2; exit 1; }
