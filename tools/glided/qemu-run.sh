#!/bin/bash
# tools/glided/qemu-run.sh [--xp] <win9x.img | xp.img> [qemu args…] — X2 G5: Glide pass-through beside upstream QEMU.
#   ivshmem server (QEMU's contrib/ivshmem-server — $IVSHMEM_SERVER · else tools/ivshmem-test.py server) → build/osa-glided
#   (make glided) → qemu-system-i386 with `-device ivshmem-doorbell` (256 MB · 2 vectors: Glide · OpenGL).  The guest needs osaglide.iso
#   installed once (Found New Hardware: the INF also takes the standard IVSHMEM 1AF4:1110) — the ISO is in the CD drive.
#   Monitor: unix /tmp/osa-g5-mon.sock.  DISPLAY = yours (Xvfb :77 in the test runs).
#   ★Win98 masters of ours boot with our SeaBIOS fork (QEMU's own SeaBIOS: Win98 finds no PnP BIOS — no PCI bus · G0a).
#   --xp: an XP image made on our P4 class (C: = VirtIO block · std VGA) — virtio-blk, -vga std, 512 MB, QEMU's own
#   BIOS (ACPI · our fork's NTLDR menu crawls there).  XP binds IVSHMEM to NO_DRV by itself: run D:\OSASETUP.EXE once.
set -e
XP=; [ "$1" = --xp ] && { XP=1; shift; }
R=$(cd "$(dirname "$0")/../.." && pwd); IMG=$(readlink -f "$1"); shift
S=/tmp/osa-g5-ivsh.sock; L=${TMPDIR:-/tmp}/osa-g5; mkdir -p "$L"
[ -x "$R/build/osa-glided" ] || make -C "$R" glided >/dev/null
rm -f "$S"
if [ -n "$IVSHMEM_SERVER" ]; then
    setsid "$IVSHMEM_SERVER" -F -S "$S" -l 256M -n 2 -M osa-g5 >"$L/server.log" 2>&1 &
else
    setsid python3 "$R/tools/ivshmem-test.py" server -S "$S" -m 256 -n 2 >"$L/server.log" 2>&1 &
fi
for i in $(seq 50); do [ -S "$S" ] && break; sleep 0.1; done
setsid "$R/build/osa-glided" -S "$S" >"$L/glided.log" 2>&1 &
sleep 1
if [ -n "$XP" ]; then
    M=(-cpu pentium3 -m 512 -vga std -drive file="$IMG",format=raw,if=none,id=d0 -device virtio-blk-pci,drive=d0)
else
    M=(-cpu pentium2 -m 128 -vga cirrus -bios "$R/third_party/seabios/out/bios.bin" -drive file="$IMG",format=raw,if=ide,index=0)
fi
setsid qemu-system-i386 -M pc,accel=kvm "${M[@]}" -cdrom "$R/build/glide-pt/osaglide.iso" \
  -display sdl -monitor unix:/tmp/osa-g5-mon.sock,server,nowait -rtc base=localtime -nic none \
  -chardev socket,path="$S",id=gp -device ivshmem-doorbell,chardev=gp,vectors=2 "$@" >"$L/qemu.log" 2>&1 &
echo "started · logs $L (server · glided · qemu)"
