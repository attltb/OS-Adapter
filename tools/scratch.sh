#!/usr/bin/env bash
# tools/scratch.sh NAME MB [PID] — a fresh folder for files that are thrown away when the caller is done (§disk-wear · DEBUG-INFRA.md):
# in memory (/dev/shm) when MB megabytes fit there and 4 GB stay free for everything else, else in build/ (the swap file is on the
# SSD too: filling memory would write all the same).  Prints its path.  The caller removes it (trap 'rm -rf "$W"' EXIT).
#   W=$(tools/scratch.sh install-disk 600 $$)
# PID = the caller: what a caller that was killed left in memory goes the next time anyone asks.  OSA_SCRATCH=disk = always build/.
set -euo pipefail
cd "$(dirname "$0")/.."
N=${1:?usage: scratch.sh NAME MB [PID]} MB=${2:?usage: scratch.sh NAME MB [PID]} P=${3:-0}
S=/dev/shm
for d in "$S"/osa-scratch.*; do
    [ -d "$d" ] && [ -O "$d" ] || continue
    p=${d#"$S"/osa-scratch.}; p=${p%%.*}
    [[ $p =~ ^[1-9][0-9]*$ ]] && [ ! -e "/proc/$p" ] && rm -rf -- "$d"
done
if [ "${OSA_SCRATCH:-}" != disk ] && [ -d "$S" ] && [ -w "$S" ] && [ -r /proc/meminfo ]; then
    av=$(awk '/^MemAvailable/ {print int($2 / 1024)}' /proc/meminfo) fr=$(df -m --output=avail "$S" | tail -1)
    if [ $((av - MB)) -ge 4096 ] && [ $((fr - MB)) -ge 256 ]; then exec mktemp -d "$S/osa-scratch.$P.$N.XXXXXX"; fi
fi
mkdir -p build; exec mktemp -d "$PWD/build/$N.XXXXXX"
