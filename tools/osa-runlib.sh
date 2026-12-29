#!/bin/bash
# osa-runlib.sh — shared run-lifecycle core for prun/qrun.
# Source this; it gives a pidfile-handle lifecycle with ZERO-orphan teardown.
# See DESIGN-DEBUG-PIVOT.md pillar 6.  Sourced, not executed.
#
# Handle (single source of truth) lives in $H (one slot):
#   pid  = setsid process-GROUP leader (= the launched binary after exec)
#   log  = full stdout+stderr
#   kind = prun|qrun ;  sock = QMP socket (qrun) ;  stage = META dir (prun: the machine folder)

. "$(dirname "${BASH_SOURCE[0]}")/osa-busy.sh"
OSA_RUN_DIR=${OSA_RUN_DIR:-/tmp/osa-run}
# prun/qrun 의 run 이미지는 `make new` 와 따로 둔다 (Makefile RUN_ROOT) — 같은 ini 라도 사용자 판을 안 건드린다.
export RUN_ROOT=${RUN_ROOT:-build/run-headless}
OSA_SLOT=${OSA_SLOT:-default}
H="$OSA_RUN_DIR/$OSA_SLOT"
mkdir -p "$H"
PIDF="$H/pid"; LOGF="$H/log"; KINDF="$H/kind"; SOCK="$H/sock"; STAGEF="$H/stage"

