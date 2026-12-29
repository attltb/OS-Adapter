#!/bin/bash
# tools/promote-master.sh — turn the disk a run left behind into an installed
# master + an ini that boots it, the same machine in every other respect.
#
#   tools/promote-master.sh --from <ini the run used> --name <name> [options]
#   tools/promote-master.sh --update <ini> [--run DIR]
#
#   --from INI     the ini of the run that installed (e.g. experiments/ini/msdos/cirrus/install.ini)
#   --name NAME    new ini = experiments/ini/<INI's folder>/NAME.ini
#                  — or a path under experiments/ini/: --name win31/cirrus/bare
#                  = experiments/ini/win31/cirrus/bare.ini (folder made if new;
#                  a leading experiments/ini/ and a trailing .ini are dropped)
#   --master M     master = experiments/masters/installed/M.img (default: the
#                  ini's path under experiments/ini/, «/» → «-», first part
#                  upper-cased: win31/cirrus/bare → WIN31-cirrus-bare)
#   --run DIR      the run's machine folder (default: see below; --img is the old name)
#   --desc TEXT    [experiment] description (default: from INI's, marked as promoted)
#   --lib-state    also keep what the guest wrote to library disks (doskit, winkit …) with the
#                  master.  Off by default: it freezes a full copy of each written library disk
#                  (8 GB for winkit) in experiments/masters/libbase/, even for a few KB of writes.
#                  Without it those writes are dropped, and the promote says so.
#   --dir D        put the ini in experiments/ini/D/ instead of INI's folder
#                  (the same as --name D/NAME — not both)
#
# The disk: a run writes its guest's C: into the run copy of the ini's C: image
# (docs/platform/DESIGN-GUEST-DISK.md) — the run's machine folder `<run>/disks/C.IMG`
# (docs/platform/DESIGN-INSTALL-LAYOUT.md):
#   make new          →  `make print-machine-dir CONFIG=INI`    (build/run/<key>/)
#   prun              →  the same with RUN_ROOT=build/run-headless (tools/osa-runlib.sh) — pass --run
# --run names the machine folder; its disks/ holds the C:, its CMOS.BIN · CMOSREAL.BIN the NVRAM.
# (A `make new-qemu` run keeps its C: inside the appliance's exFAT Data partition —
#  not promotable from here yet.)
# ★Promote BEFORE the next run of the same ini: every run re-creates its run copies
# («열 때 리셋»).  Refuses while a VMM / QEMU still has the disk open.
#
# The master: the C: image as an .osad delta + the machine's NVRAM (CMOS.BIN ·
# CMOSREAL.BIN from the run's machine folder) in <master>.nvram/ — a period BIOS keeps its
# settings there.
#
# The ini: INI copied through tools/repro-ini.awk in promote mode — only the C:
# image section (the [disk.*] on primary_master) becomes `image = <master>`, and
# initial_state= goes.
# Everything else is INHERITED VERBATIM: the guest's ram / cpu_model,
# video / addon3d, system_bios / video_bios, sound slots, topology, every other disk
# (a kit disk on primary_slave stays, none is added) and media.  That is then
# CHECKED, not trusted: every section and key of the two inis is compared and any
# difference outside those three edits aborts (and removes the half-made files).
#
# Nothing existing is overwritten — an ini or master of that name refuses.
#
# --update INI   the other direction: INI already boots a master ([disk.*] image =
#   experiments/masters/...), you ran it and changed the guest (installed
#   an app, set it up), and want THAT to be the master now — no new ini.  The
#   run's C: (found as above, or --run) is copied over INI's own master; the
#   ini itself is untouched except one dated «; UPDATED» line above its first
#   section.  Refuses when the run image is not newer than the master (nothing
#   ran since), when its size differs (not a copy of this master), and when any
#   ini under experiments/ini* that uses the same master has initial_state= (a
#   snapshot remembers the old disk).  Other inis sharing the master are listed
#   — they get the new disk too.  The old master is not kept.
set -euo pipefail

die() { echo "promote-master: $*" >&2; exit 1; }

FROM="" NAME="" MASTER_NAME="" IMG="" DESC="" DIR="" UPDATE="" LIB_STATE=""
while [ $# -gt 0 ]; do
    case "$1" in
        --from)   FROM=$2; shift 2 ;;
        --name)   NAME=$2; shift 2 ;;
        --master) MASTER_NAME=$2; shift 2 ;;
        --run|--img) IMG=${2%/}; shift 2 ;;
        --desc)   DESC=$2; shift 2 ;;
        --dir)    DIR=$2; shift 2 ;;
        --update) UPDATE=$2; shift 2 ;;
        --lib-state) LIB_STATE=1; shift ;;
        -h|--help) sed -n '2,51p' "$0"; exit 0 ;;
        *) die "unknown arg: $1" ;;
    esac
