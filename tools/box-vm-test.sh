#!/usr/bin/env bash
# tools/box-vm-test.sh — the box runner (§box · DESIGN-INSTALL-LAYOUT.md §박스 실행기) on a real Ubuntu 24.04, in QEMU
# with nested KVM: the desktop Manager (build/manager-vm/osa-vmm — tools/manager-vm-build.sh) run as a plain user
# starts a machine with an image C: and a PASSTHROUGH D: (the VM's second disk, an MBR disk with signature 1234ABCD
# and a FAT16 partition).  The passthrough disk is opened as root and handed over (osa-install open-disk —
# OSA_BOX_ELEVATE=«sudo -n» stands in for pkexec, which wants a desktop's polkit agent).
#
#   tools/box-vm-test.sh [INI]   (default experiments/ini/manager/with-msdos.ini — its install folder, prun's)
#
# Checks: box-check finds the passthrough disk · KVM_HOST_DISKS=/dev/vdc:fd=N · the VMM registers /dev/vdc
# without opening it · OS Adapter Disks refuses to mount it while the machine runs · the guest boots (shot:
# its CD-ROM letter moves to E: — D: is the passthrough disk) · §multi: the Manager stays, a second machine with the same
# passthrough disk is refused, the marks name the machine and go with it.
set -euo pipefail
cd "$(dirname "$0")/.."
INI=${1:-experiments/ini/manager/with-msdos.ini}
V=build/vmtest
[ -f "$V/noble.img" ] || { echo "box-vm-test: no $V/noble.img (tools/deb-vm-test.sh header)" >&2; exit 1; }
[ -x build/manager-vm/osa-vmm ] || { echo "box-vm-test: no build/manager-vm/osa-vmm (tools/manager-vm-build.sh)" >&2; exit 1; }
make --no-print-directory build/osa-install >/dev/null
# the install folder prun runs this ini in (tools/prun.sh start <ini> builds it)
INST=build/run-headless/$(dirname "${INI#experiments/ini/}")/$(basename "$INI" .ini).install
[ -d "$INST/machines" ] || { echo "box-vm-test: no $INST — run «tools/prun.sh start $INI» once (then stop)" >&2; exit 1; }
INST=$(realpath "$INST")
M=$(ls "$INST/machines" | head -1)

W=$V/box
rm -rf -- "$W"; mkdir -p "$W/seed" "$W/x"
cp build/manager-vm/osa-vmm build/osa-install "$W/x/"
cp -a "$INST" "$W/x/inst"
rm -f "$W/x/inst/machines/$M"/SNAP*.BIN 2>/dev/null || true
echo "$M" > "$W/x/machine"
truncate -s 1500M "$W/xfer.ext4"
mkfs.ext4 -q -F -L OSAXFER -d "$W/x" "$W/xfer.ext4"
rm -rf -- "$W/x"
qemu-img create -q -f qcow2 -b "$(realpath "$V/noble.img")" -F qcow2 "$W/disk.qcow2" 12G
truncate -s 96M "$W/phys.img"

