#!/bin/bash
# tools/make-repro-86box.sh — build a reproduction experiment from an 86Box snapshot.
#
# The mirror of tools/make-repro.sh.  That one takes a snapshot OUR app saved into a
# host image's META partition; this one takes a snapshot 86Box saved, and produces the
# same three artifacts so our app can start from it:
#
#     experiments/<NAME>.ini                    ← run it with `make new CONFIG=...`
#     experiments/masters/repro/<NAME>.img      ← C: master: the 86Box run's disk (its C: span)
#     experiments/snapshots/<NAME>-initial.bin  ← the 86Box snapshot, verbatim
#
# ★WHY THIS EXISTS — variable control across a multi-step bug.
#   "do A, then use feature C inside app B, and it breaks" is the shape that eats days:
#   every attempt re-runs A and B, and any divergence there confounds the measurement of
#   C.  With snapshots compatible in both directions (DESIGN-86BOX-SNAPSHOT §M4) you can
#   now drive A and B **on the oracle**, freeze, and hand only the result to our app —
#   so the only thing that differs between runs is C.  It also means the setup steps are
#   executed by the axis we trust, which removes "maybe our A was already wrong" from
#   the hypothesis space before C is even examined.
#
# ★AND WHAT IT IS NOT (D5).  A machine 86Box set up and our app resumed is a GRAFT.
#   Results from it are a diagnostic differential, NOT the oracle's independent
#   testimony — a cold-booted 86Box is the only independent axis.  The generated .ini
#   says so in its header, because that distinction is easy to lose a week later.
#
# Usage:
#   tools/make-repro-86box.sh --snap FILE --from BASE.ini --name NAME [options]
#   tools/make-repro-86box.sh --session N [--slot 0] --from BASE.ini --name NAME
#
# Required:
#   --from BASE.ini   The .ini the 86Box session ran under.  Topology, ram_mb, cpu_model
#                     and the device slots are carried into the repro verbatim — the machine
#                     must be the one the state was captured on (§D7).
#   --name NAME       Output name (see the three paths above).
#   --snap FILE       The snapshot file, e.g. one written by `86run.sh snapsave <file>`.
#     or
#   --session N       Take it from that headless session's slot dir instead
#                     (build/86session/N/vm/snapshots/SNAP<slot>.BIN, --slot default 0).
#
# Options:
#   --disk IMG        The disk 86Box was running.  Default: derived from BASE.ini's
#                     boot image the same way 86run.sh derives it.
#   --no-disk         Do not carry the 86Box run's disk back; use the pristine master.
#                     Correct when the guest only ever read (a snapshot of a game at a
#                     title screen), and it keeps the master a clean copy.
#   --floppy SPEC     what A: starts with (e.g. floppylib:/144m/x86DSK01.img).
#   --desc TEXT       [experiment] description.
set -euo pipefail
cd "$(dirname "$0")/.."
. tools/osa-paths.sh && osa_env_check   # 마스터·스냅샷을 쓴다 — experiments/ 링크 확인 (osa-paths.conf)

die() { echo "make-repro-86box: $*" >&2; exit 1; }

SNAP="" SESSION="" SLOT=0 BASE_INI="" NAME="" DISK="" NO_DISK=0 FLOPPY="" DESC=""
while [ $# -gt 0 ]; do
    case "$1" in
        --snap)    SNAP=$2; shift 2 ;;
        --session) SESSION=$2; shift 2 ;;
        --slot)    SLOT=$2; shift 2 ;;
        --from)    BASE_INI=$2; shift 2 ;;
        --name)    NAME=$2; shift 2 ;;
        --disk)    DISK=$2; shift 2 ;;
        --no-disk) NO_DISK=1; shift ;;
        --floppy)  FLOPPY=$2; shift 2 ;;
        --desc)    DESC=$2; shift 2 ;;
        *) die "unknown arg: $1" ;;
    esac
done
[ -n "$BASE_INI" ] || die "--from required"
[ -n "$NAME" ]     || die "--name required"
[ -f "$BASE_INI" ] || die "base .ini not found: $BASE_INI"
command -v sgdisk >/dev/null || die "sgdisk not found (gptfdisk)"

if [ -z "$SNAP" ]; then
    [ -n "$SESSION" ] || die "one of --snap FILE / --session N required"
    SNAP="build/86session/$SESSION/vm/snapshots/SNAP$SLOT.BIN"
