#!/usr/bin/env bash
# tools/grub-sb-vm-build.sh — OS Adapter's own GRUB for Secure Boot (DESIGN-INSTALL-LAYOUT.md §mok-win · 사용자 11-25).
#
# Why: the GRUB that shim starts under Secure Boot (lockdown) must read the install folder, and on a Windows-only
# computer that is NTFS (C:).  Upstream (2025) turns NTFS off under lockdown, and Ubuntu 24.04's 2.12 build also
# dropped the NTFS hardening patches (regressions) — so the base is Ubuntu's 2.14 (resolute: NTFS hardening in)
# plus our patches in tools/grub/ (NTFS registered under lockdown too · the SATA disks the firmware left off · a menu entry
# by its title).
#
#   tools/grub-sb-vm-build.sh      → build/grub-osa/{grub-mkimage, x86_64-efi/*.mod …, sbat.csv, VERSION}
#
# The source = the Ubuntu archive's grub2-unsigned 2.14-2ubuntu1, pinned by sha256 (checked against Launchpad
# over https, 2026-11-25), unpacked here (dpkg-source: Ubuntu's patch series) + our patch.  The VM
# (tools/deb-vm-test.sh's Ubuntu 24.04 image — autotools live there, not on this box) runs autogen + configure
# (--with-platform=efi --target=x86_64) + make.  tools/make-payload.sh builds grubx64-sb.efi with this kit.
set -euo pipefail
cd "$(dirname "$0")/.."
V=build/vmtest
[ -f "$V/noble.img" ] || { echo "grub-sb-vm-build: no $V/noble.img (tools/deb-vm-test.sh header)" >&2; exit 1; }
PKG=grub2-unsigned VER=2.14-2ubuntu1 UP=2.14
POOL=http://archive.ubuntu.com/ubuntu/pool/main/g/grub2-unsigned
declare -A SHA=(
  [${PKG}_${VER}.dsc]=498520b62691b92cd2d3a0ad45691a85d823aaeb9ac8739f29fc14a558f43e6c
  [${PKG}_${UP}.orig.tar.xz]=bc8d3c73535b8838d8c8e2654d73edc4e6ae8c8acdb45d5df5dc9a1547446d43
  [${PKG}_${VER}.debian.tar.xz]=85368e1eacd1f6d72e54fa0c6169549f81b6cb237bc70c86fba44683a4c7b84f
)
C=build/grub-src-cache
mkdir -p "$C"
for f in "${!SHA[@]}"; do
  [ -f "$C/$f" ] || curl -sfL -o "$C/$f.part" "$POOL/$f" && { [ -f "$C/$f" ] || mv "$C/$f.part" "$C/$f"; }
  echo "${SHA[$f]}  $C/$f" | sha256sum -c --quiet || { rm -f "$C/$f"; echo "grub-sb-vm-build: $f checksum mismatch" >&2; exit 1; }
done

W=$V/grub
rm -rf -- build/grub-osa "$W"
mkdir -p build/grub-osa "$W/seed" "$W/x"
dpkg-source --no-check -x "$C/${PKG}_${VER}.dsc" "$W/x/src" >/dev/null
for p in osa-ntfs-under-lockdown osa-ahci-beside-firmware osa-default-by-title osa-search-quiet osa-initrd-before-boot; do
  patch -s -p1 -d "$W/x/src" < "tools/grub/$p.patch"
done
# SBAT: the upstream generation + Ubuntu's (their patches are in this build, so their revocations must reach it)
# + ours (this build's own line — bumped when OUR patch needs revoking)
DEB_VERSION="$VER+osa2"
sed -e "s/@UPSTREAM_VERSION@/$UP/" -e "s/@DEB_VERSION@/$VER/" "$W/x/src/debian/sbat.ubuntu.csv.in" > "$W/x/sbat.csv"
echo "grub.osadapter,1,OS Adapter,grub2,$DEB_VERSION,https://github.com/attltb/OS-Adapter/tree/main/tools/grub" >> "$W/x/sbat.csv"

truncate -s 3G "$W/xfer.ext4"
mkfs.ext4 -q -F -L OSAXFER -d "$W/x" "$W/xfer.ext4"
rm -rf -- "$W/x"
qemu-img create -q -f qcow2 -b "$(realpath "$V/noble.img")" -F qcow2 "$W/disk.qcow2" 16G

