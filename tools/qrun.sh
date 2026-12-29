#!/bin/bash
# qrun.sh — Claude's headless debug harness for the appliance (new-qemu).
# DESIGN-DEBUG-PIVOT.md: pillar 1 (harness) + pillar 6 (run lifecycle).
# Boots the appliance (our kernel+app) under QEMU+OVMF headless with nested KVM —
# the faithful full-disk-topology environment (all disks inside the VM, zero host
# leak).  Control/observe via QEMU's QMP socket (send-key / screendump).
#
#   qrun start <ini> [VAR=val ...]   # build appliance image, launch DETACHED
#   qrun start <ini> --no-build [VAR=val ...]
#                                    # skip make: start from the pristine copy the
#                                    # last full `start` of this ini left behind
#   qrun start <ini> --meta-put=<file> ...   # copy <file> to /meta/<basename> first
#   qrun meta-get <ini> <name> [dir] # copy /meta/<name> out of the appliance image
#   qrun status                      # alive? boot stage?
#   qrun wait <regex> [secs]         # block until marker / death / timeout
#   qrun stop                        # process-group kill (reaps nested qemu), idempotent
#   qrun orphans
#   qrun shot [out.png]              # QMP screendump (default $H/shot.png)
#   qrun keys <qcode> [qcode...]     # QMP send-key (multiple = chord)
#   qrun type "<text>"               # QMP send-key, one tap per char (a-z 0-9 etc.)
#   qrun open                        # Ctrl+Alt+B → open the debug console (do FIRST)
#   qrun cmd "<text>"                # type a console command + Enter (console must be open)
#   qrun cont                        # type "cont" → leave the console
#
# Audio defaults to run-disk-qemu's `pa` backend (override QEMU_AUDIODEV=none).
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd); cd "$ROOT"
. tools/osa-runlib.sh

# Build the appliance disk image for CONFIG (build-only target, no run); sets AIMG.
# TRAP=<spec> in the environment threads through to the appliance-image target's
# META toggle (e.g. TRAP=resume/con holds the guest at the debug console right
# after a snapshot load — a deterministic profiling origin; docs/debug/DESIGN-TRAP.md).
qrun_build() {
    local CONFIG=$1
    [ -f "$CONFIG" ] || { echo "[qrun] no such ini: $CONFIG"; return 2; }

    # KEEP contract (Makefile §KEEP): a run STARTS from the state the ini
    # declares, unless KEEP=1.  The appliance-image target applies it itself since
    # 2026-11-13 (BUILD_APPLIANCE remakes the image unless KEEP=1).  Two ways a stale
    # image bit before that, both measured:
    #   · `make new` drove the guest STRAIGHT against the run's disk, so a
    #     hand-driven session left its writes right where our next appliance
    #     copy picked them up;
    #   · an `initial_state` run then resumed a snapshot onto a disk that had
    #     moved on without it — the guest saw a disk it did not remember and
    #     took a different branch (2026-08-12: Win95 Setup landed in the
    #     blank-disk first-boot flow instead of format → prepare → scan).
    make --no-print-directory appliance-image CONFIG="$CONFIG" KEEP="${KEEP:-}" TRAP="${TRAP:-}" || { echo "[qrun] appliance build FAILED"; return 2; }
    AIMG=$(make --no-print-directory print-appliance-img CONFIG="$CONFIG") || return 2
    AMACH=$(make --no-print-directory print-appliance-machine CONFIG="$CONFIG") || return 2
    [ -f "$AIMG" ] || { echo "[qrun] appliance image missing after build: $AIMG"; return 2; }

    # Freeze the just-built image (before OSAENV and before the guest runs on it)
    # for `start --no-build`: runs that only change knobs (JIT_BUDGET bisection)
    # then cost a copy instead of the ~3 min appliance build.
    cp --reflink=auto --sparse=always "$AIMG" "${AIMG%.img}.pristine.img" \
        || { echo "[qrun] could not save pristine copy"; return 2; }
}

