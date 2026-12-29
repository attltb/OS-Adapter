#!/bin/bash
# tools/wnew.sh — `make new` on Windows (Git Bash): one experiment ini → its machine folder, remade → the VMM in a
# window on it, the log in the terminal and beside the run.  The same steps and the same places as `make new`:
#
#   build/run/<key>/          the machine folder (tools/make-machine-dir.sh — SETUP · TOPOLOGY · CMOS · disks/ = OSA_POOL)
#   build/run/<key>.lib/      the library disks' per-run overlays (tools/run-lib-disks.sh — doskit · winkit: read-only
#                             base + :cow overlay, reset at open; picker-only ones: overlay/ = OSA_MEDIA_OVERLAY_DIR)
#   build/run/<key>/disks/    the guest images NOT copied (RUN_GUEST_COW · src/guest/disk/disk.c §run-cow): each X.IMG is
#                             a stand-in, X.IMG.cowbase names the master's expanded image in build/osad-cache (read-only),
#                             the guest's writes go to X.IMG.cow.data/.map — reset at open, kept with --keep.  (A 4 GB
#                             copy took ~60 s per run on this PC's HDD.)  Mounting the stand-in shows nothing.
#   build/run/<key>.log       this run's log (earlier ones in <key>.logs/, newest 20)
#   key = the ini path: experiments/ini/msdoskr/trio64/bench.ini → msdoskr/trio64/bench
#
#   wnew <ini> [VAR=val …]          remake the machine from the ini and run it (a user snapshot in the old run is moved
#                                   to build/run/kept/ first — tools/run-keep.sh, as `make new`)
#   wnew --keep <ini> [VAR=val …]   open the run as it stands (disks · CMOS · snapshots · library overlays) = KEEP=1
#   VAR=val                         run knobs for the VMM (CPU=HYBRID · JIT_PACE=0 · KEYLOG=1 …) — or set them before
#
#   WNEW_EXE   the program (default build/win/osa-vmm.exe · build/win/osa-vmm-debug.exe for symbols)
#
# Not `make new`: no build here (build the exe first: osa-run 'tools/win-vmm-build.sh'), and the library images are
# not baked here — they are build outputs of the Linux side (experiments/lib/<name>.img, tools/disks/build-disk.sh).
# Library disks: tools/win-lib-disks.sh — doskit · winkit as images (+ :cow overlay) · picker-only ones (kind = media) as
# the FOLDER they were baked from (§folder-vol · no ext4 on Windows).
set -u
R=$(cd "$(dirname "$0")/.." && pwd)
EXE=${WNEW_EXE:-$R/build/win/osa-vmm.exe}
OSARUN=$("$R/tools/osa-tool.sh" osa-run) || exit 1

KEEP=""
[ "${1:-}" = --keep ] && { KEEP=1; shift; }
INI=${1:-}; [ -n "$INI" ] || { sed -n 2,25p "$0"; exit 2; }
shift
INI=${INI//\\//}
[ -f "$INI" ] || [ -f "$R/$INI" ] || { echo "[wnew] no ini $INI"; exit 1; }
[ -f "$INI" ] && INI=$(realpath --relative-to="$R" "$INI")
[ -f "$EXE" ] || { echo "[wnew] no $EXE (osa-run 'tools/win-vmm-build.sh')"; exit 1; }
for kv in "$@"; do case "$kv" in *=*) ;; *) echo "[wnew] not VAR=val: $kv"; exit 1 ;; esac; done
cd "$R" || exit 1

# the Makefile's RUN_KEY: experiments/ini/a/b.ini → a/b
KEY=${INI#./}; KEY=${KEY#experiments/ini/}; KEY=${KEY#experiments/}; KEY=${KEY%.ini}; KEY=${KEY%.INI}
RUN=build/run/$KEY
LIBDIR=$RUN.lib
LIST=$LIBDIR.disks
LOG=$RUN.log

if tasklist //FI "IMAGENAME eq $(basename "$EXE")" 2>/dev/null | grep -qi "$(basename "$EXE")"; then
    echo "[wnew] ★$(basename "$EXE") is running already — two machines fight over the cores (and the same run folder)."
    echo "[wnew]   close it first, or run anyway with WNEW_OVERLAP=1"
    [ "${WNEW_OVERLAP:-0}" = 1 ] || exit 1
fi

# machine folder — the Linux tools, in MSYS2 (python · config.py), as `wbox make` runs them
mkdir -p "$(dirname "$RUN")"
"$OSARUN" "cd '$(cygpath -u "$R")' &&     ${KEEP:+: }tools/run-keep.sh '$RUN' '$INI' &&     RUN_GUEST_COW=1 tools/make-machine-dir.sh --config '$INI' ${KEEP:+--keep} '$RUN'"     || { echo "[wnew] making the run failed (above)"; exit 1; }
[ -f "$RUN/.ini-stamp" ] || { echo "[wnew] $RUN was not made"; exit 1; }
# the library disks (doskit · winkit images + overlay · media as their source folders) — tools/win-lib-disks.sh
LIBOUT=$(tools/win-lib-disks.sh "$INI" "$LIBDIR" ${KEEP:+keep}) || { echo "[wnew] library disks failed (above)"; exit 1; }
HD=$(sed -n 's/^HD=//p' <<< "$LIBOUT"); FV=$(sed -n 's/^FV=//p' <<< "$LIBOUT")

# earlier logs: <run>.logs/<end time>.log, newest 20 (as `make new`)
if [ -f "$LOG" ]; then
    mkdir -p "$RUN.logs" && mv -f "$LOG" "$RUN.logs/$(date -r "$LOG" +%Y%m%d-%H%M%S).log"
    ls -1t "$RUN.logs"/*.log 2>/dev/null | tail -n +21 | xargs -r rm -f
fi
echo "[wnew] $INI → $RUN${KEEP:+ (KEEP)} · KVM_HOST_DISKS=$HD"
[ -n "$FV" ] && echo "[wnew] folder volumes (picker-only libraries): $FV"
echo "[wnew] log → $LOG"

# the run's environment = `make new`'s RUN_KNOBS.  Windows paths for the folders (cygpath -m: C:/…); MSYS_NO_PATHCONV
# so Git Bash does not rewrite the values on the way to a native program.
export MSYS_NO_PATHCONV=1
env META_MOUNT="$(cygpath -m "$R/$RUN")" OSA_POOL="$(cygpath -m "$R/$RUN/disks")" \
    OSA_MEDIA_OVERLAY_DIR="$(cygpath -m "$R/$LIBDIR/overlay")" KVM_HOST_DISKS="$HD" OSA_FOLDER_VOLUMES="$FV" \
    KVM_RUN_SECS="${KVM_RUN_SECS:-0}" "$@" "$EXE" 2>&1 | tee "$LOG"
rc=${PIPESTATUS[0]}
echo "$rc" > "$LOG.rc"
echo "[wnew] run log → $LOG (rc=$rc)"
exit "$rc"
