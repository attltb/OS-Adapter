#!/usr/bin/env bash
# tools/vm-base.sh NAME PACKAGE… — build/vmtest/base-NAME.qcow2: the Ubuntu 24.04 cloud image (noble.img) with the packages installed, made
# once and used as the bottom of a test VM's disk (§disk-wear: the two VMs of make-installers.sh each installed the same 2 GB from the
# network at every run).  Prints its path.  Made again when the list or noble.img changes, or after 30 days (Ubuntu's updates).
#   qemu-img create -f qcow2 -b "$(tools/vm-base.sh gtk $PKGS)" -F qcow2 disk.qcow2 12G
# The VM that uses it still runs its own `apt-get install` of the same list: nothing to do then, and never a wrong base.
set -euo pipefail
cd "$(dirname "$0")/.."
N=${1:?usage: vm-base.sh NAME PACKAGE…}; shift
V=build/vmtest; B=$V/base-$N.qcow2
[ -f "$V/noble.img" ] || { echo "vm-base: no $V/noble.img (tools/deb-vm-test.sh header)" >&2; exit 1; }
KEY=$(printf '%s\n' "$*" "$(stat -L -c %Y:%s "$V/noble.img")" | sha256sum | cut -c1-16)
exec 9> "$V/.base-$N.lock"; flock 9
if [ -f "$B" ] && [ "$(cat "$B.key" 2>/dev/null)" = "$KEY" ] && [ -z "$(find "$B.key" -mtime +30)" ]; then realpath "$B"; exit 0; fi
echo "[vm-base] $B: installing $# packages once (a few minutes)" >&2
rm -f -- "$B" "$B.key"
W=$(tools/scratch.sh "vm-base-$N" 20 $$); trap 'rm -rf -- "$W"' EXIT
qemu-img create -q -f qcow2 -b "$(realpath "$V/noble.img")" -F qcow2 "$B.tmp" 12G
printf 'instance-id: osa-base-%s\nlocal-hostname: osa-base\n' "$N" > "$W/meta-data"
cat > "$W/user-data" <<EOF
#cloud-config
password: osa
chpasswd: { expire: false }
write_files:
  - path: /root/base.sh
    permissions: '0755'
    content: |
      #!/bin/sh
      systemctl disable --now apt-daily.timer apt-daily-upgrade.timer unattended-upgrades
      { apt-get update -q && DEBIAN_FRONTEND=noninteractive apt-get install -y -q $*; } > /root/base.log 2>&1 &&
          apt-get clean && rm /root/base.sh && sync && echo VMBASE-OK > /dev/ttyS0 || tail -20 /root/base.log > /dev/ttyS0
      poweroff
runcmd:
  - [ /root/base.sh ]
EOF
xorriso -as mkisofs -quiet -output "$W/seed.iso" -volid cidata -joliet -rock "$W/meta-data" "$W/user-data" 2>/dev/null
cp /usr/share/OVMF/OVMF_VARS_4M.fd "$W/vars.fd"
timeout 1500 qemu-system-x86_64 -enable-kvm -cpu host -m 3G -smp 4 \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file="$W/vars.fd" \
    -drive file="$B.tmp",if=virtio,format=qcow2,cache=unsafe -drive file="$W/seed.iso",if=virtio,format=raw,readonly=on \
    -vga std -display none -no-reboot -serial file:"$W/serial.log" -nic user,model=virtio-net-pci >/dev/null 2>&1 9>&- || true
grep -aq 'VMBASE-OK' "$W/serial.log" || { cp "$W/serial.log" "$V/base-$N.log"; rm -f -- "$B.tmp"; echo "vm-base: FAILED — $V/base-$N.log" >&2; exit 1; }
mv "$B.tmp" "$B"; printf '%s\n' "$KEY" > "$B.key"
realpath "$B"
