#!/usr/bin/env bash
# tools/manager-vm-build.sh — the desktop Manager's VMM (§remote · DESIGN-INSTALL-LAYOUT.md §번들) for the
# Linux packages: built on Ubuntu 24.04 (its glibc and libraries are the floor the package needs — this box's
# are newer), from HEAD, SHIP=1, stripped.
#
#   tools/manager-vm-build.sh        → build/manager-vm/osa-vmm  (+ build.log · smoke.log)
#
# Here: a worktree of HEAD makes the SHIP=1 generated sources (SeaBIOS · VGA BIOS · DSL · fonts — the
# toolchains for those are this box's).  The VM (tools/deb-vm-test.sh's Ubuntu image) only compiles and
# links them (make pivot, every generated file held old with -o), strips, then starts the Manager once
# on a bare install folder (SDL dummy · OSA_REMOTE) — it must reach its screen.
# tools/make-release.sh takes build/manager-vm/osa-vmm only when it is newer than HEAD's sources.
set -euo pipefail
cd "$(dirname "$0")/.."
V=build/vmtest
[ -f "$V/noble.img" ] || { echo "manager-vm-build: no $V/noble.img (tools/deb-vm-test.sh header)" >&2; exit 1; }
git diff --quiet HEAD -- src third_party Makefile vmm.mk osa-paths.conf ||
    echo "[manager-vm] ★uncommitted changes in the VMM sources are NOT in this build (it is HEAD's)"

W=$V/mgr
T=build/manager-vm-wt
rm -rf -- build/manager-vm "$W"
git worktree remove --force "$T" 2>/dev/null || rm -rf -- "$T"
git worktree add -q --detach "$T" HEAD
mkdir -p build/manager-vm "$W/seed"

echo "[manager-vm] generated sources (SHIP=1, here)"
GEN=$(make -C "$T" --no-print-directory --eval 'pv: ; @echo $(PIVOT_GEN_DEPS)' pv SHIP=1)
make -C "$T" --no-print-directory SHIP=1 $GEN > build/manager-vm/gen.log 2>&1 ||
    { tail -20 build/manager-vm/gen.log; echo "[manager-vm] FAILED: generated sources" >&2; exit 1; }
make -C "$T" --no-print-directory SHIP=1 ship-check >> build/manager-vm/gen.log 2>&1 ||
    { tail -5 build/manager-vm/gen.log; echo "[manager-vm] FAILED: ship-check (a period ROM in the build)" >&2; exit 1; }
HOLD=""; for f in $GEN; do HOLD="$HOLD -o $f"; done
echo "$HOLD" > "$T/hold.args"
rm -f "$T/.git"

truncate -s 4G "$W/xfer.ext4"
mkfs.ext4 -q -F -L OSAXFER -d "$T" "$W/xfer.ext4"
git worktree prune
rm -rf -- "$T"
# the packages the script below installs — in the disk already (tools/vm-base.sh); cache=unsafe below: the disks are thrown away
BASE=$(tools/vm-base.sh manager build-essential g++ pkg-config python3 libsdl2-dev libgles-dev libegl-dev libgbm-dev libdrm-dev libasound2-dev \
       libslirp-dev libfreetype-dev zlib1g-dev libblkid-dev libglib2.0-dev libavcodec-dev libavformat-dev libavutil-dev libswscale-dev \
       libswresample-dev libx264-dev libflac-dev libx11-dev libxi-dev)
qemu-img create -q -f qcow2 -b "$BASE" -F qcow2 "$W/disk.qcow2" 16G

cat > "$W/seed/meta-data" <<'EOF'
instance-id: osa-mgrbuild
local-hostname: osa-mgrbuild
EOF
cat > "$W/seed/user-data" <<'EOF'
#cloud-config
password: osa
chpasswd: { expire: false }
write_files:
  - path: /root/mgrbuild.sh
    permissions: '0755'
    content: |
      #!/bin/sh
      say() { echo "MGRBUILD: $*" > /dev/ttyS0; }
      mkdir -p /x && mount -L OSAXFER /x
      cd /x
      say "apt"
      apt-get update -q > /x/apt.log 2>&1
      DEBIAN_FRONTEND=noninteractive apt-get install -y -q build-essential g++ pkg-config python3 \
          libsdl2-dev libgles-dev libegl-dev libgbm-dev libdrm-dev libasound2-dev libslirp-dev \
          libfreetype-dev zlib1g-dev libblkid-dev libglib2.0-dev \
          libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev \
          libx264-dev libflac-dev libx11-dev libxi-dev >> /x/apt.log 2>&1 || { say "FAIL apt"; poweroff; exit 1; }
      say "build"
      make SHIP=1 -j4 $(cat hold.args) pivot > /x/build.log 2>&1 || { say "FAIL build"; grep -E "error|\*\*\*" /x/build.log | head -20 > /dev/ttyS0; sync; poweroff; exit 1; }
      cp build/kvm-vmm /x/osa-vmm && strip /x/osa-vmm
      say "size $(stat -c %s /x/osa-vmm) · glibc floor $(objdump -T /x/osa-vmm | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)"
      say "smoke"
      mkdir -p /tmp/inst/machines /tmp/inst/disks
      SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy OSA_MANAGER=1 OSA_REMOTE=1 OSA_INSTALL=/tmp/inst \
          META_MOUNT=/tmp/inst/manager OSA_ASSETS=/tmp/inst/boot timeout 8 /x/osa-vmm > /x/smoke.log 2>&1
      grep -q '\[manager\] screen' /x/smoke.log && say "smoke ok: $(grep -a '\[manager\] screen' /x/smoke.log)" ||
          { say "FAIL smoke"; tail -20 /x/smoke.log > /dev/ttyS0; }
      sync; umount /x
      say OK
      poweroff
runcmd:
  - [ /root/mgrbuild.sh ]
EOF
xorriso -as mkisofs -quiet -output "$W/seed.iso" -volid cidata -joliet -rock "$W/seed" 2>/dev/null
cp /usr/share/OVMF/OVMF_VARS_4M.fd "$W/vars.fd"
echo "[manager-vm] VM: apt + build + smoke (several minutes)"
timeout 2400 qemu-system-x86_64 -enable-kvm -cpu host -m 6G -smp 4 \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
    -drive if=pflash,format=raw,file="$W/vars.fd" \
    -drive file="$W/disk.qcow2",if=virtio,format=qcow2,cache=unsafe \
    -drive file="$W/seed.iso",media=cdrom -drive file="$W/xfer.ext4",if=virtio,format=raw,cache=unsafe \
    -vga std -display none -no-reboot -serial file:"$W/serial.log" -nic user,model=virtio-net-pci >/dev/null 2>&1 || true
tr -d '\r' < "$W/serial.log" | grep -a '^MGRBUILD' || true
for f in osa-vmm build.log smoke.log apt.log; do
    debugfs -R "dump /$f $(realpath build/manager-vm)/$f" "$W/xfer.ext4" >/dev/null 2>&1 || true
done
rm -f "$W/xfer.ext4" "$W/disk.qcow2"
grep -aq '^MGRBUILD: smoke ok' <(tr -d '\r' < "$W/serial.log") && [ -s build/manager-vm/osa-vmm ] ||
    { echo "[manager-vm] FAILED ($W/serial.log · build/manager-vm/)" >&2; exit 1; }
chmod 0755 build/manager-vm/osa-vmm
echo "[manager-vm] build/manager-vm/osa-vmm ($(du -h build/manager-vm/osa-vmm | cut -f1))"
