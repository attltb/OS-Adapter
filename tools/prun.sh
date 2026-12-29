#!/bin/bash
# prun.sh — Claude's headless debug harness for the dev-box (kvm-vmm).
# DESIGN-DEBUG-PIVOT.md: pillar 1 (harness) + pillar 6 (run lifecycle) +
# pillar 5 disk isolation B (no loop/mount/udisksctl/root, so the desktop never
# auto-mounts and there is no polkit prompt): META = the run's MACHINE FOLDER
# (build/run-headless/<ini>/, docs/platform/DESIGN-INSTALL-LAYOUT.md) — a plain
# directory, handed over as META_MOUNT.  Reset at open like `make new` (OSA_KEEP=1
# opens it as it stands); the run's writes (CMOS · snapshots · screenshots) stay
# there until the next open.
#
# Lifecycle (persistent, for interactive key-driven debugging):
#   prun start <ini> [--cold-cmos] [VAR=val ...]   # build+stage, launch DETACHED, return
#   prun status                      # alive? boot stage? (kill -0 + log parse)
#   prun shot [out.png]              # raw composite-surface dump (SIGUSR1) → PNG
#   prun open                        # Ctrl+Alt+B → open the debug console (do FIRST)
#   prun ui                          # Ctrl+Alt+Pause → toggle the hypervisor UI
#   prun cmd "<text>"                # type a console command + Enter (console must be open)
#   prun cont                        # type "cont" → leave the console
#   prun wait <regex> [secs]         # block until marker / death / timeout
#   prun stop                        # process-group kill, ZERO orphans, idempotent
#   prun orphans                     # /proc-comm scan (no pkill self-match)
# One-shot (bounded boot+capture, no persistent handle):
#   prun once <ini> [secs] [VAR=val ...]
#   prun <ini> [secs] ...            # bare ini = one-shot (back-compat)
#   prun --clean                     # stop + wipe /dev/shm/osa-prun.* logs
#
# Stay-alive window for `start` defaults to KVM_RUN_SECS=3600 (override via env arg).
# ★OSA_VMM=<바이너리> — 빌드 없이 그 바이너리로 띄운다 (A/B: tools/bench-ab.sh 가 판마다 다른 바이너리를 넘긴다).
#   이미지·META 준비는 그대로 한다.  없으면 종전대로 `make pivot` 뒤 build/kvm-vmm.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd); cd "$ROOT"
. tools/osa-runlib.sh
KVM_VMM=${OSA_VMM:-build/kvm-vmm}

