#!/bin/sh
# run-disk-qemu.sh — boot the appliance disk image via QEMU + OVMF (UEFI),
# exercising the REAL on-disk boot chain reboot-free (DESIGN §2.5, 5b.3):
#   firmware(OVMF) -> ESP/EFI/BOOT/BOOTX64.EFI (GRUB) -> kernel+initramfs from the
#   metadata partition -> /init (PID 1) -> VMM -> nested KVM -> SeaBIOS -> FreeDOS
# The guest disk is the SAME image (the VMM composes the guest view from the
# OS Adapter partitions), exactly as on real hardware.  Normal user (no sudo).
#
#   ./run-disk-qemu.sh        # headless: serial shows firmware->GRUB->boot chain
#   ./run-disk-qemu.sh gui    # QEMU window
set -e
cd "$(dirname "$0")/.."
MODE=$1
IMG=${IMG:-build/appliance-disk.img}
[ -f "$IMG" ] || [ -b "$IMG" ] || { echo "no $IMG — make appliance-image CONFIG=… (or tools/make-install-disk.sh)"; exit 1; }

# Outer-QEMU core count — the emulated "host" our VMM runs on.  The EFI-era
# qrun.sh passed `-smp [host].smp` so the emulator got multiple cores (BSP+APs)
# for parallel host-side work (render / audio / disk I/O); the pivot dropped that
# wiring, so this outer QEMU defaulted to ONE vCPU and the VMM's vcpu + render +
# audio + disk worker threads all serialized onto a single core (a perf
# regression vs the usual >=2-core runs).  Restore it: QEMU_SMP (the Makefile
# passes CFG_HOST_SMP = [host].smp); default 2.  `new`/`new-drm` are native and
# already use all host cores, so this only matters for the QEMU appliance run.
SMP=${QEMU_SMP:-2}

OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
VARS=$(mktemp --suffix=.ovmf-vars)
cp /usr/share/OVMF/OVMF_VARS_4M.fd "$VARS"
trap 'rm -f "$VARS"' EXIT

# Give the appliance an HDA sound card routed to the dev machine's audio, so
# guest sound reaches the host like `make new`/new-drm do (target parity).  The
# VMM inside opens it via plughw:N (host_alsa fallback) and unmutes the codec.
#
# Default backend = pa (QEMU's PulseAudio backend → pipewire-pulse).  MEASURED on
# this PipeWire desktop (440 Hz test-tone recorded off the default sink's
# monitor): pa delivers (RMS≈4000 @ 440 Hz); audiodev=alsa CONNECTS a PipeWire
# stream but is SILENT (RMS=0) — QEMU's alsa backend doesn't push audio through
# pipewire-alsa here; and audiodev=pipewire can block at init and hang the boot.
# So pa is the one that actually reaches the speakers.  Override with
# QEMU_AUDIODEV (alsa / pipewire / sdl); QEMU_AUDIODEV=none disables audio.
# OSA_QEMU_EXTRA = more QEMU arguments (a usb-serial adapter: docs/device/DESIGN-SERIAL-LPT.md §9.4).
AUDIODEV=${QEMU_AUDIODEV:-pa}
if [ "$AUDIODEV" = none ]; then
    AUDIO_ARGS=""
else
    AUDIO_ARGS="-audiodev $AUDIODEV,id=snd0 -device intel-hda -device hda-duplex,audiodev=snd0"
fi

# QEMU_USB_AUDIO=1 — also plug in a USB sound card (§usb-audio: the appliance's snd-usb-audio path).
if [ -n "${QEMU_USB_AUDIO:-}" ] && [ -n "$AUDIO_ARGS" ]; then
    AUDIO_ARGS="$AUDIO_ARGS -device qemu-xhci,id=osausb -device usb-audio,bus=osausb.0,audiodev=snd0"
fi

