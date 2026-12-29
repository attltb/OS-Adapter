#!/bin/bash
# tools/make-repro.sh — build a reproduction experiment from a host image + in-app snapshot.
#
# Given a run that was driven to a repro moment (an in-app snapshot saved to its
# machine folder — docs/platform/DESIGN-INSTALL-LAYOUT.md), this:
#   1. copies the in-app snapshot from the folder's SNAPSHOT/ → experiments/snapshots/NAME-initial.bin,
#   2. freezes the run's C: (<run>/disks/C.IMG — docs/platform/DESIGN-GUEST-DISK.md) as
#      experiments/masters/repro/NAME.osad (a delta against the base ini's C: master
#      when there is one) + the run's NVRAM in NAME.nvram/,
#   3. emits a self-contained experiments/NAME.ini (tools/repro-ini.awk) that re-runs it.
#
# Why --from is mandatory: the snapshot's guest-HW gate (pci_inventory / disk_topology /
# ram) is byte-sensitive, so the repro .ini's machine MUST match the .ini
# the snapshot was captured under.  Only the C: image / initial_state= / floppy media differ.
#
# Usage:
#   tools/make-repro.sh --run DIR --from BASE.ini --name NAME [options]
#
# Required:
#   --run DIR         The run's machine folder: SNAPSHOT/ holds the snapshot, disks/ the C:
#                     (build/run/<key>/, or a run-keep'd build/run/kept/<…>/run/).
#   --from BASE.ini   Experiment .ini the snapshot was captured under (topology source).
#   --name NAME       Repro name → experiments/NAME.ini,
#                     experiments/masters/repro/NAME.osad,
#                     experiments/snapshots/NAME-initial.bin.
#                     Masters are pooled, not nested per experiment, because they are
#                     shared — several .ini can point image= at one master, each with its
#                     own snapshot.  `make asset-check` finds what nothing references.
# Options:
#   --snap NAME       /SNAPSHOT/<NAME> to use (default: the newest *.SNP).
#   --floppy SPEC     what A: starts with (e.g. floppylib:/144m/x86DSK01.img).
#   --desc TEXT       [experiment] description (default: auto).
set -euo pipefail

die() { echo "make-repro: $*" >&2; exit 1; }

HOST_IMG="" BASE_INI="" NAME="" SNAP="" FLOPPY="" DESC=""
while [ $# -gt 0 ]; do
    case "$1" in
        --run|--host-img) HOST_IMG=$2; shift 2 ;;
        --from)         BASE_INI=$2; shift 2 ;;
        --name)         NAME=$2; shift 2 ;;
        --snap)         SNAP=$2; shift 2 ;;
        --floppy)       FLOPPY=$2; shift 2 ;;
        --desc)         DESC=$2; shift 2 ;;
        *) die "unknown arg: $1" ;;
    esac
done
[ -n "$HOST_IMG" ] || die "--run required"
[ -n "$BASE_INI" ] || die "--from required"
[ -n "$NAME" ]     || die "--name required"
HOST_IMG=${HOST_IMG%/}
[ -d "$HOST_IMG" ] || die "machine folder not found: $HOST_IMG"
[ -f "$BASE_INI" ] || die "base .ini not found: $BASE_INI"

cd "$(dirname "$0")/.."
. tools/osa-paths.sh && osa_env_check   # 마스터·스냅샷을 쓴다 — experiments/ 링크 확인 (osa-paths.conf)
INI="experiments/$NAME.ini"
SNAP_OUT="experiments/snapshots/$NAME-initial.bin"
# §master-delta: the repro master is an .osad delta (tools/osad.py) against the C: master
# its base ini opens.
MASTER="experiments/masters/repro/$NAME.osad"
mkdir -p experiments/masters/repro experiments/snapshots