# Build pivot + the ini's machine folder.  Sets MACH (= STAGE, the META), HD.
prun_build_stage() {
    local CONFIG=$1
    [ -f "$CONFIG" ] || { echo "[prun] no such ini: $CONFIG"; return 2; }
    if [ -n "${OSA_VMM:-}" ]; then
        [ -x "$OSA_VMM" ] || { echo "[prun] OSA_VMM=$OSA_VMM 가 실행 파일이 아니다"; return 2; }
    else
        make --no-print-directory pivot >/dev/null 2>&1 || { echo "[prun] pivot build FAILED"; return 2; }
    fi
    # ★«열 때 리셋» 이 규약이다 (Makefile §KEEP) — 기본값은 그대로 둔다.
    # ★단 오라클 픽스처(`*sem`)는 게스트가 .COM 을 **읽기만** 하고, 같은 ini 를 축만
    #   바꿔 여러 번 도는 것이 이 단계의 일과다.  그때 매 판 지웠다 다시 만드는
    #   값이 크다 — 실측 2026-08-31: `start` 13.6 s 중 대부분이 이것이고
    #   게스트 자체는 6.0 s 다.  `OSA_KEEP=1` 이 그 판만 건너뛴다 (기본 0 = 종전).
    local keep=""; [ "${OSA_KEEP:-0}" = "1" ] && keep=1
    MACH=$(make --no-print-directory print-machine-dir CONFIG="$CONFIG") || return 2
    make --no-print-directory machine-dir CONFIG="$CONFIG" KEEP=$keep >/dev/null 2>&1 \
        || { echo "[prun] machine folder build FAILED ($MACH)"; return 2; }
    MACH=$(realpath "$MACH"); STAGE=$MACH
    # [install] boot = manager: the VMM runs in the install folder around the machine
    # (Makefile run-install-dir) — RUNDIR is what it gets, MACH stays this ini's machine.
    RUNDIR=$MACH
    local tgt; tgt=$(make --no-print-directory print-run-target CONFIG="$CONFIG") || return 2
    if [ "$(realpath -m "$tgt")" != "$MACH" ]; then
        make --no-print-directory run-install-dir CONFIG="$CONFIG" KEEP=$keep >/dev/null 2>&1 \
            || { echo "[prun] install folder build FAILED ($tgt)"; return 2; }
        RUNDIR=$(realpath "$tgt")
        echo "[prun] [install] boot = manager → install folder $RUNDIR (OS Adapter Manager)"
    fi
    # Library disks: run copies, reset at open like the folder above (tools/run-lib-disks.sh).
    HD=$(tools/run-lib-disks.sh --folders "$CONFIG" "$MACH.lib" "$([ "${OSA_KEEP:-0}" = "1" ] && echo keep)") \
        || { echo "[prun] library disk copy FAILED"; return 2; }
    echo "[prun] machine folder → $MACH"
    # §folder-vol — the picker-only assets (kind = media) go as their source folders (OSA_FOLDER_VOLUMES · fs/volume.c
    # scan_folder_volumes): prun could not mount their baked images, and needs none.
    FV=$(tools/config.py folder-volumes "$CONFIG" | paste -sd';') || return 2
    [ -z "$FV" ] || echo "[prun] asset folders → $(tr ';' '\n' <<< "$FV" | cut -d'|' -f2 | paste -sd' ')"
}

cmd=${1:-};
case "$cmd" in
start)
    shift; CONFIG=${1:?usage: prun start <ini>}; shift || true
    osa_alive && { echo "[prun] already alive (pid $(cat "$PIDF")) — 'prun stop' first"; exit 1; }
    osa_busy_guard "prun start" || exit 1          # 빌드·스테이징 «전» 에 (osa-busy.sh)
    prun_build_stage "$CONFIG" || exit $?
    # --cold-cmos: 정본과 같은 «매 부팅 초기화된 CMOS» (CMOS_BOOT=cold).  86run 은
    # 실행마다 template-vm 의 nvr 을 새로 복사하는데 우리 기본값은 배터리 백업이라,
    # 지난 부팅의 잔재가 축 대조를 조용히 망가뜨릴 수 있다.
    COLD_ENV=""; NEWARGS=()
    for _a in "$@"; do
        if [ "$_a" = "--cold-cmos" ]; then COLD_ENV="CMOS_BOOT=cold"
        else NEWARGS+=("$_a"); fi
    done
    set -- ${NEWARGS[@]+"${NEWARGS[@]}"}
    echo "$MACH" > "$STAGEF"
    osa_launch prun env SDL_VIDEODRIVER=dummy $(osa_run_env "$RUNDIR") \
        KVM_HOST_DISKS="$HD" OSA_FOLDER_VOLUMES="$FV" OSA_MEDIA_OVERLAY_DIR="$MACH.lib/overlay" KVM_RUN_SECS=3600 SHOT_PATH="$H/shot.ppm" \
        KEY_PATH="$H/key" $COLD_ENV "$@" "$KVM_VMM"
    ;;
open|ui|cont|cmd|click|rclick|wheel|mmove|drag|hold|altf4|alt|ctrl|ctrlalt|win|shift|key|keysnap|peek|poke|vramdump|ramdump|vgatrace|note)
    # Drive the key-driven debug console (SIGUSR2 → VMM injects real keystrokes).
    #   prun open            # Ctrl+Alt+B → open the console (do this FIRST)
    #   prun cmd "<text>"    # type <text> + Enter  (ONLY works once console is open)
    #   prun cont            # type "cont" + Enter → leave the console
    #   prun click [dx dy [ms]]    # left-click (optionally nudge cursor by dx,dy first; hold ms, default 90)