# `start --no-build`: put the pristine copy back in place of the appliance image.
# Same open-time reset as a full build (the guest's writes and the consumed
# SNAPINIT.BIN come back), minus make — so the VMM, kernel and machine folder are
# whatever that build baked, and a TRAP= given now does NOT reach the image.
qrun_reuse() {
    local CONFIG=$1 P
    [ -f "$CONFIG" ] || { echo "[qrun] no such ini: $CONFIG"; return 2; }
    AIMG=$(make --no-print-directory print-appliance-img CONFIG="$CONFIG") || return 2
    AMACH=$(make --no-print-directory print-appliance-machine CONFIG="$CONFIG") || return 2
    P="${AIMG%.img}.pristine.img"
    [ -f "$P" ] || { echo "[qrun] no pristine copy ($P) — run 'qrun start $CONFIG' once without --no-build"; return 2; }
    [ "$CONFIG" -nt "$P" ] && { echo "[qrun] $CONFIG is newer than $P — rebuild (start without --no-build)"; return 2; }
    cp --reflink=auto --sparse=always "$P" "$AIMG" || { echo "[qrun] copy from pristine FAILED"; return 2; }
    echo "[qrun] --no-build: $AIMG <- pristine ($(date -r "$P" '+%F %T'))"
}

# Map a printable char → QMP qcode name.  QMP qcodes are specific names (lower
# letters, "spc", "minus"…), NOT the literal char — uppercase/space/punct must be
# translated.  The console parser is case-insensitive, so UPPER→lower is fine.
qcode_for() {
    case "$1" in
        [a-z]|[0-9]) printf '%s' "$1" ;;
        [A-Z])       printf '%s' "$1" | tr 'A-Z' 'a-z' ;;
        ' ')  printf 'spc' ;;
        -)    printf 'minus' ;;
        =)    printf 'equal' ;;
        .)    printf 'dot' ;;
        /)    printf 'slash' ;;
        \\)   printf 'backslash' ;;
        ':')  printf 'semicolon' ;;   # shifted — see needs_shift
        ';')  printf 'semicolon' ;;
        '*')  printf '8' ;;           # shifted
        '?')  printf 'slash' ;;       # shifted
        *)    printf '%s' "$1" ;;
    esac
}

# Characters that need SHIFT held with their base qcode.  A DOS path ("d:\open.avi")
# is untypeable without this: the colon is shift+semicolon, and an unshifted tap
# silently produces ';' — the dialog then rejects the path with no visible clue.
needs_shift() {
    case "$1" in
        [A-Z]|':'|'*'|'?') return 0 ;;
        *) return 1 ;;
    esac
}

