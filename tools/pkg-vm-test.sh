#!/usr/bin/env bash
# tools/pkg-vm-test.sh — a Linux package through its whole life on a real system, in QEMU: install the older version ·
# install folder · upgrade · every program links · the Manager reaches its screen · GRUB entries · remove · purge.
#
#   tools/pkg-vm-test.sh deb|rpm [PACKAGE] [OLDER PACKAGE]     (default: build/linux/ — tools/make-installers.sh)
#
# Without an older package, the same one repacked as version 0.0.1 is upgraded from.
# deb = Ubuntu 24.04 (build/vmtest/noble.img — tools/deb-vm-test.sh header) · rpm = Fedora 44 (build/vmtest/fedora.img —
# tools/rpm-vm-test.sh header).  Both may run at once.  Logs: build/vmtest/pkg-<kind>/pt.log · serial.log.  Exit 0 = passed.
# Booting the installed system is tools/deb-vm-test.sh's.
set -euo pipefail
cd "$(dirname "$0")/.."
K=${1:-}; V=$(tools/osa-version.sh)
case "$K" in
deb) BASE=build/vmtest/noble.img  PKG=${2:-build/linux/os-adapter_$V-1_amd64.deb};  V=$(dpkg-deb -f "$PKG" Version) ;;
rpm) BASE=build/vmtest/fedora.img PKG=${2:-build/linux/os-adapter-$V-1.x86_64.rpm}; V=$(rpm -qp --qf '%{VERSION}' "$PKG") ;;
*) sed -n '2,/^set -/{/^set -/d;p}' "$0" >&2; exit 2 ;;
esac
V=${V%-*} OLD=${3:-}
[ -f "$BASE" ] || { echo "pkg-vm-test: no $BASE (see the header)" >&2; exit 1; }
W=build/vmtest/pkg-$K; rm -rf -- "$W"; mkdir -p "$W/seed" "$W/fs"
if [ -z "$OLD" ]; then
    S=$W/old/stage; mkdir -p "$S"
    if [ "$K" = deb ]; then
        dpkg-deb -R "$PKG" "$S"; sed -i 's/^Version:.*/Version: 0.0.1-1/' "$S/DEBIAN/control"
        OLD=$W/old/old.deb; dpkg-deb -Zgzip -z1 --root-owner-group -b "$S" "$OLD" > /dev/null
    else
        rpm2cpio "$PKG" | (cd "$S" && cpio -idm --quiet)
        sed 's/^Version:.*/Version:        0.0.1/' installer/linux/os-adapter.spec > "$W/old/o.spec"
        with=(); [ ! -d "$S/usr/lib/os-adapter" ] || with=(--with manager)
        rpmbuild -bb --quiet "${with[@]}" --define "_sourcedir $PWD/$W/old" --define "_rpmdir $PWD/$W/old" --define '_binary_payload w1.gzdio' "$W/old/o.spec"
        OLD=$W/old/x86_64/os-adapter-0.0.1-1.x86_64.rpm
    fi
fi
cp "$PKG" "$W/fs/new.$K"; cp "$OLD" "$W/fs/os-adapter.$K"; rm -rf -- "$W/old"
truncate -s 1200M "$W/x.ext4"; mkfs.ext4 -q -F -L OSAPKG -d "$W/fs" "$W/x.ext4"; rm -rf -- "$W/fs"
qemu-img create -q -f qcow2 -b "$(realpath "$BASE")" -F qcow2 "$W/disk.qcow2" 14G
printf 'instance-id: osapt\nlocal-hostname: osapt\n' > "$W/seed/meta-data"
if [ "$K" = deb ]; then
    A="DEBIAN_FRONTEND=noninteractive apt-get"
    INS="apt-get update -q; $A install -y -q /x/os-adapter.deb desktop-file-utils" UP="$A install -y -q /x/new.deb"
    RM="apt-get remove -y -q os-adapter" PURGE="apt-get purge -y -q os-adapter" CFG=/boot/grub/grub.cfg Q="dpkg -s os-adapter | grep ^Version"
