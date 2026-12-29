#!/usr/bin/env bash
# tools/sources-selftest.sh DIR — is the source code tools/make-sources.py wrote to DIR enough?
#   1 the archives hold every file SOURCES names, whole      2 OS Adapter's own archive ALONE (plus BusyBox's source from the
#   parts) builds the appliance: make SHIP=1 appliance-initramfs, no period ROM      3 the kernel's patches fit its source
#   4 none of the programs that are not ours to give out are in it
set -euo pipefail
cd "$(dirname "$0")/.."
D=$(realpath "${1:?DIR (what make-sources wrote)}")
V=$(basename "$D"/SOURCES-*.txt .txt); V=${V#SOURCES-}
W=$(mktemp -d "$PWD/build/srctest.XXXX"); trap 'rm -rf "$W"' EXIT
( mkdir "$W/a"; cd "$W/a"; tar xf "$D/osa-source-parts-$V.tar"; tar xf "$D/osa-source-ubuntu-$V.tar"
  sed -n '/^SHA-256 of the source files/,$p' "$D/SOURCES-$V.txt" | grep -E '^[0-9a-f]{64}  ' > sums
  sha256sum -c --quiet sums && echo "  ok   $(wc -l < sums) source files, whole"
  [ "$(find . -type f ! -name sums | wc -l)" = "$(wc -l < sums)" ] && echo "  ok   and no other file" ) &
A=$!
mkdir "$W/b"; tar -C "$W/b" -xf "$D/osa-source-$V.tar.gz"; B=$W/b/os-adapter-$V
BAD=$(cd "$B" && find . -type f \( -path './tools/86box/*' -o -path './tools/bochs/*' -o -path './tools/dosbox-daum/*' -o -path './tools/winbench/*' -o -path './experiments/bench-apps/*' -o -iname '*.rom' -o -iname '*.iso' \) | head)
[ -z "$BAD" ] && echo "  ok   none of the programs that are not ours" || { echo "  FAIL not ours to give out: $BAD"; wait $A; exit 1; }
wait $A          # (set -e: a missing or damaged file stops here)
tar -C "$B/appliance/busybox" --strip-components=2 --wildcards -xf "$D/osa-source-parts-$V.tar" '*/busybox/busybox-*.tar.bz2'
( . "$B/appliance/kernel/VERSION"; mkdir "$W/k"; tar -C "$W/k" -xf "$W/a/osa-source-parts-$V/linux/linux-$KVER.tar.xz"
  for p in "$B"/appliance/kernel/patches/*.patch; do patch -d "$W/k/linux-$KVER" -p1 -s --dry-run -i "$p"; done && echo "  ok   the kernel's patches fit Linux $KVER" ) &
A=$!
make -C "$B" -j"$(nproc)" SHIP=1 appliance-initramfs > "$D/../sources-selftest.log" 2>&1 || { grep -E '\*\*\* \[|error:' "$D/../sources-selftest.log" | head; echo "  FAIL it does not build (build/release/sources-selftest.log)"; exit 1; }
make -C "$B" --no-print-directory SHIP=1 ship-check
[ -s "$B/build/appliance-initramfs.gz" ] && [ -x "$B/build/osa-install" ] && echo "  ok   OS Adapter builds from its source alone"
wait $A
echo "SOURCES: OK"