cat > "$W/seed/meta-data" <<'EOF'
instance-id: osa-boxtest
local-hostname: osa-boxtest
EOF
cat > "$W/seed/user-data" <<'EOF'
#cloud-config
password: osa
chpasswd: { expire: false }
write_files:
  - path: /root/boxtest.sh
    permissions: '0755'
    content: |
      #!/bin/sh
      say() { echo "BOXTEST: $*" > /dev/ttyS0; }
      BAD=0; must() { w=$1; shift; if "$@"; then say "pass  $w"; else say "FAIL  $w"; BAD=1; fi; }
      mkdir -p /x && mount -L OSAXFER /x
      M=$(cat /x/machine); I=/x/inst
      say "apt"
      apt-get update -q > /x/apt.log 2>&1
      DEBIAN_FRONTEND=noninteractive apt-get install -y -q libsdl2-2.0-0 libegl1 libgles2 libslirp0 libfreetype6 \
          libasound2t64 udisks2 dosfstools fdisk >> /x/apt.log 2>&1 || { say "FAIL apt"; poweroff; exit 1; }
      # the passthrough disk: MBR 1234abcd · FAT16 · a file
      P=$(lsblk -dnpo PATH,SIZE | awk '$2=="96M"{print $1}')
      printf 'label: dos\nlabel-id: 0x1234abcd\nstart=2048, type=6\n' | sfdisk -q $P >> /x/box.log 2>&1
      udevadm settle; mkfs.vfat -F 16 -n PHYSDISK ${P}1 >> /x/box.log 2>&1
      mkdir -p /mnt/t && mount ${P}1 /mnt/t && echo "hello from the passthrough disk" > /mnt/t/README.TXT && umount /mnt/t
      # the machine's D: = that disk (its identity, as Setup writes it)
      T=$I/machines/$M/TOPOLOGY.INI
      awk 'BEGIN{s=0} /^\[hdd\.1\]/{s=1;next} /^\[/{s=0} !s' $T > $T.new && mv $T.new $T
      printf '\n[hdd.1]\nide = primary_slave\nidentity_mbr = 1234ABCD\nidentity_volser = 00000000\n' >> $T
      # §multi — a second machine with that disk and no other
      N=zz-same-disk; cp -a $I/machines/$M $I/machines/$N; rm -f $I/machines/$N/MACHINE.INI
      for t in $I/machines/$N/TOPOLOGY.INI $I/machines/$N/TOPOLOGY.DEFAULTS.INI; do
        [ -f $t ] && awk '/^\[/{s=($0 ~ /^\[hdd\.0\]/)} !s' $t > $t.new && mv $t.new $t; done
      chown -R ubuntu:ubuntu $I; chmod 666 /dev/kvm
      cp /x/osa-install /usr/local/bin/osa-install
      install -d -o ubuntu -m 700 /tmp/rt
      su ubuntu -c "XDG_RUNTIME_DIR=/tmp/rt osa-install box-check --dest $I --machine $M" > /x/check.log 2>&1
      say "box-check: $(tr '\n' ' ' < /x/check.log)"
      # the desktop Manager as the user — SDL dummy · keys and shots as prun drives them
      su ubuntu -c "cd /tmp && XDG_RUNTIME_DIR=/tmp/rt SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy OSA_BOX_ELEVATE='sudo -n' \
          OSA_MANAGER=1 OSA_REMOTE=1 OSA_INSTALL=$I META_MOUNT=$I/manager OSA_ASSETS=$I/boot KVM_RUN_SECS=0 \
          SHOT_PATH=/tmp/shot.ppm KEY_PATH=/tmp/key setsid /x/osa-vmm > /tmp/vmm.log 2>&1 & echo \$! > /tmp/vmm.pid"
      sleep 2; PID=$(pgrep -n -x osa-vmm)                                  # (setsid may fork: not $!)
      for i in $(seq 60); do grep -aq '\[manager\] screen' /tmp/vmm.log && break; sleep 1; done
      say "manager up: $(grep -ac '\[manager\] screen' /tmp/vmm.log)"
      echo "key enter" > /tmp/key; kill -USR2 $PID; sleep 3
      echo "key enter" > /tmp/key; kill -USR2 $PID                       # (in case the first was eaten by «Checking»)
      for i in $(seq 90); do grep -aq 'guest runs on' /tmp/vmm.log && break; sleep 1; done
      grep -aq 'guest runs on' /tmp/vmm.log || { say "FAIL  no machine started: $(tail -c 200 /tmp/vmm.log | tr '\n' ' ')"; cp /tmp/vmm.log /x/vmm.log; sync; umount /x; poweroff; exit 1; }
      say "start: $(grep -a '\[box\] start' /tmp/vmm.log | tail -1)"
      say "disk: $(grep -a 'host-disk-enum\] /dev/vdc' /tmp/vmm.log | tail -1)"
      say "mount while running: $(su ubuntu -c "XDG_RUNTIME_DIR=/tmp/rt osa-install disk-mount --image $P" 2>&1)"
      sleep 40
      GP=$(pgrep -n -x exe)                                                # the machine: a process of its own (/proc/self/exe)
      kill -USR1 $GP; sleep 2; cp /tmp/shot.ppm /x/guest.ppm 2>/dev/null
      echo "key end" > /tmp/key; kill -USR2 $PID; sleep 1
      K=$(ls $I/machines | wc -l); echo "key home" > /tmp/key; kill -USR2 $PID; sleep 1
      for i in $(seq 2 $K); do echo "key down" > /tmp/key; kill -USR2 $PID; sleep 1; done
      echo "key enter" > /tmp/key; kill -USR2 $PID; sleep 4
      kill -USR1 $PID; sleep 2; cp /tmp/shot.ppm /x/refused.ppm 2>/dev/null
      must "a second machine on the same disk is refused" [ "$(pgrep -c -x exe)" = 1 ]
      must "the mark names the machine" [ "$(cat /tmp/rt/os-adapter/box/* 2>/dev/null)" = "$GP" ]
      must "the Manager stays" kill -0 $PID
      say "running: machine $(kill -0 $GP 2>/dev/null && echo yes || echo no) · Manager $(kill -0 $PID 2>/dev/null && echo yes || echo no) · marks $(ls /tmp/rt/os-adapter/box 2>/dev/null | tr '\n' ' ')"
      kill $PID 2>/dev/null; sleep 1
      say "without the Manager: machine $(kill -0 $GP 2>/dev/null && echo yes || echo no) · mount $(su ubuntu -c "XDG_RUNTIME_DIR=/tmp/rt osa-install disk-mount --image $P" 2>&1 | tail -1)"
      must "the machine runs on without the Manager" kill -0 $GP
      must "its disk is still refused to this computer" [ ! -e /media/ubuntu/PHYSDISK/README.TXT ]
      kill $GP 2>/dev/null; sleep 2; pkill -x osa-vmm 2>/dev/null; sleep 1
      # the machine is gone (its mark names a dead pid): the disk mounts again (root here — su has no polkit session)
      say "after: $(XDG_RUNTIME_DIR=/tmp/rt osa-install disk-mount --image $P 2>&1 | tail -1) · $(cat /media/root/PHYSDISK/README.TXT 2>&1)"
      [ -s /media/root/PHYSDISK/README.TXT ] && touch /tmp/back
      XDG_RUNTIME_DIR=/tmp/rt osa-install disk-unmount --image $P >> /x/box.log 2>&1
      must "the disk comes back when the machine is off" [ -e /tmp/back ]
      cp /tmp/vmm.log /x/vmm.log
      sync; umount /x
      [ $BAD = 0 ] && say OK
      poweroff