# Secondary host disks (target parity with new/new-drm's KVM_HOST_DISKS): attach
# the ini's extra host disks (PIVOT_HOST_DISKS = "path[:usb],...", from
# `config.py kvm-host-disks`) so they reach the appliance.  All as virtio-blk:
# it enumerates synchronously (no async-USB race) and reliably.  appliance-init's
# /sys/block SCAN_ALL then registers them.  Read/write to match the dev-box
# (host_disk_blockdev opens O_RDWR).
#
# NOTE on :usb — virtio disks present as non-USB in the appliance (sysfs), and the
# clean USB carriers are blocked here (the kernel lacks FW_CFG_SYSFS, the disk-boot
# cmdline is fixed in machines.cfg, and usb-storage would race).  So instead of the
# transport, we convey the ":usb" intent through the virtio-blk `serial` property
# (= OSADAPTER_USB), which surfaces at /sys/block/<dev>/serial; host_disk_enum.c
# reads it back and marks the disk removable-USB, so new-qemu content-routes
# (floppy/CD) identically to the dev-box.  See project_pivot_target_parity_invariant.
HOSTDISK_ARGS=""
hd_n=0
OLDIFS=$IFS; IFS=,
for spec in $PIVOT_HOST_DISKS; do
    [ -n "$spec" ] && [ "$spec" != none ] || continue
    hd_path=${spec%%:*}; hd_serial=""; hd_ro=""
    case "$spec" in *:usb*) hd_serial=",serial=OSADAPTER_USB" ;; esac
    # :discard — a picker-only library disk: readonly drive + the virtio serial the VMM reads
    # back as host_disk_t.media_discard (guest writes into an image inserted from it -> overlay;
    # the appliance has no overlay dir yet, so such a medium write-protects).
    case "$spec" in *:discard*) hd_serial=",serial=OSADAPTER_DISCARD"; hd_ro=",readonly=on" ;; esac
    # :cow=<ovl> — a guest-slot library disk the dev-box gives a copy-on-write overlay
    # (§lib-cow).  QEMU has its own: snapshot=on keeps the guest's writes in a temp file
    # and drops them at exit — the default «reset at open» (KEEP does not carry over here).
    case "$spec" in *:cow=*) hd_ro=",snapshot=on" ;; esac
    if [ ! -f "$hd_path" ]; then
        echo "[run-disk-qemu] host disk '$hd_path' not found — skipping" >&2; continue
    fi
    hd_id="hd$hd_n"; hd_n=$((hd_n + 1))
    HOSTDISK_ARGS="$HOSTDISK_ARGS -drive file=$hd_path,format=raw,if=none,id=$hd_id$hd_ro -device virtio-blk-pci,drive=$hd_id$hd_serial"
done
IFS=$OLDIFS
if [ -n "$HOSTDISK_ARGS" ]; then
    echo "[run-disk-qemu] attaching secondary host disks: $PIVOT_HOST_DISKS" >&2
fi

# OSA_TRACE_FILE=<host path> — a virtio-serial port QEMU drains straight into
# that host file, for the VMM's class-trace sink (src/tools/serial.h §BULK).
# appliance-init finds the guest-side node and sets LOG_FILE itself; do not
# name it here, the index is the virtio bus number and the disks take the low
# ones (it comes up as /dev/vport2p1, not p0).
#
# Why a port and not the disk: the trace has no useful upper bound.  Measured
# 2026-08-12 on win95-kor-realbios-precd with class IO, the trace filled META's
# ~150 MB and truncated, while the oracle's log of the SAME window is 230 MB —
# and META exists for config/CMOS/snapshots, so growing it for this would be
# taking space from the thing it is for.  A chardev file is bounded only by the
# host disk, needs no extraction step after the run, and can be `tail -f`'d live.
#
# Why not the existing serial link: that is the appliance kernel console at
# console=ttyS0,115200 (tools/make-install-dir.sh), i.e. 11.5 KB/s — measured 360
# lines/s against the oracle's 122,000.
#
# Absent → no device, no behaviour change.
TRACE_ARGS=""
if [ -n "${OSA_TRACE_FILE:-}" ]; then
    : > "$OSA_TRACE_FILE"
    TRACE_ARGS="-device virtio-serial-pci,id=osatracebus \
                -chardev file,id=osatracechr,path=$OSA_TRACE_FILE \
                -device virtserialport,bus=osatracebus.0,chardev=osatracechr,name=osa.trace"
    echo "[run-disk-qemu] class-trace port -> $OSA_TRACE_FILE (guest node resolved by /init)" >&2
fi

# ── 어플라이언스의 상향 링크 ──────────────────────────────────────────────────
# ★**우리가 싣기로 한 칩 중 하나를 QEMU 에 시킨다** — virtio-net 이 아니라 e1000e
# (Intel 82574L)다.  이 축의 존재 이유는 «실기 리눅스를 그대로 돌려 실기 동작을 보는
# 것» 인데, 여기에만 있는 반가상 장치를 물리면 실기에서 실제로 도는 드라이버 경로가
# 0% 검증된 채로 통과한다.  e1000e 는 커널에 =y 로 들어 있으므로 이 축과 실기가
# **같은 드라이버**를 태운다 — 남는 차이는 「어느 칩이 꽂혀 있나」뿐이고 그건 실기에서도
# 기계마다 다른, 없앨 수 없는 차이다.
#
# ★그리고 이 인자는 «QEMU 축을 싸게 만드는 것» 이 아니라 **하나 더 얹는 것**이다.
#   실기(make usb)는 카드가 이미 꽂혀 있어 어플라이언스 Linux 수정만으로 끝난다.
#   이 축이 갖는 유일한 이점은 **사람이 USB 를 굽지 않고도 검증된다**는 것뿐이다.
#
# OSA_NO_NET=1 이면 뺀다 — 네트워크 없는 기계를 재현할 때(§net_bringup 의 «인터페이스
# 없음» 경로가 부팅을 안 붙잡는지 보는 음성 대조).
NET_ARGS="-netdev user,id=osanet0 -device e1000e,netdev=osanet0"