#   prun mmove <dx> <dy>       # move the cursor only — no button (UI repaint tests)
    #   prun rclick                # right-click at the cursor · prun wheel <n> = n wheel notches (+ = up)
    #   prun drag [amp reps step]  # hold-and-jog cursor L/R = window drag (default 120 4 12)
    osa_alive || { echo "[prun] no live run"; exit 1; }
    kf="$H/key"
    case "$cmd" in
        open) printf 'open\n' > "$kf" ;;
        ui)   printf 'ui\n'   > "$kf" ;;   # Ctrl+Alt+Pause — hypervisor UI toggle
        cont) printf 'cont\n' > "$kf" ;;
        cmd)  shift; printf 'cmd %s\n' "$*" > "$kf" ;;
        click) shift; printf 'click %s\n' "$*" > "$kf" ;;
        mmove) shift; printf 'mmove %s\n' "$*" > "$kf" ;;   # pure motion, no button
        rclick) printf 'rclick\n' > "$kf" ;;                 # right button (host UI: Esc)
        wheel) shift; printf 'wheel %s\n' "$*" > "$kf" ;;   # wheel <n> notches (+ = up)
        drag) shift; printf 'drag %s\n' "$*" > "$kf" ;;
        altf4) printf 'altf4\n' > "$kf" ;;
        alt)  shift; printf 'alt %s\n' "$*" > "$kf" ;;
        ctrl) shift; printf 'ctrl %s\n' "$*" > "$kf" ;;
        ctrlalt) shift; printf 'ctrlalt %s\n' "$*" > "$kf" ;;   # Ctrl+Alt+<key> — user hotkeys
        win)  shift; printf 'win %s\n' "$*" > "$kf" ;;   # LWin+<key> — Win+R (Run) without the host
        shift) shift; printf 'shift %s\n' "$*" > "$kf" ;;   # LShift+<key> [n]
        key)  shift; printf 'key %s\n' "$*" > "$kf" ;;
        hold) shift; printf 'hold %s\n' "$*" > "$kf" ;;   # hold a key down N ms (default 2000)
        keysnap) shift; printf 'keysnap %s\n' "$*" > "$kf" ;;   # keysnap <key> [delay_ms]: inject key, [let the guest run], save SNAPDBG.BIN
        peek) shift; printf 'peek %s\n' "$*" > "$kf" ;;
        poke) shift; printf 'poke %s\n' "$*" > "$kf" ;;   # poke <hexaddr> <hexbyte...> — guest phys write (≤16 B)
        vramdump) shift; printf 'vramdump %s\n' "$*" > "$kf" ;;
        ramdump) shift; printf 'ramdump %s\n' "$*" > "$kf" ;;   # dump guest RAM (guest_pages) → file
        vgatrace) shift; printf 'vgatrace %s\n' "$*" > "$kf" ;;   # flush VGA activity trace → file (VGATRACE=1)
        note)     shift; printf 'note %s\n'     "$*" > "$kf" ;;   # phase marker inside the trace
    esac
    # ack marker: keysnap prints [keysnap], everything else [key]/[peek].  `^\[key`
    # matches both [key] and [keysnap]; peek acks with its own [peek].
    case "$cmd" in peek) mark='^\[peek\]' ;; poke) mark='^\[poke\]' ;; vramdump) mark='^\[vramdump\]' ;; ramdump) mark='^\[ramdump\]' ;; vgatrace) mark='^\[vgatr\]' ;; note) mark='^\[note\]' ;; *) mark='^\[key' ;; esac
    old=$(grep -c "$mark" "$LOGF" 2>/dev/null || echo 0)
    osa_signal USR2 || { echo "[prun] signal failed"; exit 1; }
    # injection is deliberately slow (~0.32s/char); wait for the VMM's ack line.
    # keysnap additionally runs a full snapshot save, so allow a longer window.
    for _ in $(seq 1 300); do
        new=$(grep -c "$mark" "$LOGF" 2>/dev/null || echo 0)
        [ "$new" != "$old" ] && break; sleep 0.2
    done
    grep -E "$mark" "$LOGF" 2>/dev/null | tail -1
    ;;
