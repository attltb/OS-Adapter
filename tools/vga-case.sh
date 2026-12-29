#!/usr/bin/env bash
# vga-case.sh — run ONE handful of fuzz cases on both axes and dump their frames.
#
#   tools/vga-case.sh vgafuzz-trio64 "078"           # one case, both axes
#   tools/vga-case.sh vgafuzz-trio64 "078 0BD 14B"   # a few
#   tools/vga-case.sh vgafuzz-trio64 off             # clear the gates
#
# WHY THIS AND NOT vga-frames.sh.  vga-frames.sh runs the WHOLE scenario and
# dumps the frames of the rows you name — 500 cases, ~5 minutes an axis, for one
# picture.  This gates the RUN as well (CASES.TXT, vgafuzz.c §CASES.TXT), so a
# single case takes seconds on both axes.  That is sound because a fuzz case
# reseeds from its own index and re-enters mode 0x03 first, so it builds the same
# machine alone as it does in sequence.
#
# ★NEVER JUDGE FROM A GATED RUN.  The report it leaves behind is missing every
# case the gate excluded, and vga-golden.sh reads a missing row as a difference.
# This tool is for LOOKING at pixels; the verdict still comes from a full
# tools/verify-vga.sh --ours + tools/vga-golden.sh check.  The gate files are
# removed at the end of every invocation so a later full run cannot inherit them.
#
# Output: build/frames/<scenario>/{ours,86box}/F<nn>.png  (same layout as
# vga-frames.sh, so tools/frame-diff.py and the eye see no difference).
set -u
cd "$(dirname "$0")/.."

name=${1:?usage: vga-case.sh <scenario> "<hex case ids>"|off}
what=${2:?usage: vga-case.sh <scenario> "<hex case ids>"|off}
ini=experiments/ini/video/$name.ini
[ -f "$ini" ] || { echo "vga-case: no ini for $name" >&2; exit 1; }

out=build/frames/$name
fixture=$(tools/config.py c-image-source "$ini")

part_off() {
    sfdisk -d "$1" 2>/dev/null |
        awk '/start=/{ s=$4; gsub(",","",s); if (s+0 > m) m = s+0 } END{ print (m+0) * 512 }'
}

# Both gates carry the same list: CASES.TXT decides what RUNS, DUMP.TXT what gets
# photographed.  Keeping them equal is the whole point — a case that runs but is
# not dumped costs time for nothing, and one dumped but not run yields no file
# and reads as a broken dumper.
put_gates() {   # $1 = image, $2 = list file ("" = remove both)
    [ -f "$1" ] || return 0
    local off; off=$(part_off "$1")
    [ "${off:-0}" -gt 0 ] || return 0
    if [ -n "$2" ]; then
        MTOOLS_SKIP_CHECK=1 mcopy -o -i "$1"@@"$off" "$2" ::/CASES.TXT 2>/dev/null
        MTOOLS_SKIP_CHECK=1 mcopy -o -i "$1"@@"$off" "$2" ::/DUMP.TXT  2>/dev/null
        echo "  $1 <- CASES/DUMP=$(cat "$2")"
    else
        MTOOLS_SKIP_CHECK=1 mdel -i "$1"@@"$off" ::/CASES.TXT 2>/dev/null || true
        MTOOLS_SKIP_CHECK=1 mdel -i "$1"@@"$off" ::/DUMP.TXT  2>/dev/null || true
        echo "  $1 -- gates removed"
    fi
}