# ---- 1. the run: the machine folder (snapshot, NVRAM) and its C: --------------------
INST=$(tools/config.py instance-target "$BASE_INI" | tail -1)
C_SEC=$(tools/config.py get "$BASE_INI" "$INST.primary_master_target" 2>/dev/null || true)
case "$C_SEC" in IMG.*) ;; *) die "$BASE_INI: primary_master is not \`hdd <a [disk.*] of the ini>\` — no C: image" ;; esac
C_RUN="$HOST_IMG/disks/$(echo "${C_SEC#IMG.}" | tr '[:lower:]' '[:upper:]').IMG"
[ -f "$C_RUN" ] || die "the run's C: not found: $C_RUN"
echo "[make-repro] run: $HOST_IMG · C: $C_RUN"

# ---- 2. pick + extract the snapshot ---------------------------------------------------
if [ -z "$SNAP" ]; then
    SNAP=$(ls -1t "$HOST_IMG/SNAPSHOT" 2>/dev/null | grep -iE '\.SNP$' | grep -viE '^HIBERNATE\.SNP$' | head -1)
    [ -n "$SNAP" ] || die "no SNAPSHOT/*.SNP in $HOST_IMG — was a snapshot saved in-app?"
fi
echo "[make-repro] snapshot: /SNAPSHOT/$SNAP -> $SNAP_OUT"
rm -f "$SNAP_OUT"
cp -p "$HOST_IMG/SNAPSHOT/$SNAP" "$SNAP_OUT" || die "snapshot copy failed"
[ -s "$SNAP_OUT" ] || die "extracted snapshot is empty"

# ---- 3. the C: master (+ NVRAM) --------------------------------------------------------
PARENT=$(tools/config.py get "$BASE_INI" "$C_SEC.image" 2>/dev/null || true)
case "$PARENT" in experiments/masters/*) [ -f "$PARENT" ] || PARENT="" ;; *) PARENT="" ;; esac
rm -f "$MASTER"
if [ -f "$C_RUN.cowbase" ]; then
    # §run-cow — a wnew run (Windows): C.IMG is a stand-in, the disk = the base named in .cowbase (the C: master's
    # expanded cache copy) + the overlay C.IMG.cow.data/.map.  The repro master = the overlay's chunks as a delta
    # against that master — no 4 GB image is read or written.
    # the master the base is (run-guest-images.sh — a small delta's run sits on its parent's base)
    [ -f "$C_RUN.cowmaster" ] && PARENT=$(tr -d '\r\n' < "$C_RUN.cowmaster")
    [ -n "$PARENT" ] || die "$C_RUN is an overlay run image but $BASE_INI names no C: master to be its parent"
    norm() { if command -v cygpath >/dev/null; then cygpath -m "$1"; else realpath "$1"; fi; }
    COWBASE=$(tr -d '\r\n' < "$C_RUN.cowbase")
    [ "$(norm "$COWBASE")" = "$(norm "$(tools/osad.py path "$PARENT")")" ] \
        || die "$C_RUN.cowbase ($COWBASE) is not the expanded $PARENT — the run was made from another master"
    tools/osad.py delta-from-cow "$C_RUN.cow" "$PARENT" "$MASTER" || die "osad delta-from-cow failed"
else
tools/osad.py make "$MASTER" "$C_RUN" ${PARENT:+--parent "$PARENT"} 2>/dev/null \
    || tools/osad.py make "$MASTER" "$C_RUN" || die "osad make failed"
tools/osad.py verify "$MASTER" "$C_RUN" || die "$MASTER does not expand to $C_RUN"
fi
for f in CMOS.BIN CMOSREAL.BIN; do
    if [ -f "$HOST_IMG/$f" ]; then
        mkdir -p "${MASTER%.osad}.nvram"
        cp "$HOST_IMG/$f" "${MASTER%.osad}.nvram/$f"
    fi
done

# ---- 4. emit the experiment .ini ------------------------------------------------------

DESC=${DESC:-"repro from $(basename "$(dirname "$HOST_IMG")")/$(basename "$HOST_IMG") snapshot $SNAP (re-run under current backend)"}

# The exact invocation that produced this repro, replayable verbatim.  It goes into the
# .ini header because of a lifetime mismatch: the master (835M) and snapshot get purged
# once the bug closes, but the notes and docs citing them live for months and rot into
# references to files nobody can find.  This .ini is 4K — it is the cheap thing that
# should outlive the assets and carry the instructions to rebuild them.
ORIGIN="tools/make-repro.sh --run $HOST_IMG --from $BASE_INI --name $NAME --snap $SNAP"
[ -n "$FLOPPY" ]       && ORIGIN="$ORIGIN --floppy $FLOPPY"

# The .ini surgery itself lives in tools/repro-ini.awk — shared with
# tools/make-repro-86box.sh, which does the same three edits for a repro built
# from an 86Box snapshot.  Only the header block differs between the two, so
# that is what gets passed in.  (Verified byte-identical to the inline version
# this replaced.)
HEADER="; experiments/$NAME.ini — generated by tools/make-repro.sh
; Repro from run $HOST_IMG, snapshot $SNAP; topology from $(basename "$BASE_INI").
; Re-run under any backend (config.h DEBUG_EXEC_MODE):  make new-qemu CONFIG=experiments/$NAME.ini
;
; ORIGIN — the invocation that built this repro; replay it to rebuild:
;   $ORIGIN
; The master + snapshot it produces are large and get purged once the bug
; closes; this .ini is cheap and outlives them.  Rebuilding means driving
; $(basename "$BASE_INI") back to the same moment, saving an in-app snapshot, then
; replaying the line above.  Cite THIS file in notes/docs — never the
; purged artifacts, which is how stale references get created.

"
awk -v header="$HEADER" -v name="$NAME" -v desc="$DESC" \
    -v cdisk="disk.${C_SEC#IMG.}" \
    -v img="$MASTER" -v snap="snapshots/$NAME-initial.bin" -v floppy="$FLOPPY" \
    -f tools/repro-ini.awk "$BASE_INI" > "$INI"
# §master-delta: the library disks' guest writes at snapshot time (this run's overlay)
tools/osad.py save-lib-states "$BASE_INI" "$HOST_IMG" "experiments/masters/repro/$NAME" "$INI" \
    || die "library state save failed"

echo "[make-repro] DONE"
echo "  ini      : $INI"
echo "  master   : $MASTER  ($(du -h "$MASTER" | cut -f1))"
echo "  snapshot : $SNAP_OUT"
echo "  run HV    : (config.h DEBUG_EXEC_HYPERVISOR)  make new-qemu CONFIG=$INI"
echo "  run jit: (config.h DEBUG_EXEC_JIT)      make new-qemu CONFIG=$INI"