shot)
    out=${2:-$H/shot.png}; case "$out" in /*) ;; *) out="$PWD/$out";; esac
    osa_alive || { echo "[prun] no live run"; exit 1; }
    ppm="$H/shot.ppm"; old=$(stat -c %.9Y "$ppm" 2>/dev/null || echo 0)
    osa_signal USR1 || { echo "[prun] signal failed"; exit 1; }
    new=$old; for _ in $(seq 1 30); do new=$(stat -c %.9Y "$ppm" 2>/dev/null || echo 0); [ "$new" != "$old" ] && break; sleep 0.1; done
    [ "$new" = "$old" ] && { echo "[prun] shot timed out (no composite dump — booted?)"; exit 1; }
    python3 -c "from PIL import Image; Image.open('$ppm').save('$out')" && echo "[prun] shot → $out"
    ;;
status)  osa_status ;;
stop)    osa_stop ;;
wait)    shift; osa_wait "${1:?regex}" "${2:-120}" ;;
orphans) osa_orphans ;;
--clean) osa_stop >/dev/null 2>&1; rm -f /dev/shm/osa-prun.* 2>/dev/null; echo "[prun] cleaned handle + /dev/shm/osa-prun.*" ;;
once|*.ini|experiments/*)
    [ "$cmd" = once ] && shift
    CONFIG=${1:?usage: prun once <ini> [secs] [VAR=val...]}; shift || true
    SECS=15; case "${1:-}" in ''|*[!0-9]*) ;; *) SECS=$1; shift;; esac
    EXTRA=""
    # --persist is gone: the machine folder IS where the run writes (no tmpfs stage to copy back)
    for a in "$@"; do case "$a" in --persist) ;; *=*) EXTRA="$EXTRA $a";; esac; done
    prun_build_stage "$CONFIG" || exit $?
    LOG=$(mktemp -p /dev/shm osa-prun.XXXXXX.log); MARK=${LOG%.log}.mark; : > "$MARK"
    echo "$MACH" > "$STAGEF"
    echo "[prun] once: config=$CONFIG secs=$SECS"
    # shellcheck disable=SC2086
    # --cold-cmos: 정본과 같은 «매 부팅 초기화된 CMOS» (CMOS_BOOT=cold).  86run 은
    # 실행마다 template-vm 의 nvr 을 새로 복사하는데 우리 기본값은 배터리 백업이라,
    # 지난 부팅의 잔재가 축 대조를 조용히 망가뜨릴 수 있다.
    COLD_ENV=""; NEWARGS=()
    for _a in "$@"; do
        if [ "$_a" = "--cold-cmos" ]; then COLD_ENV="CMOS_BOOT=cold"
        else NEWARGS+=("$_a"); fi
    done
    set -- ${NEWARGS[@]+"${NEWARGS[@]}"}
    timeout $((SECS+25)) env $COLD_ENV SDL_VIDEODRIVER=dummy $(osa_run_env "$RUNDIR") \
        KVM_HOST_DISKS="$HD" OSA_FOLDER_VOLUMES="$FV" OSA_MEDIA_OVERLAY_DIR="$MACH.lib/overlay" KVM_RUN_SECS="$SECS" $EXTRA "$KVM_VMM" >"$LOG" 2>&1
    echo "[prun] exit=$? log=$LOG ($(wc -l <"$LOG") lines)"; grep -m1 -iE "RESULT:" "$LOG" || true
    echo "[prun] artifacts:"; find "$STAGE" -type f -newer "$MARK" 2>/dev/null | sed "s#$STAGE/#    #" | sort | head -40
    rm -f "$MARK"
    echo "[prun] machine folder $MACH / log $LOG ('prun --clean' to wipe the log)"
    ;;
*)
    sed -n '2,20p' "$0" | sed 's/^# \?//'
    ;;
esac