# ★DESTRUCTIVE: wipes the per-axis frame directory before extracting, so a run
# for one case DELETES the frames of every case dumped before it.  That is right
# for a fresh comparison and wrong when you were still reading the last set —
# copy anything you care about out of build/frames/<scenario>/ first.
extract() {  # $1 = image, $2 = destination dir
    [ -f "$1" ] || { echo "  (no image $1)"; return 0; }
    local off; off=$(part_off "$1")
    [ "${off:-0}" -gt 0 ] || return 0
    rm -rf "$2"; mkdir -p "$2"
    MTOOLS_SKIP_CHECK=1 mcopy -n -i "$1"@@"$off" "::/F*.RAW" "$2/" 2>/dev/null
    local n; n=$(ls "$2"/*.RAW 2>/dev/null | wc -l)
    [ "$n" -eq 0 ] && { echo "  no frames in $1"; return 0; }
    tools/frame-raw2png.py "$2"/*.RAW -o "$2" && rm -f "$2"/*.RAW
}

# Resolved on each use: 86run.sh CREATES the oracle disk during the run, so a
# resolution done up front tests -f on a path that is not there yet and silently
# falls through to whichever 86box image happens to be newest.
orc_img() {
    local p="build/86box-$(basename "${fixture%.img}").img"
    [ -f "$p" ] || p=$(ls -t build/86box-installed-*.img 2>/dev/null | head -1)
    printf '%s' "$p"
}

ourimg=$(make --no-print-directory print-c-img CONFIG="$ini" 2>/dev/null)

# Build the fixture BEFORE injecting: a make that rebuilds it re-clones from the
# master and takes the gate files with it (vga-frames.sh pays for this lesson).
make --no-print-directory "$fixture" >/dev/null 2>&1 ||
    { echo "vga-case: fixture build failed ($fixture)" >&2; exit 1; }

if [ "$what" = "off" ]; then
    put_gates "$fixture" ""; put_gates "$ourimg" ""; put_gates "$(orc_img)" ""
    exit 0
fi

tmp=$(mktemp)
# The gates are removed even when the run below dies, so a crashed investigation
# cannot leave a fixture that silently runs 3 of 500 cases for the next session.
cleanup() {
    rm -f "$tmp"
    put_gates "$fixture" "" >/dev/null 2>&1 || true
    tools/prun.sh stop >/dev/null 2>&1 || true
    tools/86run.sh stop >/dev/null 2>&1 || true
}
trap cleanup EXIT
printf '%s\n' "$what" > "$tmp"

echo "=== gates"
put_gates "$fixture" "$tmp"

echo "=== $name : our axis"
tools/prun.sh stop >/dev/null 2>&1; sleep 1
: > /tmp/osa-run/default/log 2>/dev/null || true
# CASE_ENV — extra VAR=val for our axis (prun start passes them through).  The
# whole reason to gate a single case is to read a diagnostic that is far too
# loud for 500 of them; without this the tool can dump pixels but not say which
# code drew them.  e.g. CASE_ENV="RENDDBG=1".
tools/prun.sh start "$ini" ${CASE_ENV:-} >/dev/null 2>&1 || { echo "vga-case: our axis failed to start" >&2; exit 1; }
for _ in $(seq 1 "${CASE_ROUNDS:-60}"); do
    grep -qa '\] end' /tmp/osa-run/default/log 2>/dev/null && break
    sleep 2
done
tools/prun.sh stop >/dev/null 2>&1; sleep 1

echo "=== $name : 86Box oracle"
tools/86run.sh stop >/dev/null 2>&1; sleep 1
tools/86run.sh --config "$ini" --headless >/dev/null 2>&1
# Same end marker verify-vga.sh uses: the guest's report file gets its size at
# CLOSE, and the close is the scenario's last statement.  A screen-settle guess
# would fire on 86Box's black boot screen and stop the VM mid-boot.
for _ in $(seq 1 "${CASE_ROUNDS:-60}"); do
    sleep 2
    img=$(orc_img); [ -f "$img" ] || continue
    off=$(part_off "$img"); [ "${off:-0}" -gt 0 ] || continue
    sz=$(MTOOLS_SKIP_CHECK=1 mdir -i "$img"@@"$off" ::/ 2>/dev/null | awk '/^VGAREP/{print $3+0}')
    [ "${sz:-0}" -gt 0 ] && break
    pgrep -x 86Box >/dev/null || { echo "vga-case: 86Box died" >&2; break; }
done
tools/86run.sh stop >/dev/null 2>&1; sleep 1

echo "=== extracting frames"
extract "$ourimg"   "$out/ours"
extract "$(orc_img)" "$out/86box"
echo "[case] $out/{ours,86box}/"