case "${1:-}" in
start)
    shift; CONFIG=${1:?usage: qrun start <ini>}; shift || true
    osa_alive && { echo "[qrun] already alive (pid $(cat "$PIDF")) — 'qrun stop' first"; exit 1; }
    NOBUILD=; for _a in "$@"; do [ "$_a" = "--no-build" ] && NOBUILD=1; done
    if [ -n "$NOBUILD" ]; then qrun_reuse "$CONFIG" || exit $?
    else qrun_build "$CONFIG" || exit $?; fi

    # VAR=val -> /meta/OSAENV (the machine folder on the image's volume —
    # tools/vol-file.sh), which appliance-init exports before exec'ing the VMM.  Handing them to `env` below only ever set them on the OUTER QEMU
    # process; the VMM runs inside the guest, so every documented knob
    # (POSTFX_GL, POST_WARMUP_MS, ...) was silently dropped.
    # Passed to env as well, since run-disk-qemu.sh has knobs of its own.
    MDIR="/machines/$AMACH"
    ENVF=$(mktemp); : > "$ENVF"
    for _a in "$@"; do case "$_a" in [A-Za-z_]*=*) printf '%s\n' "$_a" >> "$ENVF" ;; esac; done
    # --cold-cmos: 정본과 같은 «매 부팅 초기화된 CMOS».  우리 기본값은 배터리
    # 백업(/CMOSREAL.BIN 보존)인데 86run 은 실행마다 template-vm 의 nvr 을 새로
    # 복사한다 — 그 차이가 축 대조를 조용히 망가뜨린 적이 있다(셧다운 바이트
    # 0x0F=0xAA 가 Award 를 웜부트 경로로 보냈다).  authored seed 는 그대로 깔린다.
    for _a in "$@"; do [ "$_a" = "--cold-cmos" ] && printf 'CMOS_BOOT=cold\n' >> "$ENVF"; done
    # --meta-put=<host file>: copy it into the machine folder before launch, so the
    # VMM reads it as /meta/<basename> (JIT_REPLAY=/meta/x.rr).  Applied after the
    # build/reuse, so it survives --no-build's reset.
    for _a in "$@"; do case "$_a" in --meta-put=*)
        _f=${_a#--meta-put=}
        [ -f "$_f" ] || { echo "[qrun] --meta-put: no such file: $_f"; rm -f "$ENVF"; exit 2; }
        tools/vol-file.sh "$AIMG" put "$_f" "$MDIR/$(basename "$_f")" \
            || { echo "[qrun] --meta-put: copy into the image FAILED: $_f"; rm -f "$ENVF"; exit 2; }
        echo "[qrun] meta put -> /meta/$(basename "$_f")" ;;
    esac; done
    { _NA=(); for _a in "$@"; do case "$_a" in --cold-cmos|--no-build|--meta-put=*) ;; *) _NA+=("$_a") ;; esac; done
      set -- ${_NA[@]+"${_NA[@]}"}; }   # 플래그는 여기서 소비 — env 로 새면 죽는다
    if [ -s "$ENVF" ]; then
        tools/vol-file.sh "$AIMG" put "$ENVF" "$MDIR/OSAENV" \
            && echo "[qrun] meta env -> $(tr '\n' ' ' < "$ENVF")"
    else
        tools/vol-file.sh "$AIMG" rm "$MDIR/OSAENV"   # no stale env from a prior run
    fi
    rm -f "$ENVF"

    # Library disks: run copies, reset at open unless KEEP=1 (tools/run-lib-disks.sh).
    GMACH=$(make --no-print-directory print-machine-dir CONFIG="$CONFIG" 2>/dev/null)
    HD=$(tools/run-lib-disks.sh "$CONFIG" "$GMACH.lib" "${KEEP:+keep}") \
        || { echo "[qrun] library disk copy FAILED"; exit 2; }
    # ★QEMU vCPU = ini 의 [host] smp — `make new-qemu` 는 CFG_HOST_SMP 를 넘기는데 여기는 안 넘겨서
    #   run-disk-qemu.sh 의 기본 2 로 떴다 (앱이 코어 2 개만 봐 §vcpu-pin 이 꺼졌다, 2026-09-26).
    #   명령줄의 QEMU_SMP=… 가 뒤에 오므로 그쪽이 이긴다.
    QSMP=$(tools/config.py get "$CONFIG" host.smp 2>/dev/null)
    rm -f "$SOCK"
    osa_launch qrun env IMG="$AIMG" QMP_SOCK="$SOCK" ${QSMP:+QEMU_SMP="$QSMP"} \
        PIVOT_HOST_DISKS="$HD" "$@" appliance/run-disk-qemu.sh
    echo "[qrun] qmp socket: $SOCK"
    ;;