fi
[ -f "$SNAP" ] || die "snapshot not found: $SNAP"
[ -s "$SNAP" ] || die "snapshot is empty: $SNAP  (snapsave is QUEUED — wait for the file size to settle)"

INI="experiments/$NAME.ini"
SNAP_OUT="experiments/snapshots/$NAME-initial.bin"
MASTER="experiments/masters/repro/$NAME.img"
mkdir -p experiments/masters/repro experiments/snapshots

# ---- 1. the snapshot must be an 86Box one --------------------------------------------
# ★backend_id is the axis label, and the only honest way to ask (§D6) — the inventory
#   hashes are 0 here because 86Box cannot compute them, and 0 is a legal value of ours.
#   Getting this wrong is not cosmetic: an OUR-axis snapshot pushed through this tool
#   would produce a repro whose master no longer matches the disk the snapshot expects.
# ★Take the FIRST field, not "every digit in the line": the inspector prints
#   "Backend ID: 4 (86Box)" and stripping non-digits yields 486.
read -r SNAP_BACKEND SNAP_RAM < <(python3 tools/snap_inspect.py info "$SNAP" 2>/dev/null \
    | awk -F': *' '/^Backend ID/{split($2,a," "); b=a[1]+0}
                   /^Guest RAM/ {split($2,c," "); r=c[1]+0}
                   END{print b+0, r+0}')
[ "$SNAP_BACKEND" = "4" ] || die "backend_id=$SNAP_BACKEND — not an 86Box snapshot.
       For a snapshot OUR app saved, use tools/make-repro.sh instead."

# ---- 2. guest RAM is gated on BOTH axes -----------------------------------------------
# Cross-axis load opens the three host-inventory gates (§D6) but NOT guest_ram_mb: both
# axes can compute it, and a mismatch really is unreadable.  Since 2026-08-09 a rejected
# initial_state is FATAL, so catching it here turns a confusing boot-time death into one
# line at build time.
BASE_MAIN=$(tools/config.py instance-target "$BASE_INI" | tail -1)
[ -n "$BASE_MAIN" ] || die "$BASE_INI does not read"
INI_RAM=$(tools/config.py get "$BASE_INI" "$BASE_MAIN.ram_mb" 2>/dev/null || true)
if [ -n "$INI_RAM" ] && [ "$SNAP_RAM" -gt 0 ] && [ "$INI_RAM" != "$SNAP_RAM" ]; then
    die "guest RAM mismatch: snapshot has ${SNAP_RAM} MB, $BASE_INI [machine] says ${INI_RAM} MB.
       That gate is live across axes and rejection is fatal — pass the .ini the 86Box
       session actually ran under, or fix ram_mb."
fi
echo "[repro-86box] snapshot: $SNAP  (backend 4, guest RAM ${SNAP_RAM} MB)"

# ---- 3. resolve the disk 86Box was running --------------------------------------------
C_SEC=$(tools/config.py get "$BASE_INI" "$BASE_MAIN.primary_master_target" 2>/dev/null || true)
case "$C_SEC" in IMG.*) ;; *) die "$BASE_INI: primary_master is not \`hdd <a [disk.*] of the ini>\` — no C: image" ;; esac
SRC_MASTER=$(tools/config.py get "$BASE_INI" "$C_SEC.image" 2>/dev/null || true)
[ -n "$SRC_MASTER" ] && [ -f "$SRC_MASTER" ] \
    || die "base .ini's [disk.${C_SEC#IMG.}] has no usable image= (this tool needs an installed
       C: master; an install-from-blank .ini has none)."
if [ $NO_DISK -eq 0 ] && [ -z "$DISK" ]; then
    DISK="build/86box-$(basename "${SRC_MASTER%.*}").img"        # 86run.sh's naming rule
fi

# ---- 4. the C: master: the 86Box disk (or the pristine master) --------------------------
# ★The exact inverse of tools/build-86box-disk.sh: that copies the C: image verbatim and
#   pads it to a whole cylinder, so the C: is the 86Box disk's first <C: size> bytes.
C_SIZE=$(python3 -c "import sys;sys.path.insert(0,'tools');import osad,os;p=sys.argv[1];print(osad.read_header(p)['total'] if osad.is_osad(p) else os.path.getsize(p))" "$SRC_MASTER")
echo "[repro-86box] master: $MASTER (C: $C_SIZE bytes)"
if [ $NO_DISK -eq 1 ]; then
    tools/osad.py copy-out "$SRC_MASTER" "$MASTER" || die "cannot copy out $SRC_MASTER"
    echo "[repro-86box] --no-disk: master = pristine $SRC_MASTER (guest writes during the 86Box run are NOT carried)"