done
# INI's run machine folder — make new / prun (pass --run for a prun run)
find_run_img() {
    local G
    G=$(make --no-print-directory -s print-machine-dir CONFIG="$1")
    [ -d "$G" ] || die "no run machine folder for $1 (looked for $G) — pass --run"
    echo "$G"
}
# the C: image of INI ([disk.x] of `primary_master = hdd x`, else of virtio_blk1 — as config.py names it: IMG.x) and its run copy in the run's disks/
c_section() {
    local inst; inst=$(tools/config.py instance-target "$1" | tail -1)
    local sec; sec=$(tools/config.py get "$1" "$inst.primary_master_target" 2>/dev/null || true)
    # §promote-virtio — a VirtIO-booted machine (xp-pv: no IDE C:) has its C: on the first VirtIO block slot
    [ -n "$sec" ] || sec=$(tools/config.py get "$1" "$inst.virtio_blk1_target" 2>/dev/null || true)
    case "$sec" in IMG.*) echo "$sec" ;; *) die "$1: primary_master / virtio_blk1 is not \`hdd <a [disk.*] of the ini>\` — no C: image" ;; esac
}
c_run_copy() {   # <run dir> <IMG.x>
    echo "$1/disks/$(echo "${2#IMG.}" | tr '[:lower:]' '[:upper:]').IMG"
}
# the run's NVRAM → <master>.nvram/ (only files that exist)
save_nvram() {   # <run dir> <master>
    local nv f; nv="${2%.*}.nvram"
    for f in CMOS.BIN CMOSREAL.BIN; do
        if [ -f "$1/$f" ]; then
            mkdir -p "$nv"
            cp "$1/$f" "$nv/$f"
            echo "[promote] nvram: $nv/$f"
        fi
    done
}
# refuse while a VMM / QEMU has the disk on its command line
check_not_open() {
    local abs; abs=$(realpath "$1")
    if ps -eo args | grep -F -e "$abs" -e "$1" | grep -v -e grep -e promote-master >/dev/null; then
        die "a process still has $1 on its command line (VMM / QEMU running?) — stop it first"
    fi
}

if [ -n "$UPDATE" ]; then
    [ -z "$FROM$NAME$MASTER_NAME$DESC$DIR" ] || die "--update takes only --run"
    [ -f "$UPDATE" ] || die "ini not found: $UPDATE"
    cd "$(dirname "$0")/.."
    . tools/osa-paths.sh && osa_env_check
    INI=$(realpath --relative-to=. "$UPDATE")
    C_SEC=$(c_section "$INI")
    MASTER=$(tools/config.py get "$INI" "$C_SEC.image" 2>/dev/null || true)
    [ -n "$MASTER" ] || die "[disk.${C_SEC#IMG.}] has no image = — $INI has no master to update (use --from)"
    case "$MASTER" in experiments/masters/*) ;; *) die "[disk.${C_SEC#IMG.}] image = '$MASTER' is not under experiments/masters/" ;; esac
    [ -f "$MASTER" ] || die "master not found: $MASTER"

    [ -n "$IMG" ] || IMG=$(find_run_img "$INI")
    [ -d "$IMG" ] || die "machine folder not found: $IMG"
    RUN_IMG=$IMG
    IMG=$(c_run_copy "$RUN_IMG" "$C_SEC")
    [ -f "$IMG" ] || die "the run's C: copy not found: $IMG"
    echo "[update] disk  : $IMG  (modified $(date -r "$IMG" '+%F %T'))"
    echo "[update] master: $MASTER  (modified $(date -r "$MASTER" '+%F %T'))"
    [ "$IMG" -nt "$MASTER" ] || die "$IMG is not newer than the master — nothing ran since it was made?"
    # §master-delta: an .osad master's size is its delta's; compare the disk it expands to.
    OSAD=$(python3 -c "import sys;sys.path.insert(0,'tools');import osad;print(1 if osad.is_osad(sys.argv[1]) else '')" "$MASTER")
    if [ -n "$OSAD" ]; then
        MSIZE=$(python3 -c "import sys;sys.path.insert(0,'tools');import osad;print(osad.read_header(sys.argv[1])['total'])" "$MASTER")
    else
        MSIZE=$(stat -c %s "$MASTER")
    fi
    [ "$(stat -c %s "$IMG")" = "$MSIZE" ] \
        || die "$IMG and $MASTER differ in size — not a run copy of this master"
    check_not_open "$RUN_IMG"
    check_not_open "$IMG"
    check_not_open "$MASTER"

    # every ini that boots this master gets the new disk
    mapfile -t USERS < <(grep -rlE "^[[:space:]]*image[[:space:]]*=[[:space:]]*$MASTER[[:space:]]*(;.*)?$" experiments/ini* --include='*.ini' | sort)
    SNAP=()
    for u in "${USERS[@]}"; do
        grep -qE '^[[:space:]]*initial_state[[:space:]]*=' "$u" && SNAP+=("$u")
    done
    [ ${#SNAP[@]} -eq 0 ] || die "these inis resume a snapshot on $MASTER — the new disk would not match it: ${SNAP[*]}"

    TMP="$MASTER.updating"
    trap 'rm -f "$TMP"; exit 1' ERR INT TERM
    if [ -n "$OSAD" ]; then
        # The new delta keeps the old one's parent.  A master that is itself some other
        # delta's parent cannot change under it (that delta's parent_sha would break).
        read -r PARENT KIDS < <(python3 - "$MASTER" <<'PY'
import sys, glob, os
sys.path.insert(0, 'tools'); import osad
m = os.path.realpath(sys.argv[1]); h = osad.read_header(m)
par = str(osad.parent_abspath(m, h)) if h.get('parent') else '-'
kids = []
for d in glob.glob('experiments/masters/**/*.osad', recursive=True):
    try:
        dh = osad.read_header(d)
        if dh.get('parent') and os.path.realpath(str(osad.parent_abspath(d, dh))) == m: kids.append(d)
    except Exception: pass
print(par, ','.join(kids) or '-')
PY
)
        [ "$KIDS" = - ] || die "$MASTER is the parent of other deltas ($KIDS) — updating it would break them"
        if [ "$PARENT" = - ]; then tools/osad.py make "$TMP" "$IMG"
        else tools/osad.py make "$TMP" "$IMG" --parent "$PARENT"; fi
        tools/osad.py verify "$TMP" "$IMG" || die "$TMP does not expand to $IMG"
    else
        cp --reflink=auto --sparse=always "$IMG" "$TMP"
        cmp -s "$IMG" "$TMP" || die "copy of $IMG does not match"
    fi
    mv -f "$TMP" "$MASTER"
    save_nvram "$RUN_IMG" "$MASTER"
    trap - ERR INT TERM
    STAMP="; UPDATED $(date '+%F %T') — tools/promote-master.sh --update: master ← $IMG ($(date -r "$IMG" '+%F %T'))"
    awk -v l="$STAMP" '!done && /^\[/{ print l; print ""; done=1 } { print }' "$INI" > "$INI.tmp" && mv "$INI.tmp" "$INI"

    echo "[update] master replaced ($(du -h "$MASTER" | cut -f1)); $INI got an UPDATED line"
    if [ ${#USERS[@]} -gt 1 ]; then
        echo "[update] other inis on this master (they boot the new disk too):"
        printf '    %s\n' "${USERS[@]}" | grep -vxF "    $INI"
    fi
    exit 0
fi

[ -n "$FROM" ] || die "--from required"
[ -n "$NAME" ] || die "--name required"
[ -f "$FROM" ] || die "ini not found: $FROM"
# --name may carry the folder: [experiments/ini/]D/NAME[.ini] = --dir D --name NAME
NAME=${NAME#experiments/ini/}; NAME=${NAME%.ini}
if [[ $NAME == */* ]]; then
    [ -z "$DIR" ] || die "--name $NAME already names the folder — drop --dir"
    DIR=${NAME%/*}; NAME=${NAME##*/}
fi
[[ $NAME =~ ^[A-Za-z0-9._-]+$ ]] || die "--name: letters, digits, . _ - only (and / between folders)"
if [ -n "$DIR" ]; then
    [[ $DIR =~ ^[A-Za-z0-9._-]+(/[A-Za-z0-9._-]+)*$ ]] && [[ /$DIR/ != */../* && /$DIR/ != */./* ]] \
        || die "folder '$DIR': names of letters, digits, . _ - joined by /, no . or .."
fi

cd "$(dirname "$0")/.."
. tools/osa-paths.sh && osa_env_check   # masters/ 가 데이터 디스크 링크인지

FROM=$(realpath --relative-to=. "$FROM")
case "$FROM" in experiments/ini/*) ;; *) die "--from must be under experiments/ini/ ($FROM)" ;; esac
if [ -n "$DIR" ]; then OUTDIR="experiments/ini/$DIR"; else OUTDIR=$(dirname "$FROM"); fi
INI="$OUTDIR/$NAME.ini"
# default master name = the ini's path: win31/cirrus/bare → WIN31-cirrus-bare
REL=${INI#experiments/ini/}; REL=${REL%.ini}
AUTO_MASTER=$(echo "${REL%%/*}" | tr '[:lower:]' '[:upper:]')
[[ $REL == */* ]] && AUTO_MASTER="$AUTO_MASTER-$(echo "${REL#*/}" | tr / -)"
MASTER_NAME=${MASTER_NAME:-$AUTO_MASTER}
[[ $MASTER_NAME =~ ^[A-Za-z0-9._-]+$ ]] || die "--master: letters, digits, . _ - only"
# §master-delta: a master is an .osad delta (tools/osad.py) — against the master FROM was
# opened from when there is one, else a standalone «non-zero chunks only» image.
MASTER="experiments/masters/installed/$MASTER_NAME.osad"
[ -e "$INI" ]    && die "$INI already exists"
[ -e "$MASTER" ] && die "$MASTER already exists"
[ -e "${MASTER%.osad}.img" ] && die "${MASTER%.osad}.img already exists"

# ---- the disk ---------------------------------------------------------------
[ -n "$IMG" ] || IMG=$(find_run_img "$FROM")
[ -d "$IMG" ] || die "machine folder not found: $IMG"
RUN_IMG=$IMG
C_SEC=$(c_section "$FROM")
IMG=$(c_run_copy "$RUN_IMG" "$C_SEC")
[ -f "$IMG" ] || die "the run's C: copy not found: $IMG"
echo "[promote] disk: $IMG  (modified $(date -r "$IMG" '+%F %T'))"
check_not_open "$RUN_IMG"
check_not_open "$IMG"

# ---- the ini ----------------------------------------------------------------
MAIN_SEC=$(tools/config.py instance-target "$FROM" | tail -1)
[ -n "$MAIN_SEC" ] || die "$FROM does not read"

FROM_DESC=$(tools/config.py get "$FROM" experiment.description 2>/dev/null || true)
DESC=${DESC:-"${FROM_DESC:-$NAME} — 설치 완료 상태 (promote-master, $(date +%F))"}
ORIGIN="tools/promote-master.sh --from $FROM --name $REL"
[ "$MASTER_NAME" != "$AUTO_MASTER" ] && ORIGIN="$ORIGIN --master $MASTER_NAME"
HEADER="; $INI — generated by tools/promote-master.sh
;
; The disk $(basename "$FROM") left behind ($IMG, $(date -r "$IMG" '+%F %T')),
; frozen as $MASTER.  Same machine as $FROM — host, guest RAM/cores/CPU,
; video card, BIOS / VBIOS, sound, every other disk and medium are its keys,
; copied and checked key by key; only the C: image and [experiment] differ.
;
; ORIGIN — to rebuild, run $FROM to the same point, then:
;   $ORIGIN

"
mkdir -p "$OUTDIR" experiments/masters/installed
cleanup() { rm -f "$INI" "$MASTER" experiments/masters/installed/"$MASTER_NAME".*.osad; rm -rf "${MASTER%.osad}.nvram"; }
trap 'cleanup; exit 1' ERR INT TERM
awk -v header="$HEADER" -v name="$NAME" -v desc="$DESC" \
    -v cdisk="disk.${C_SEC#IMG.}" -v img="$MASTER" \
    -v snap="" -v floppy="" -v promote=1 \
    -f tools/repro-ini.awk "$FROM" > "$INI"

# ---- inheritance check: every key of FROM must be in INI unchanged ----------
python3 - "$FROM" "$INI" "disk.${C_SEC#IMG.}" "$MASTER" <<'EOF' || { cleanup; exit 1; }
import configparser, sys
src, dst, cdisk, master = sys.argv[1:]
def load(p):
    c = configparser.ConfigParser(inline_comment_prefixes=(";", "#"), comment_prefixes=(";", "#"),
                                  interpolation=None)
    c.optionxform = str
    c.read(p)
    return {s: dict(c[s]) for s in c.sections()}
a, b = load(src), load(dst)
bad = []
if set(a) != set(b):
    bad.append(f"sections differ: only in source {sorted(set(a)-set(b))}, only in new {sorted(set(b)-set(a))}")
C_DROP = {"image", "size_mb", "blank_style"}
for s in sorted(set(a) & set(b)):
    x, y = dict(a[s]), dict(b[s])
    if s == "experiment":
        for k in ("name", "description"): x.pop(k, None); y.pop(k, None)
    if s == cdisk:
        for k in C_DROP: x.pop(k, None)
        if y.pop("image", None) != master:   bad.append(f"[{s}] image != {master}")
    if s == "machine":
        x.pop("initial_state", None)
    if s.startswith("disk."):           # a library disk's saved state is the master's, not FROM's
        x.pop("state", None); y.pop("state", None)
    for k in sorted(set(x) | set(y)):
        if x.get(k) != y.get(k):
            bad.append(f"[{s}] {k}: source={x.get(k)!r} new={y.get(k)!r}")
if bad:
    print("promote-master: inheritance check FAILED:", *bad, sep="\n  ", file=sys.stderr)
    sys.exit(1)
EOF
# the derived views the VMM actually gets must match too
for v in setup-ini topology-ini kvm-host-disks; do   # (C: is `image = C.IMG` either way)
    a=$(tools/config.py "$v" "$FROM") || die "config.py $v $FROM failed"
    b=$(tools/config.py "$v" "$INI")  || { cleanup; die "config.py $v $INI failed"; }
    [ "$a" = "$b" ] || { cleanup; die "derived $v differs between $FROM and $INI"; }
done

# ---- the master -------------------------------------------------------------
PARENT=$(tools/config.py get "$FROM" "$C_SEC.image" 2>/dev/null || true)
case "$PARENT" in experiments/masters/*) ;; *) PARENT="" ;; esac
if [ -n "$PARENT" ] && { [ ! -f "$PARENT" ] || \
     [ "$(python3 -c "import sys;sys.path.insert(0,'tools');import osad;print(osad.read_header(sys.argv[1])['total'] if osad.is_osad(sys.argv[1]) else __import__('os').path.getsize(sys.argv[1]))" "$PARENT")" != "$(stat -c %s "$IMG")" ]; }; then
    echo "[promote] $PARENT is not a usable parent (missing / other size) — standalone delta"
    PARENT=""
fi
tools/osad.py make "$MASTER" "$IMG" ${PARENT:+--parent "$PARENT"} || { cleanup; die "osad make failed"; }
tools/osad.py verify "$MASTER" "$IMG" || { cleanup; die "$MASTER does not expand to $IMG"; }
save_nvram "$RUN_IMG" "$MASTER"

# ---- library-disk state (§master-delta) ----------------------------------------
# A kind = guest library disk's guest writes (this run's §lib-cow overlay) are kept with
# the master as a delta against a frozen copy of the library version the run used, and
# the new ini's section points at it (`state =`).  tools/osad.py save-lib-states.
# Only with --lib-state: the frozen copy costs the whole library disk (see the header).
if [ -n "$LIB_STATE" ]; then
    tools/osad.py save-lib-states "$FROM" "$RUN_IMG" "experiments/masters/installed/$MASTER_NAME" "$INI" \
        || { cleanup; die "library state save failed"; }
else
    for L in $(tools/config.py lib-copies "$FROM" 2>/dev/null); do
        OVL="$RUN_IMG.lib/$(basename "$L").cow.map"
        [ -f "$OVL" ] && python3 -c "import sys;sys.exit(0 if any(open(sys.argv[1],'rb').read()) else 1)" "$OVL" \
            && echo "[promote] guest writes to $(basename "$L") NOT kept (--lib-state keeps them)"
    done
fi
trap - ERR INT TERM

echo "[promote] master: $MASTER ($(du -h "$MASTER" | cut -f1)${PARENT:+, delta against $PARENT})"
echo "[promote] ini   : $INI"
echo "[promote] inherited from $FROM (checked):"
for k in "host.ram_mb" "host.smp" "$MAIN_SEC.ram_mb" "$MAIN_SEC.smp" "$MAIN_SEC.cpu" \
         "$MAIN_SEC.video" "$MAIN_SEC.system_bios" "$MAIN_SEC.video_bios" "$MAIN_SEC.addon3d"; do
    printf '    %-28s %s\n' "$k" "$(tools/config.py get "$INI" "$k" 2>/dev/null || echo '(unset = default)')"
done
# Boot order comes from the ini's `priority` (re-baked into /BOOT.INI every run).
BPRI=$(tools/config.py get "$INI" "$MAIN_SEC.priority" 2>/dev/null || true)
echo "    boot order (ini priority) ${BPRI:-(none)}"
case "$BPRI" in 0x[eE]*|0x00*) echo "    ★first entry is a CD / floppy — the installer medium boots first if it is still inserted (change it in Setup)";; esac
echo "  run:  tools/prun.sh start $INI    |    make new CONFIG=$INI"
