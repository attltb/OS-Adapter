#!/bin/bash
# tools/promote-direct.sh — write the C: a run left behind back into the master
# its ini boots from.  The ini is not touched: it already points at that master.
#
#   tools/promote-direct.sh <ini> [--run DIR] [--backup] [--dry-run]
#
#   <ini>       the ini of the run (its C: is `[disk.x] image = <master>`, a PLAIN .img
#               master — an .osad master is updated by promote-master.sh --update)
#   --run DIR   the run's machine folder whose disks/ holds the C: (default: the ini's
#               `make new` run image)
#   --backup    keep the old master as <master>.prev (overwrites an older .prev)
#   --dry-run   say what would be replaced, change nothing
#
# Use: make new CONFIG=<ini> → change the guest (e.g. add `SET BLASTER=…` to
# FDAUTO.BAT) → shut down → tools/promote-direct.sh <ini>.  The next run of
# <ini> (and of every other ini on the same master — they are listed) starts
# from the changed disk.  ★Promote BEFORE the next run of that ini: every run
# re-creates its run image from the master («열 때 리셋»).
#
# A new master under a new name + a new ini = tools/promote-master.sh.
set -euo pipefail

die() { echo "promote-direct: $*" >&2; exit 1; }

INI="" IMG="" BACKUP=0 DRY=0
while [ $# -gt 0 ]; do
    case "$1" in
        --run|--img) IMG=${2%/}; shift 2 ;;
        --backup)  BACKUP=1; shift ;;
        --dry-run) DRY=1; shift ;;
        -h|--help) sed -n '2,19p' "$0"; exit 0 ;;
        -*) die "unknown arg: $1" ;;
        *)  [ -z "$INI" ] || die "one ini only"; INI=$1; shift ;;
    esac
done
[ -n "$INI" ] || die "usage: promote-direct.sh <ini> [--run DIR] [--backup] [--dry-run]"
[ -f "$INI" ] || die "ini not found: $INI"

cd "$(dirname "$0")/.."
. tools/osa-paths.sh && osa_env_check   # masters/ 가 데이터 디스크 링크인지
INI=$(realpath --relative-to=. "$INI")

# ---- the master: the C: image section's image= ------------------------------
INST=$(tools/config.py instance-target "$INI" | tail -1)
C_SEC=$(tools/config.py get "$INI" "$INST.primary_master_target" 2>/dev/null || true)
case "$C_SEC" in IMG.*) ;; *) die "$INI: primary_master is not \`hdd <a [disk.*] of the ini>\` — no C: image" ;; esac
MASTER=$(tools/config.py get "$INI" "$C_SEC.image" 2>/dev/null || true)
[ -n "$MASTER" ] || die "[$C_SEC] has no image = <master> — nothing to write back to"
case "$MASTER" in
    experiments/masters/*) ;;
    *) die "[$C_SEC] image = $MASTER is not under experiments/masters/ — refusing to overwrite it" ;;
esac
[ -f "$MASTER" ] || die "master not found: $MASTER"
case "$MASTER" in *.osad) die "$MASTER is an .osad delta — use tools/promote-master.sh --update $INI" ;; esac

# ---- the disk ---------------------------------------------------------------
[ -n "$IMG" ] || IMG=$(make --no-print-directory -s print-machine-dir CONFIG="$INI")
[ -d "$IMG" ] || die "run machine folder not found: $IMG — run it first, or pass --run"
RUN_IMG=$IMG
IMG="$RUN_IMG/disks/$(echo "${C_SEC#IMG.}" | tr '[:lower:]' '[:upper:]').IMG"
[ -f "$IMG" ] || die "the run's C: copy not found: $IMG"
[ "$(realpath "$IMG")" != "$(realpath "$MASTER")" ] || die "the run's C: is the master itself"
for f in "$RUN_IMG" "$IMG"; do
    ABS=$(realpath "$f")
    if ps -eo args | grep -F -e "$ABS" -e "$f" | grep -v -e grep -e promote-direct >/dev/null; then
        die "a process still has $f on its command line (VMM / QEMU running?) — stop it first"
    fi
done
if cmp -s "$IMG" "$MASTER"; then
    echo "[promote-direct] $IMG is identical to $MASTER — nothing to do"; exit 0
fi
[ "$IMG" -nt "$MASTER" ] || die "$IMG is not newer than $MASTER — not a run of this master?"

echo "[promote-direct] disk  : $IMG  (modified $(date -r "$IMG" '+%F %T'))"
echo "[promote-direct] master: $MASTER  (modified $(date -r "$MASTER" '+%F %T')) ← replaced"
# Every ini that boots the same master starts from the new disk too — name them.
mapfile -t SHARERS < <(grep -rlE "^[[:space:]]*image[[:space:]]*=[[:space:]]*$MASTER[[:space:]]*(;.*)?$" \
                       experiments/ini 2>/dev/null | grep -vxF "$INI" || true)
if [ ${#SHARERS[@]} -gt 0 ]; then
    echo "[promote-direct] also boots this master (changes there too):"
    printf '    %s\n' "${SHARERS[@]}"
fi
[ $DRY = 1 ] && { echo "[promote-direct] --dry-run: nothing changed"; exit 0; }

# ---- write back: copy beside the master, check, then rename over it ---------
TMP="$MASTER.promote-tmp"
trap 'rm -f "$TMP"' EXIT
cp --reflink=auto --sparse=always "$IMG" "$TMP"
cmp -s "$IMG" "$TMP" || die "copy of $IMG does not match — master left as it was"
if [ $BACKUP = 1 ]; then
    mv -f "$MASTER" "$MASTER.prev"
    echo "[promote-direct] old master kept as $MASTER.prev"
fi
mv -f "$TMP" "$MASTER"
trap - EXIT
# the machine's NVRAM (period BIOS settings) travels with the master
for f in CMOS.BIN CMOSREAL.BIN; do
    if [ -f "$RUN_IMG/$f" ]; then
        mkdir -p "${MASTER%.*}.nvram"
        cp "$RUN_IMG/$f" "${MASTER%.*}.nvram/$f"
        echo "[promote-direct] nvram: ${MASTER%.*}.nvram/$f"
    fi
done
echo "[promote-direct] done — next run of $INI starts from this disk"
