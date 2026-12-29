#!/usr/bin/env bash
# tools/disks/build-disk.sh — bake one library disk: experiments/lib/<name>/ → experiments/lib/<name>.img
#
#   tools/disks/build-disk.sh <name>          build the image
#   tools/disks/build-disk.sh --stamp <name>  print the content signature (Makefile's stamp)
#   tools/disks/build-disk.sh --list          print every buildable disk name
#
# The rule (docs/platform/DESIGN-MEDIA-LIBRARY.md §만드는 규칙):
#   experiments/lib/<name>/     the disk's content, as is (or the folder OSA_ASSET_<name> names —
#                               tools/assets.py).  Top-level entries whose
#                               name starts with «__» are NOT put on the disk
#                               (materials: archives, unpacked drivers, notes).
#   experiments/lib/<name>.img  the built image, right beside its folder.
#   tools/disks/<name>/         optional, tracked: disk.ini (+ build.sh, materials).
#                               Absent → kind = media, size = auto, no build step.
#
# disk.ini — [disk] section:
#   kind   = media   GPT + one ext4 partition, picker-only          (default)
#            guest   MBR + one FAT16 partition, attached to a guest slot
#            image   build.sh writes the image itself (no folder baking)
#   fs     = fat16 | fat32      (guest; default fat16 — DOS·Win3.x read only FAT16 · fat32 = Win95 OSR2/98)
#   size   = auto | <N>M | <N>G    (media/guest; auto = content + 15 % + 64 MiB)
#   label  = volume label           (default: the name upper-cased, ≤ 11 chars for FAT)
#   build  = <script>               run first: media/guest → `<script> <folder>` (installs
#                                   generated files INTO the folder); image → `<script> <out.img>`
#   guid   = <GPT partition GUID>   (media; default = computed from the name, tools/assets.py —
#                                   so a run that attaches the folder needs no image)
#   signature · volser = <8 hex digits>   (guest; the MBR signature and FAT serial — same default rule:
#                                   snapshots and machines know the disk by them, so a new bake keeps them)
#   inputs = <path> …               extra paths whose change rebuilds the disk (stamp)
# [get] section = where the content comes from: tools/assets.py.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd); cd "$ROOT"
LIB=experiments/lib
die() { echo "build-disk: $*" >&2; exit 1; }

