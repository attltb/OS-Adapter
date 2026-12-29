#!/bin/sh
# run-appliance-qemu.sh — boot the thin appliance (host kernel + our initramfs)
# in QEMU, reboot-free (DESIGN 5b.1).  The guest FreeDOS runs nested (KVM-in-KVM).
#
#   ./run-appliance-qemu.sh          # headless: serial shows the boot chain
#   ./run-appliance-qemu.sh gui      # QEMU window: host_drm shows FreeDOS
#
# Runs as a normal user — QEMU/-enable-kvm use /dev/kvm via the session ACL (like
# the dev-box).  The ONLY privileged bit is reading the host vmlinuz (Ubuntu ships
# it mode 0600); we cache a world-readable copy once (sudo for that single cp),
# then never need root again.  (Once 5b.2 builds our own kernel, even that is
# gone.)  Verifies the chain end-to-end: QEMU -> host kernel -> our /init (PID 1)
# -> insmod kvm -> VMM -> nested KVM -> SeaBIOS -> FreeDOS.  Headless: watch the
# serial for SeaBIOS POST + the RESULT line.  gui: FreeDOS in the QEMU window.
set -e
cd "$(dirname "$0")/.."
[ -f appliance-initramfs.gz ] || { echo "run ./build-initramfs.sh first"; exit 1; }

# Our thin kernel (appliance/kernel/build.sh -> build/appliance-bzImage).  It's
# our own file (readable) — no sudo at all (KVM via /dev/kvm ACL).  Falls back to
# a cached host kernel copy if our kernel isn't built yet.
KERNEL=build/appliance-bzImage
if [ ! -r "$KERNEL" ]; then
    echo "no build/appliance-bzImage — run appliance/kernel/build.sh first"; exit 1
fi

DISK=${OS_ADAPTER_DISK:-/tmp/appliance-freedos.img}
[ -f "$DISK" ] || cp build/FD14FLP-installed.img "$DISK"

# NOTE: -append must be ONE argument, so it can't go through an unquoted shell
# variable (word-splitting would split it).  We build the disk args in "$@" (so
# -device nvme's two args stay intact) and keep -append quoted in the exec line.
MODE=$1
APPEND="console=ttyS0 kvm_run_secs=20 quiet hugepages=32"   # hugepages — §tab-huge 블록 표 풀 (grub.cfg 와 같게)

# DISK_IF=virtio (default) | nvme | ahci — which controller the guest disk hangs
# off, so each host-side disk driver path (virtio-blk / nvme / ahci) is testable.
case "${DISK_IF:-virtio}" in
    nvme)  set -- -drive "file=$DISK,format=raw,if=none,id=d0" -device "nvme,drive=d0,serial=os_adapter" ;;
    ahci)  set -- -drive "file=$DISK,format=raw,if=none,id=d0" -device ahci,id=ahci -device "ide-hd,drive=d0,bus=ahci.0" ;;
    *)     set -- -drive "file=$DISK,format=raw,if=virtio" ;;
esac

# 상향 링크 — run-disk-qemu.sh 와 같은 이유로 e1000e(우리 커널에 =y).  자세한 근거는
# 그쪽 §「어플라이언스의 상향 링크」.
NET_ARGS="-netdev user,id=osanet0 -device e1000e,netdev=osanet0"
case "${OSA_NO_NET:-}" in 1|y|Y|yes|true) NET_ARGS="" ;; esac

if [ "$MODE" = gui ]; then
    # bochs-drm needs a std VGA device; show a window.
    exec qemu-system-x86_64 -enable-kvm -cpu host -m 2G \
        -kernel "$KERNEL" -initrd appliance-initramfs.gz "$@" \
        -append "$APPEND" $NET_ARGS -vga std -display gtk -serial stdio
else
    exec qemu-system-x86_64 -enable-kvm -cpu host -m 2G \
        -kernel "$KERNEL" -initrd appliance-initramfs.gz "$@" \
        -append "$APPEND" $NET_ARGS -display none -serial mon:stdio
fi