# Reliable liveness: kill -0 on the recorded group leader (never pgrep/ps|grep).
osa_alive() { [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF" 2>/dev/null)" 2>/dev/null; }

# Signal the run's VMM only once it CATCHES that signal.  SIGUSR1 (shot) and
# SIGUSR2 (key) default to «terminate»: sent before vmm_test.c installs its
# handlers (well into startup, after the display is up) they killed the run
# outright.  So wait — up to $3 s, default 60 — for the signal's bit in
# /proc/<pid>/status SigCgt; a blocked signal (reset.c window) is fine, it stays
# pending.  $1 = USR1|USR2, $2 = pid.  Returns 1 if it never became caught.
osa_wait_caught() {
    local sig=$1 pid=$2 secs=${3:-60} num bit cgt i
    case "$sig" in USR1) num=10 ;; USR2) num=12 ;; *) return 0 ;; esac
    bit=$((num - 1))
    for ((i = 0; i < secs * 20; i++)); do
        cgt=$(awk '/^SigCgt:/{print $2}' "/proc/$pid/status" 2>/dev/null) || return 1
        [ -n "$cgt" ] || return 1
        (( (16#$cgt >> bit) & 1 )) && return 0
        sleep 0.05
    done
    return 1
}
osa_signal() {
    local sig=$1 pid
    pid=$(cat "$PIDF" 2>/dev/null) || return 1
    osa_wait_caught "$sig" "$pid" "${2:-60}" || {
        echo "[prun] VMM $pid does not catch SIG$sig (not up yet, or SHOT_PATH/KEY_PATH unset) — not sending" >&2
        return 1; }
    kill -"$sig" "$pid" 2>/dev/null
}

# Reliable orphan scan: read /proc/<pid>/comm — no pattern that could match this
# script's own command line (so it can never self-match / self-kill).
osa_orphans() {
    local c n p found=0
    for c in /proc/[0-9]*/comm; do
        read -r n <"$c" 2>/dev/null || continue
        case "$n" in
            kvm-vmm|qemu-system*|run-disk-qemu*)
                p=${c#/proc/}; p=${p%/comm}; echo "  ORPHAN pid=$p comm=$n"; found=1;;
        esac
    done
    [ "$found" = 0 ] && echo "  (none)"
    return "$found"
}

# Launch a command DETACHED in its own session/group, recording the true group
# leader pid (via the child's own $$, not the caller's $! which would be setsid's
# forked parent).  $1=kind, rest = full command (env ... binary args).
osa_launch() {
    local kind=$1; shift
    if osa_alive; then echo "[run] already alive (pid $(cat "$PIDF")) — stop first"; return 1; fi
    osa_busy_guard "$kind start" || return 1                   # 다른 에뮬레이터와 겹쳐 띄우지 않는다 (osa-busy.sh)
    : > "$LOGF"; echo "$kind" > "$KINDF"
    setsid bash -c 'echo $$ > "$1"; shift; exec "$@"' _ "$PIDF" "$@" >"$LOGF" 2>&1 &
    sleep 0.3
    echo "[run] started $kind pid=$(cat "$PIDF" 2>/dev/null) log=$LOGF (detached, survives this call)"
}

osa_status() {
    if [ ! -f "$PIDF" ]; then echo "[run] no run ($H)"; return 0; fi
    local pid stage; pid=$(cat "$PIDF")
    if osa_alive; then
        stage=$(grep -oE "guest runs on: [A-Z]+|set VGA mode [0-9]+|SeaBIOS booted|No bootable|panic|RESULT: [A-Z]+" "$LOGF" 2>/dev/null | tail -1)
        echo "[run] ALIVE pid=$pid kind=$(cat "$KINDF" 2>/dev/null) stage='${stage:-<early>}' loglines=$(wc -l <"$LOGF" 2>/dev/null) log=$LOGF"
        [ -S "$SOCK" ] && echo "      qmp=$SOCK"
    else
        echo "[run] DEAD (pidfile pid=$pid not running) — run 'stop' to clean"
    fi
}

# Block until log matches <regex>, or the run dies, or <timeout_s> elapses.
osa_wait() {
    local re=$1 to=${2:-120} n=0
    until grep -qE "$re" "$LOGF" 2>/dev/null || ! osa_alive || [ $n -ge $((to/2)) ]; do sleep 2; n=$((n+1)); done
    echo "[run] wait ~$((n*2))s alive=$(osa_alive && echo yes || echo no) match=$(grep -cE "$re" "$LOGF" 2>/dev/null)"
}

# Idempotent teardown: kill the whole process group (reaps script+qemu+threads),
# escalate to KILL, then clean handle files + run-disk-qemu's OVMF temp (its EXIT
# trap is bypassed by SIGKILL).
osa_stop() {
    if [ ! -f "$PIDF" ]; then echo "[run] no run to stop"; osa_orphans; return 0; fi
    local pid; pid=$(cat "$PIDF")
    kill -TERM -- -"$pid" 2>/dev/null; kill -TERM "$pid" 2>/dev/null
    for _ in 1 2 3 4 5; do osa_alive || break; sleep 0.4; done
    kill -KILL -- -"$pid" 2>/dev/null; kill -KILL "$pid" 2>/dev/null; sleep 0.5
    # A tmpfs stage is ours to drop; prun's «stage» is the run's machine folder — kept
    # (reset at the next open, like `make new`).
    case "$(cat "$STAGEF" 2>/dev/null)" in /dev/shm/osa-*) rm -rf "$(cat "$STAGEF")" 2>/dev/null ;; esac
    rm -f "$PIDF" "$KINDF" "$STAGEF" "$SOCK"
    rm -f /tmp/*.ovmf-vars 2>/dev/null      # single-slot; in-use file is harmless to unlink
    echo "[run] stopped pid=$pid; orphan scan:"; osa_orphans
}

# The env a VMM needs to run in <dir> (Makefile print-run-target): an INSTALL FOLDER (one with
# machines/ in it — [install] boot = manager) runs OS Adapter Manager; anything else is a
# machine folder, the VMM's META, whose disks/ is that run's disk pool (OSA_POOL).  Printed as KEY=VALUE words for `env` (run dirs have no spaces).
osa_run_env() {
    local d=$1
    if [ -d "$d/machines" ]; then
        echo "OSA_MANAGER=1 OSA_INSTALL=$d META_MOUNT=$d/manager OSA_ASSETS=$d/boot"
    else
        echo "META_MOUNT=$d OSA_POOL=$d/disks"
    fi
}