# disk.ini value (empty when the file or key is missing)
dini() {   # dini <name> <key>
    local f=tools/disks/$1/disk.ini
    [ -f "$f" ] || return 0
    awk -v k="$2" -F'=' '
        /^[[:space:]]*\[/ { sec = $0; gsub(/[][[:space:]]/, "", sec); next }
        sec == "disk" && $1 ~ "^[[:space:]]*" k "[[:space:]]*$" {
            v = substr($0, index($0, "=") + 1); sub(/[;#].*/, "", v)
            gsub(/^[[:space:]]+|[[:space:]]+$/, "", v); print v; exit }' "$f"
}
kind_of() { local k; k=$(dini "$1" kind); echo "${k:-media}"; }
fs_of()   { local f; f=$(dini "$1" fs);   echo "${f:-fat16}"; }

if [ "${1:-}" = "--list" ]; then
    { for d in "$LIB"/*/; do [ -d "$d" ] && basename "$d"; done
      for d in tools/disks/*/; do [ -f "$d/disk.ini" ] && basename "$d"; done; } |
        sort -u
    exit 0
fi

STAMP=0
[ "${1:-}" = "--stamp" ] && { STAMP=1; shift; }
NAME=${1:?usage: build-disk.sh [--stamp] <name> | --list}
case "$NAME" in */*|.*|__*) die "bad disk name '$NAME'";; esac
SRC=$(tools/assets.py dir "$NAME"); OUT=$LIB/$NAME.img; DEF=tools/disks/$NAME
KIND=$(kind_of "$NAME")
case "$KIND" in media|guest|image) ;; *) die "$NAME: unknown kind '$KIND'";; esac

BUILD=$(dini "$NAME" build)
GUID=; case "$KIND" in media) GUID=$(tools/assets.py guid "$NAME");; guest) GUID=$(tools/assets.py signature "$NAME");; esac

if [ "$STAMP" = 1 ]; then
    # Content folder (big — the data disk): path + size + mtime of every file, and every
    # directory by path only (a directory's mtime moves whenever an entry is written into it,
    # which says nothing the file list does not).  The __ materials are included — cheap, and
    # a material change usually means the content changed too.
    # Definition + declared inputs (small, tracked): CONTENT hashes, not mtimes — a build step
    # may rewrite tracked files with the same bytes (the FreeDOS kernel make regenerates
    # hdr/version.h and its tracked kernel.exe), which must not loop the stamp.
    trk() { git ls-files -z "$@" | xargs -0 -r sha1sum; }
    # disk.ini counts by its [disk] keys only (last line): [get] says nothing about the image.
    { if [ -d "$SRC" ]; then find "$SRC" -type f -printf '%P\t%s\t%T@\n'; find "$SRC" -type d -printf '%P/\n'; fi
      [ -d "$DEF" ] && trk "$DEF" ":!$DEF/disk.ini"
      [ "$KIND" = guest ] && trk tools/disks/build-$(fs_of "$NAME").sh    # the baker decides the layout
      for p in $(dini "$NAME" inputs); do
          if [ -d "$p" ]; then trk "$p"
          elif [ -e "$p" ]; then stat -c '%n	%s	%Y' "$p"; else echo "missing $p"; fi
      done
      echo "$KIND $(fs_of "$NAME") $(dini "$NAME" size) $(dini "$NAME" label) $BUILD $(dini "$NAME" inputs) $GUID"; } 2>/dev/null | LC_ALL=C sort | sha1sum
    exit 0
fi

if [ "$KIND" = image ]; then
    [ -n "$BUILD" ] || die "$NAME: kind = image needs build = <script>"
    "$DEF/$BUILD" "$ROOT/$OUT"     # absolute — a build step may cd (build-kernel.sh does)
    [ -f "$OUT" ] || die "$NAME: $BUILD did not write $OUT"
    exit 0
fi

[ -d "$SRC" ] || { tools/assets.py | sed -n "/^$NAME /,/^[^ ]/{/^$NAME \|^ /p}" >&2; die "$NAME: no content folder $SRC"; }
[ -n "$BUILD" ] && "$DEF/$BUILD" "$SRC"

# The disk's view of the folder: every top-level entry except «__*».  A staging dir of
# hard links on the SAME filesystem as the folder — no bytes are copied, however big.
STAGE=$(dirname "$SRC")/.stage-$NAME
rm -rf "$STAGE"; mkdir -p "$STAGE"
NEW=$OUT.new        # moved into place when whole: a failed bake must not leave an image make takes for a good one
trap 'rm -rf "$STAGE" "$NEW"' EXIT
shopt -s dotglob nullglob
for e in "$SRC"/*; do
    case "$(basename "$e")" in __*) continue;; esac
    cp -al "$e" "$STAGE/"
done

SIZE=$(dini "$NAME" size); SIZE=${SIZE:-auto}
if [ "$SIZE" = auto ]; then
    used=$(du -sb "$STAGE" | cut -f1)
    SIZE="$(( (used + used * 15 / 100 + 64 * 1048576 + 1048575) / 1048576 ))M"
fi
LABEL=$(dini "$NAME" label); LABEL=${LABEL:-$(echo "$NAME" | tr '[:lower:]' '[:upper:]')}

case "$KIND" in
media) tools/build-test-fs.sh --gpt --guid "$GUID" ext4 "$NEW" "$SIZE" "$LABEL" "$STAGE" ;;
guest) FS=$(fs_of "$NAME")
       case "$FS" in fat16|fat32) ;; *) die "$NAME: unknown fs '$FS'";; esac
       DISK_SIG=${GUID% *} DISK_VOLSER=${GUID#* } tools/disks/build-$FS.sh "$NEW" "$SIZE" "${LABEL:0:11}" "$STAGE" ;;
esac
mv -f "$NEW" "$OUT"
