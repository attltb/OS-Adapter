#!/usr/bin/env bash
# tools/setup-dev.sh — everything a fresh Ubuntu (24.04 or newer) needs to build and run OS Adapter from this repository.
#
#   tools/setup-dev.sh        the packages (sudo apt) + the FreeDOS 1.4 CD that the default machine installs from
#   then:   make pivot        the VMM (build/kvm-vmm)
#           make new          the default machine in a window (experiments/ini/freedos/default.ini); CONFIG=<ini> = another one
#
# Checked on a bare Ubuntu 24.04 VM with a fresh clone (2026-12-29).  Running needs /dev/kvm — your account in the group «kvm».
# Not here, because only some work needs them: OpenWatcom for the guest-side tests, the machines we compare with (QEMU ·
# 86Box · DOSBox · Bochs), the Windows build — tools/osa-tool.sh shows which are here and how to get the others.
set -euo pipefail
cd "$(dirname "$0")/.."
PKGS=(
    build-essential pkg-config acpica-tools xxd python3 python3-pil          # python3-pil: screenshots (tools/prun.sh shot)
    libsdl2-dev libgles-dev libegl-dev libgl-dev libgbm-dev libdrm-dev libasound2-dev libslirp-dev libglib2.0-dev
    libfreetype-dev zlib1g-dev libblkid-dev
    libavcodec-dev libavformat-dev libavutil-dev libx264-dev libflac-dev     # video capture: loaded at run time, headers to build
    mtools fdisk dosfstools curl
)
need=()
for p in "${PKGS[@]}"; do dpkg-query -W -f '${Status}' "$p" 2>/dev/null | grep -q 'ok installed' || need+=("$p"); done
if [ ${#need[@]} -gt 0 ]; then
    echo "[setup-dev] installing: ${need[*]}"
    sudo apt-get update -q && sudo apt-get install -y -q "${need[@]}"
fi

tools/assets.py get freedos FD14LGCY.iso        # the FreeDOS 1.4 CD (tools/disks/freedos/disk.ini)
[ -w /dev/kvm ] || echo "[setup-dev] ★no access to /dev/kvm: sudo usermod -aG kvm \$USER, then log in again (or turn virtualization on in the computer's firmware)"
echo "[setup-dev] ready — make pivot · make new"