else
    INS="dnf install -y -q /x/os-adapter.rpm desktop-file-utils" UP="dnf install -y -q /x/new.rpm"
    RM="dnf remove -y -q os-adapter" PURGE=true CFG=/boot/grub2/grub.cfg Q="rpm -q os-adapter"
fi
cat > "$W/seed/user-data" <<EOT
#cloud-config
write_files:
  - path: /root/t.sh
    permissions: '0755'
    content: |
      #!/bin/bash
      say() { echo "PT: \$*" > /dev/ttyS0; }
      run() { say "\\\$ \$*"; bash -c "\$*" > /tmp/out 2>&1; rc=\$?; tail -n 25 /tmp/out | sed 's/^/PT|  /' > /dev/ttyS0; say "rc=\$rc"; [ \$rc = 0 ] || say "FAIL"; return \$rc; }
      mkdir -p /x; mount -o ro -L OSAPKG /x
      run "head -2 /etc/os-release"
      run "$INS" || { say END; poweroff; exit; }
      run "$Q"
      run "osa-install install --payload /usr/share/os-adapter/payload --dest /var/lib/os-adapter"
      run "$UP"
      run "$Q; $Q | grep -Fq $V; osa-install version | grep -Fx $V"
      run "osa-install install --payload /usr/share/os-adapter/payload --dest /var/lib/os-adapter; grep -Fx $V /var/lib/os-adapter/boot/VERSION"
      run "ldd -r /usr/bin/osa-install /usr/bin/osa-setup /usr/bin/osa-disks /usr/lib/os-adapter/osa-vmm > /tmp/l 2>&1; grep -c '=>' /tmp/l; ! grep -E 'not found|undefined|not a dynamic' /tmp/l"
      run "ls /usr/share/icons/hicolor/*/apps/os-adapter-* | wc -l; desktop-file-validate /usr/share/applications/os-adapter-*.desktop"
      mkdir -p /tmp/inst/machines /tmp/inst/disks
      run "SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy OSA_MANAGER=1 OSA_REMOTE=1 OSA_INSTALL=/tmp/inst META_MOUNT=/tmp/inst/manager OSA_ASSETS=/tmp/inst/boot timeout 8 /usr/lib/os-adapter/osa-vmm > /tmp/m.log 2>&1; grep -a '\[manager\] screen' /tmp/m.log"
      run "grep -c -i 'os.\?adapter' $CFG"
      run "$RM"
      run "! ls /usr/bin/osa-* /usr/lib/os-adapter /usr/share/os-adapter /usr/share/applications/os-adapter-* /usr/share/icons/hicolor/*/apps/os-adapter-* 2>/dev/null"
      run "$PURGE"
      run "! grep -i 'os.\?adapter' $CFG | grep -v '^###'; ! ls /etc/grub.d/30_os-adapter"
      run "ls /var/lib/os-adapter"
      say END; poweroff
runcmd:
  - [ /root/t.sh ]
EOT
xorriso -as mkisofs -quiet -output "$W/seed.iso" -volid cidata -joliet -rock "$W/seed" 2>/dev/null
cp /usr/share/OVMF/OVMF_VARS_4M.fd "$W/vars.fd"
timeout 900 qemu-system-x86_64 -enable-kvm -cpu host -m 2500M -smp 4 \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file="$W/vars.fd" \
    -drive file="$W/disk.qcow2",if=virtio,format=qcow2,cache=unsafe -drive file="$W/seed.iso",media=cdrom -drive file="$W/x.ext4",if=virtio,format=raw,cache=unsafe \
    -display none -no-reboot -serial file:"$W/serial.log" -nic user,model=virtio-net-pci > "$W/qemu.log" 2>&1 || true
rm -f -- "$W/x.ext4" "$W/disk.qcow2"
tr -d '\r' < "$W/serial.log" | grep -a '^PT' > "$W/pt.log" || true
cat "$W/pt.log"
if grep -q '^PT: END' "$W/pt.log" && ! grep -q '^PT: FAIL' "$W/pt.log"; then echo "[pkg-vm-test] $K $V PASS"
else echo "[pkg-vm-test] $K $V FAILED ($W)"; exit 1; fi
