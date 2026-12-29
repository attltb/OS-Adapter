#!/usr/bin/env bash
# tools/make-test-boot.sh — a bare test MACHINE FOLDER for the harness scripts that run
# the VMM directly (no ini) — docs/platform/DESIGN-INSTALL-LAYOUT.md.
#
#   tools/make-test-boot.sh <dir> [c-source]
#
#   <dir>/BOOT.INI       priority 0x80, 0x00
#   <dir>/TOPOLOGY.INI   [hdd.0] primary_master, image = C.IMG
#   <dir>/SNAPSHOT/
#   <dir>/disks/C.IMG    a copy of c-source (default: the installed FreeDOS master
#                        experiments/masters/installed/FD14FLP-installed.img)
#
# Run the VMM with META_MOUNT=<dir> OSA_POOL=<dir>/disks (no OS_ADAPTER_DISK): <dir>/disks is
# this folder's disk pool (docs/platform/DESIGN-INSTALL-LAYOUT.md — no pool, no C:).
# Callers remove it: rm -rf <dir>.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=${1:?usage: make-test-boot.sh <dir> [c-source]}
SRC=${2:-experiments/masters/installed/FD14FLP-installed.img}
[ -f "$SRC" ] || { echo "make-test-boot: no C: source $SRC" >&2; exit 1; }
[ -e "$OUT" ] && [ ! -d "$OUT" ] && { echo "make-test-boot: $OUT exists and is not a folder" >&2; exit 1; }

mkdir -p "$OUT/SNAPSHOT" "$OUT/disks"
printf '; /BOOT.INI — tools/make-test-boot.sh\n\n[boot]\npriority = 0x80, 0x00\ntimeout  = 0\n' > "$OUT/BOOT.INI"
cp "$OUT/BOOT.INI" "$OUT/BOOT.DEFAULTS.INI"
printf '; /TOPOLOGY.INI — tools/make-test-boot.sh\n\n[hdd.0]\nide   = primary_master\nimage = C.IMG\n' > "$OUT/TOPOLOGY.INI"
tools/osad.py copy-out "$SRC" "$OUT/disks/C.IMG" >/dev/null
echo "[make-test-boot] $OUT (+ disks/C.IMG from $SRC)"
