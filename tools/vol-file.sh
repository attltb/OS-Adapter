#!/usr/bin/env bash
# tools/vol-file.sh — read / write files on the INSTALL VOLUME of an appliance or
# install-disk image (partition 2 — tools/make-install-disk.sh), root-free.
#
#   tools/vol-file.sh <disk.img> test  <path>              exit 0 if <path> exists
#   tools/vol-file.sh <disk.img> get   <path> <host file>
#   tools/vol-file.sh <disk.img> put   <host file> <path>  (replaces)
#   tools/vol-file.sh <disk.img> rm    <path>              (no error if absent)
#   tools/vol-file.sh <disk.img> ls    <dir>
#   tools/vol-file.sh <disk.img> stat  <path>              (debugfs stat: inode · Links · size)
#
# <path> is volume-absolute ("/machines/aux/OSAENV").  ext4 only for writing
# (debugfs on the partition in place, `img?offset=N`); get/ls also read ext4 only —
# the harness axes (qrun · new-qemu) build ext4 volumes for exactly this reason.
# The directory part may contain spaces; the file name may not.
set -euo pipefail
IMG=${1:?usage: vol-file.sh <disk.img> test|get|put|rm|ls ...}; OP=${2:?op}
[ -f "$IMG" ] || { echo "vol-file: no image $IMG" >&2; exit 2; }
LBA=$(sgdisk -i 2 "$IMG" 2>/dev/null | sed -n 's/^First sector: \([0-9]*\).*/\1/p')
[ -n "$LBA" ] || { echo "vol-file: $IMG has no partition 2" >&2; exit 2; }
DEV="$IMG?offset=$((LBA * 512))"
TYPE=$(blkid -p -O $((LBA * 512)) -o value -s TYPE "$IMG" 2>/dev/null || true)
[ "$TYPE" = ext4 ] || { echo "vol-file: partition 2 of $IMG is '${TYPE:-?}', not ext4 — not an install volume this tool can edit" >&2; exit 3; }

dbg() {   # <-w|""> <script lines...>
    local w=$1; shift; local f; f=$(mktemp)
    printf '%s\n' "$@" > "$f"
    debugfs $w -f "$f" "$DEV" 2>&1; local rc=$?; rm -f "$f"; return $rc
}
split() { D=$(dirname "$1"); B=$(basename "$1"); case "$B" in *" "*) echo "vol-file: file name with a space: $B" >&2; exit 2 ;; esac; }

case "$OP" in
test)
    split "${3:?path}"
    dbg "" "cd \"$D\"" "stat $B" | grep -q "^Inode:" ;;
get)
    split "${3:?path}"; OUT=${4:?host file}
    case "$OUT" in /*) ;; *) OUT="$PWD/$OUT" ;; esac
    rm -f "$OUT"
    dbg "" "cd \"$D\"" "dump $B $OUT" >/dev/null
    [ -f "$OUT" ] || { echo "vol-file: $3 not found in $IMG" >&2; exit 1; } ;;
put)
    SRC=${3:?host file}; split "${4:?path}"
    [ -f "$SRC" ] || { echo "vol-file: no host file $SRC" >&2; exit 2; }
    case "$SRC" in /*) ;; *) SRC="$PWD/$SRC" ;; esac
    out=$(dbg -w "cd \"$D\"" "rm $B" "write $SRC $B")
    printf '%s\n' "$out" | grep -q "Allocated inode" || { printf '%s\n' "$out" >&2; echo "vol-file: put $4 failed" >&2; exit 1; } ;;
rm)
    split "${3:?path}"
    dbg -w "cd \"$D\"" "rm $B" >/dev/null || true ;;
ls)
    dbg "" "ls -l \"${3:-/}\"" | grep -v '^debugfs' ;;
stat)
    dbg "" "stat \"${3:?path}\"" | grep -v '^debugfs' ;;
*)  sed -n '2,15p' "$0"; exit 2 ;;
esac