# QEMU_CD=<iso> | empty: a CD/DVD drive on its own AHCI controller, for testing the machine's own
# drive path (/dev/sr0 in the appliance).  QMP id osacd — eject / blockdev-change-medium swap discs.
if [ -n "${QEMU_CD:-}" ]; then
    if [ "$QEMU_CD" = empty ]; then CD_FILE=""; else CD_FILE="file=$QEMU_CD,format=raw,"; fi
    HOSTDISK_ARGS="$HOSTDISK_ARGS -device ahci,id=osacdbus -drive ${CD_FILE}if=none,id=osacd,media=cdrom,readonly=on -device ide-cd,bus=osacdbus.0,drive=osacd"
fi
case "${OSA_NO_NET:-}" in
    1|y|Y|yes|true) NET_ARGS=""; echo "[run-disk-qemu] OSA_NO_NET — 상향 링크 없이 부팅" >&2 ;;
esac

# QEMU_GPU=virtio2 — the appliance's GPU is virtio-gpu with two outputs (Virtual-1, Virtual-2)
# instead of the default std VGA, to try a second host monitor (§dual-head, DESIGN-DUAL-HEAD §4).
# QEMU enables only output 1 until a display frontend sizes the other one, so this also
# turns the headless display into `dbus` (session bus): set Virtual-2's size with
#   gdbus call --session -d org.qemu -o /org/qemu/Display1/Console_1 \
#        -m org.qemu.Display1.Console.SetUIInfo 300 225 0 0 1024 768
# Headless mode only.
# OSA_QEMU_DISPLAY="gtk,zoom-to-fit=on" = a window for a qrun PC too (QMP stays)
GPU_ARGS=""; HEADLESS_DISPLAY="-display ${OSA_QEMU_DISPLAY:-none}"
if [ "${QEMU_GPU:-}" = virtio2 ]; then
    GPU_ARGS="-vga none -device virtio-gpu-pci,id=osagpu,max_outputs=${QEMU_OUTPUTS:-2}"   # screendump device=osagpu head=0/1
    HEADLESS_DISPLAY="-display dbus"
fi
# SetUIInfo 0 0 unplugs an output again (§mon-follow).  QEMU_OUTPUTS=3 = a third one (Virtual-3).
# QEMU_GPU=virtio2gl — the same two outputs with 3D (virgl): the appliance's GPU renderer runs too.  A monitor is
# plugged and unplugged by the VMM's own MON_FOLLOW_TEST (src/host/drm_follow.c).
if [ "${QEMU_GPU:-}" = virtio2gl ]; then
    GPU_ARGS="-vga none -device virtio-gpu-gl-pci,id=osagpu,max_outputs=${QEMU_OUTPUTS:-2}"
    HEADLESS_DISPLAY="-display ${OSA_QEMU_DISPLAY:-egl-headless}"        # sdl,gl=on: a window per output
fi

if [ "$MODE" = gui ]; then
    qemu-system-x86_64 -enable-kvm -cpu host -m 2G -smp "$SMP" \
        -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
        -drive if=pflash,format=raw,file="$VARS" \
        -drive file="$IMG",format=raw,if=none,id=maindisk \
        -device virtio-blk-pci,drive=maindisk,bootindex=0 \
        $AUDIO_ARGS $HOSTDISK_ARGS $TRACE_ARGS $NET_ARGS ${OSA_QEMU_EXTRA:-} \
        -vga std -display gtk -serial stdio
else
    # Headless control channel.  QMP_SOCK set (scripted verification) → expose a
    # QMP unix socket for programmatic sendkey/screendump and keep stdout a pure
    # serial capture (the VMM log arrives here via console=ttyS0); unset → the
    # interactive mon:stdio monitor as before.
    if [ -n "$QMP_SOCK" ]; then
        CTRL_ARGS="-serial stdio -qmp unix:$QMP_SOCK,server,nowait"
    else
        CTRL_ARGS="-serial mon:stdio"
    fi
    # SNAPSHOT set → ephemeral main disk (guest C: writes go to a throwaway overlay),
    # so a repeated-boot bisection always starts from the same on-disk state.  The
    # META budget file is read from the persistent base before any overlay write.
    SNAP=""; [ -n "$SNAPSHOT" ] && SNAP=",snapshot=on"
    qemu-system-x86_64 -enable-kvm -cpu host -m 2G -smp "$SMP" \
        -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
        -drive if=pflash,format=raw,file="$VARS" \
        -drive file="$IMG",format=raw,if=none,id=maindisk$SNAP \
        -device virtio-blk-pci,drive=maindisk,bootindex=0 \
        $AUDIO_ARGS $HOSTDISK_ARGS $TRACE_ARGS $NET_ARGS ${OSA_QEMU_EXTRA:-} $GPU_ARGS \
        $HEADLESS_DISPLAY $CTRL_ARGS
fi