status)  osa_status ;;
stop)    osa_stop ;;
wait)    shift; osa_wait "${1:?regex}" "${2:-180}" ;;
orphans) osa_orphans ;;
shot)
    out=${2:-$H/shot.png}; case "$out" in /*) ;; *) out="$PWD/$out";; esac
    osa_alive || { echo "[qrun] no live run"; exit 1; }
    python3 tools/qmp.py "$SOCK" screendump "{\"filename\":\"$out\",\"format\":\"png\"}" \
        && echo "[qrun] screendump → $out"
    ;;
keys)
    shift; osa_alive || { echo "[qrun] no live run"; exit 1; }
    keys=""; for k in "$@"; do keys="$keys${keys:+,}{\"type\":\"qcode\",\"data\":\"$k\"}"; done
    python3 tools/qmp.py "$SOCK" send-key "{\"keys\":[$keys]}"
    ;;
click)
    # QMP input-send-event left-click at the CURRENT guest cursor position (no
    # move) — for snapshots that pre-position the mouse over a click-only target
    # (e.g. koumei title "오프닝을 본다").  Keyboard doesn't drive these buttons.
    shift; osa_alive || { echo "[qrun] no live run"; exit 1; }
    python3 tools/qmp.py "$SOCK" input-send-event '{"events":[{"type":"btn","data":{"down":true,"button":"left"}}]}' >/dev/null
    sleep 0.15
    python3 tools/qmp.py "$SOCK" input-send-event '{"events":[{"type":"btn","data":{"down":false,"button":"left"}}]}' >/dev/null
    echo "[qrun] click (left, current cursor pos)"
    ;;
type)
    shift; osa_alive || { echo "[qrun] no live run"; exit 1; }
    str=${1:?usage: qrun type "<text>"}
    for ((i=0; i<${#str}; i++)); do
        c=${str:$i:1}; k="{\"type\":\"qcode\",\"data\":\"$(qcode_for "$c")\"}"
        needs_shift "$c" && k="{\"type\":\"qcode\",\"data\":\"shift\"},$k"
        python3 tools/qmp.py "$SOCK" send-key "{\"keys\":[$k]}" >/dev/null
    done
    echo "[qrun] typed ${#str} chars"
    ;;
open|cont|cmd)
    # Drive the key-driven debug console over QMP send-key.
    #   qrun open          # Ctrl+Alt+B → open the console (do this FIRST)
    #   qrun cmd "<text>"  # type a console command + Enter (console must be open)
    #   qrun cont          # type "cont" + Enter → leave the console
    osa_alive || { echo "[qrun] no live run"; exit 1; }
    sk() { python3 tools/qmp.py "$SOCK" send-key "{\"keys\":[$1]}" >/dev/null; }
    sktext() { local s=$1 i; for ((i=0; i<${#s}; i++)); do sk "{\"type\":\"qcode\",\"data\":\"$(qcode_for "${s:$i:1}")\"}"; done; sk '{"type":"qcode","data":"ret"}'; }
    case "$1" in
        open) sk '{"type":"qcode","data":"ctrl"},{"type":"qcode","data":"alt"},{"type":"qcode","data":"b"}'; echo "[qrun] open: Ctrl+Alt+B" ;;
        cont) sktext "cont"; echo "[qrun] cont" ;;
        cmd)  shift; str=${1:?usage: qrun cmd "<text>"}; sktext "$str"; echo "[qrun] cmd: $str" ;;
    esac
    ;;
meta-get)
    # Copy /meta/<name> (the machine folder on the image's volume) out of this ini's
    # appliance image (e.g. a JIT_RECORD file, SNAPSHOT/SNAP000.BIN).
    # Read it only after the run ended by itself (KVM_RUN_SECS): the appliance's
    # Linux unmounts the volume on the way to poweroff; a `qrun stop` kill leaves
    # the last writes in its page cache.
    shift; CONFIG=${1:?usage: qrun meta-get <ini> <name> [dir]}; NAME=${2:?name}; DIR=${3:-.}
    osa_alive && { echo "[qrun] run still alive — wait for it to exit first"; exit 1; }
    AIMG=$(make --no-print-directory print-appliance-img CONFIG="$CONFIG") || exit 2
    AMACH=$(make --no-print-directory print-appliance-machine CONFIG="$CONFIG") || exit 2
    mkdir -p "$DIR"
    tools/vol-file.sh "$AIMG" get "/machines/$AMACH/$NAME" "$DIR/$(basename "$NAME")" \
        && echo "[qrun] meta get /meta/$NAME -> $DIR/$(basename "$NAME")"
    ;;
--clean) osa_stop >/dev/null 2>&1; echo "[qrun] cleaned handle" ;;
*) sed -n '2,27p' "$0" | sed 's/^# \?//' ;;
esac
