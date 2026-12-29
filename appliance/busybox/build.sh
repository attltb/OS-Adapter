#!/bin/sh
# build.sh — build the pinned BusyBox: PID 1's shell and every small command of the appliance (the Manager's terminal too).
# Output: build/appliance-busybox (static).  Needs gcc make bzip2 curl and the static libc (libc6-dev has it).
# The same source and config give the same file: its date is the release's, not the build's.
set -e
cd "$(dirname "$0")"
. ./VERSION
./fetch.sh
OUT="$(cd ../.. && pwd)/build"
FRAG="$(pwd)/config-fragment"
cd "busybox-$BBVER"
SOURCE_DATE_EPOCH=$(stat -c %Y Makefile); TZ=UTC; export SOURCE_DATE_EPOCH TZ
make defconfig >/dev/null 2>&1
# the fragment's lines take the place of the defconfig's (as the kernel's merge_config.sh)
keys=$(sed -n 's/^\(# \)\{0,1\}\(CONFIG_[A-Z0-9_]*\)\(=.*\| is not set\)$/\2/p' "$FRAG")
for k in $keys; do sed -i "/^$k=/d;/^# $k is not set/d" .config; done
grep -E '^(CONFIG_[A-Z0-9_]*=|# CONFIG_[A-Z0-9_]* is not set)' "$FRAG" >> .config
yes '' 2>/dev/null | make oldconfig >/dev/null 2>&1
grep -E '^(CONFIG_[A-Z0-9_]*=|# CONFIG_[A-Z0-9_]* is not set)' "$FRAG" | while IFS= read -r l; do
    grep -qxF "$l" .config || { echo "★config-fragment line did not take: $l" >&2; exit 1; }
done
make clean >/dev/null 2>&1
make -j"$(nproc)" busybox > build.log 2>&1 || { grep -E "error|Error" build.log | head; exit 1; }
# programs of our own in the initramfs (appliance/build-initramfs.sh TOOLS) — a new release may bring a command of that name
for t in lsblk efibootmgr; do
    ./busybox --list | grep -qx "$t" && { echo "★BusyBox has a $t of its own now, which would hide ours: turn it off in config-fragment" >&2; exit 1; }
done
mkdir -p "$OUT"
cp busybox "$OUT/appliance-busybox.new" && mv "$OUT/appliance-busybox.new" "$OUT/appliance-busybox"
echo "=== built build/appliance-busybox ($(du -h busybox | cut -f1)) · $(./busybox | head -1)"