runcmd:
  - [ /root/boxtest.sh ]
EOF
xorriso -as mkisofs -quiet -output "$W/seed.iso" -volid cidata -joliet -rock "$W/seed" 2>/dev/null
cp /usr/share/OVMF/OVMF_VARS_4M.fd "$W/vars.fd"
echo "[box-vm-test] VM: apt + the Manager + a machine with a passthrough disk (several minutes)"
timeout 1500 qemu-system-x86_64 -enable-kvm -cpu host -m 4G -smp 4 \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
    -drive if=pflash,format=raw,file="$W/vars.fd" \
    -drive file="$W/disk.qcow2",if=virtio,format=qcow2,cache=unsafe \
    -drive file="$W/seed.iso",media=cdrom -drive file="$W/xfer.ext4",if=virtio,format=raw,cache=unsafe \
    -drive file="$W/phys.img",if=virtio,format=raw,cache=unsafe \
    -vga std -display none -no-reboot -serial file:"$W/serial.log" -nic user,model=virtio-net-pci >/dev/null 2>&1 || true
tr -d '\r' < "$W/serial.log" | grep -a '^BOXTEST' || true
mkdir -p "$W/out"
for f in vmm.log check.log box.log guest.ppm refused.ppm apt.log; do debugfs -R "dump /$f $(realpath "$W/out")/$f" "$W/xfer.ext4" >/dev/null 2>&1 || true; done
[ -f "$W/out/guest.ppm" ] && python3 -c "from PIL import Image; [Image.open(f'$W/out/{n}.ppm').save(f'$W/out/{n}.png') for n in ('guest', 'refused')]" || true
rm -f "$W/xfer.ext4" "$W/disk.qcow2"
grep -aq '^BOXTEST: OK' <(tr -d '\r' < "$W/serial.log") || { echo "[box-vm-test] FAILED ($W/serial.log)" >&2; exit 1; }
echo "[box-vm-test] out: $W/out/ (vmm.log · guest.png)"