cat > "$W/seed/meta-data" <<'EOF'
instance-id: osa-grubbuild
local-hostname: osa-grubbuild
EOF
cat > "$W/seed/user-data" <<'EOF'
#cloud-config
password: osa
chpasswd: { expire: false }
write_files:
  - path: /root/grubbuild.sh
    permissions: '0755'
    content: |
      #!/bin/sh
      say() { echo "GRUBBUILD: $*" > /dev/ttyS0; }
      mkdir -p /x && mount -L OSAXFER /x
      cd /x/src
      say "apt"
      apt-get update -q > /x/apt.log 2>&1
      DEBIAN_FRONTEND=noninteractive apt-get install -y -q build-essential bison flex gawk autoconf automake \
          autopoint gettext pkg-config python3 libfreetype-dev help2man texinfo >> /x/apt.log 2>&1 ||
          { say "FAIL apt"; poweroff; exit 1; }
      say "autogen"
      ./autogen.sh > /x/build.log 2>&1 || { say "FAIL autogen"; tail -20 /x/build.log > /dev/ttyS0; sync; poweroff; exit 1; }
      mkdir -p obj && cd obj
      say "configure"
      ../configure --with-platform=efi --target=x86_64 --prefix=/usr --disable-werror --disable-grub-mkfont \
          >> /x/build.log 2>&1 || { say "FAIL configure"; tail -20 /x/build.log > /dev/ttyS0; sync; poweroff; exit 1; }
      say "make"
      make -j8 >> /x/build.log 2>&1 || { say "FAIL make"; grep -E "error" /x/build.log | head -20 > /dev/ttyS0; sync; poweroff; exit 1; }
      mkdir -p /x/out/x86_64-efi
      cp grub-mkimage /x/out/ && strip /x/out/grub-mkimage
      cp grub-core/*.mod grub-core/*.lst grub-core/kernel.img grub-core/modinfo.sh /x/out/x86_64-efi/ 2>/dev/null || true
      cp /x/sbat.csv /x/out/
      say "mods $(ls /x/out/x86_64-efi/*.mod | wc -l) · ntfs lockdown refs: $(grep -c grub_is_lockdown /x/out/x86_64-efi/ntfs.mod || true)"
      sync; umount /x
      say OK
      poweroff
runcmd:
  - [ /root/grubbuild.sh ]
EOF
xorriso -as mkisofs -quiet -output "$W/seed.iso" -volid cidata -joliet -rock "$W/seed" 2>/dev/null
cp /usr/share/OVMF/OVMF_VARS_4M.fd "$W/vars.fd"
echo "[grub-sb] VM: apt + autogen + configure + make (several minutes)"
timeout 3600 qemu-system-x86_64 -enable-kvm -cpu host -m 4G -smp 8 \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
    -drive if=pflash,format=raw,file="$W/vars.fd" \
    -drive file="$W/disk.qcow2",if=virtio,format=qcow2,cache=unsafe \
    -drive file="$W/seed.iso",media=cdrom -drive file="$W/xfer.ext4",if=virtio,format=raw,cache=unsafe \
    -vga std -display none -no-reboot -serial file:"$W/serial.log" -nic user,model=virtio-net-pci >/dev/null 2>&1 || true
tr -d '\r' < "$W/serial.log" | grep -a '^GRUBBUILD' || true
debugfs -R "rdump /out $(realpath build/grub-osa)" "$W/xfer.ext4" >/dev/null 2>&1 || true
for f in build.log apt.log; do debugfs -R "dump /$f $(realpath build/grub-osa)/$f" "$W/xfer.ext4" >/dev/null 2>&1 || true; done
rm -f "$W/xfer.ext4" "$W/disk.qcow2"
[ -d build/grub-osa/out ] && { mv build/grub-osa/out/* build/grub-osa/; rmdir build/grub-osa/out; }
grep -aq '^GRUBBUILD: OK' <(tr -d '\r' < "$W/serial.log") && [ -x build/grub-osa/grub-mkimage ] ||
    { echo "[grub-sb] FAILED ($W/serial.log · build/grub-osa/)" >&2; exit 1; }
echo "$DEB_VERSION" > build/grub-osa/VERSION
echo "[grub-sb] build/grub-osa ($DEB_VERSION · $(ls build/grub-osa/x86_64-efi/*.mod | wc -l) modules)"