else
    [ -f "$DISK" ] || die "86Box disk not found: $DISK
       tools/86run.sh builds it from the master on every start; pass --disk explicitly,
       or --no-disk if the guest never wrote."
    [ "$(stat -c %s "$DISK")" -ge "$C_SIZE" ] || die "$DISK is smaller than the C: ($C_SIZE) — from another master?"
    cp --sparse=always "$DISK" "$MASTER"
    truncate -s "$C_SIZE" "$MASTER"
    # ★The 86Box disk is REBUILT from the master on every `86run.sh` start (KEEP aside)
    #   and its name depends only on the master — so a later session with the same .ini
    #   silently throws these writes away.  Extract right after snapsave.
    D_AGE=$(( $(date +%s) - $(stat -c %Y "$DISK") ))
    S_AGE=$(( $(date +%s) - $(stat -c %Y "$SNAP") ))
    if [ "$D_AGE" -gt "$((S_AGE + 600))" ]; then
        echo "[repro-86box] ⚠ the disk was last written $((D_AGE/60)) min ago but the snapshot" >&2
        echo "[repro-86box]   only $((S_AGE/60)) min ago — is this disk from the same session?" >&2
    fi
fi

# ---- 5. the snapshot, verbatim ---------------------------------------------------------
cp "$SNAP" "$SNAP_OUT"

# ---- 6. emit the .ini ------------------------------------------------------------------
DESC=${DESC:-"86Box 가 세운 상태에서 재개 (교차 로드 graft — D5)"}
ORIGIN="tools/make-repro-86box.sh --snap $SNAP --from $BASE_INI --name $NAME"
[ -n "$FLOPPY" ]    && ORIGIN="$ORIGIN --floppy $FLOPPY"
[ $NO_DISK -eq 1 ]  && ORIGIN="$ORIGIN --no-disk"
[ -n "$DISK" ] && [ $NO_DISK -eq 0 ] && ORIGIN="$ORIGIN --disk $DISK"

HEADER="; experiments/$NAME.ini — generated by tools/make-repro-86box.sh
; ★86Box 가 세워 둔 머신에서 재개한다 (교차 로드).  86Box 스냅샷 $(basename "$SNAP") +
; 그 실행이 남긴 디스크를 $(basename "$SRC_MASTER") 위에 되감은 마스터.
; 토폴로지는 $(basename "$BASE_INI") 그대로 — 상태를 잡은 머신과 같아야 한다 (§D7).
;
; ★이 실행 결과는 «진단용 차분» 이지 오라클의 독립 증언이 아니다 (§D5).
;   앞 단계를 오라클이 실행했다는 것이 이 환경의 가치이자 동시에 한계다 —
;   authentic 판정의 근거로 쓰지 마라.  독립 축은 콜드 부팅한 86Box 뿐이다.
;   로드할 때 CPU 서술이 몇 항목 다르다는 경고가 나오는 것이 정상이다
;   (오라클 PPro 120 MHz vs 우리 호스트 TSC) — 거절이 아니라 고지다.
;
; ORIGIN — the invocation that built this repro; replay it to rebuild:
;   $ORIGIN
; The master + snapshot are large and get purged once the bug closes; this .ini is
; cheap and outlives them.  Rebuilding means driving the 86Box session back to the
; same moment (tools/86run.sh --config $BASE_INI --headless --name N, then
; tools/86run.sh snapsave <file> --name N) and replaying the line above.  Cite THIS
; file in notes/docs — never the purged artifacts.

"
awk -v header="$HEADER" -v name="$NAME" -v desc="$DESC" \
    -v cdisk="disk.${C_SEC#IMG.}" \
    -v img="$MASTER" -v snap="snapshots/$NAME-initial.bin" -v floppy="$FLOPPY" \
    -f tools/repro-ini.awk "$BASE_INI" > "$INI"

echo "[repro-86box] DONE"
echo "  ini      : $INI"
echo "  master   : $MASTER  ($(du -h "$MASTER" | cut -f1))"
echo "  snapshot : $SNAP_OUT"
echo "  run      : tools/prun.sh start $INI     (or: make new CONFIG=$INI)"
