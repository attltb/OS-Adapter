#!/bin/bash
# tools/wbox.sh — the Windows BOX RUNNER harness (Git Bash): experiments the way the user runs a machine on Windows —
# the Manager (as the «OS Adapter» shortcut starts it, src/install/osa_manager_win.c) → Start → the machine in its window.
# wprun runs the VMM straight on a machine folder instead (no Manager · no box_prepare · no per-computer window size).
#
#   ★short form (PowerShell: tools\wbox …  — tools/wbox.cmd):
#   wbox <ini>                        its machine (remade from the ini, as `make new`) → the Manager → Start
#   wbox <ini> <ini> …                all of them into the install folder → the Manager (pick one there)
#   wbox                              the Manager with the machines made so far
#   wbox --keep <ini> …               the machines as they stand (disks · CMOS · snapshots kept)
#   (an ini's library disks come too — §box-lib: doskit · winkit as images + overlay, media CDs from their source
#    folders on the data volume · tools/win-lib-disks.sh; kept in build/win/wbox/lib/<name>.env for later `start`s)
#   machine name = the ini path: experiments/ini/msdoskr/trio64/bench.ini → msdoskr-trio64-bench
#
#   wbox make <name> <ini> [--keep]   ini → machine <name> in the install folder (tools/make-install-dir.sh --no-kernel
#                                     --no-assets: machines/<name>/ + its disks in the shared pool disks/<name>-*.IMG)
#   wbox start [<name>] [secs]        the Manager; with <name>: it starts that machine at once (OSA_MANAGER_START = the
#                                     shortcut's --start: box_prepare → start_machine → re-exec, so one run and one handle.
#                                     Started from the list with Enter a machine is a process of its own — §multi).
#                                     secs = KVM_RUN_SECS safety limit (default 3600)
#   wbox shot <out.png>               the frame on screen (Manager or machine) → PNG
#   wbox key '<directive>'            one KEY_PATH directive (prun/wprun syntax: key enter · cmd <text> = text + Enter · open · cont …)
#                                     (qsave · qload = Quick Save / Load as the hotkey does)
#   wbox wait <regex> [secs]          until the log has it (or the run ended)
#   wbox stop | alive | pid | log [n]
#
#   WBOX_INSTALL  the install folder (default build/win/box; a real installed one works too)
#   WBOX_EXE      the program (default build/win/osa-vmm.exe = what the installer ships · osa-vmm-debug.exe for symbols)
#   WBOX_ENV      extra PowerShell env assignments, e.g. "\$env:JIT_STATS='ring0:2';"
#
# The run keeps one handle across the re-execs (each is a new process on Windows — compat.c osa_execv): OSA_RUN_TAG
# names the shot/key events after the run, OSA_PIDFILE gets each process's pid.
set -u
R=$(cd "$(dirname "$0")/.." && pwd)
H=$R/build/win/wbox; mkdir -p "$H"
INST=${WBOX_INSTALL:-$R/build/win/box}
EXE=${WBOX_EXE:-$R/build/win/osa-vmm.exe}
TAG=wbox
PY=$("$R/tools/osa-tool.sh" python) || exit 1
OSARUN=$("$R/tools/osa-tool.sh" osa-run) || exit 1
WIN() { cygpath -w "$1"; }
pid() { tr -d '\r\n' 2>/dev/null < "$H/pid"; }
alive() { local p; p=$(pid); [ -n "$p" ] && tasklist //FI "PID eq $p" 2>/dev/null | grep -qi "osa-vmm"; }
sig() {   # sig shot|key — set the run's named event
    powershell.exe -NoProfile -Command "\$ev=\$null; if ([System.Threading.EventWaitHandle]::TryOpenExisting('Local\\osa-$1-$TAG', [ref]\$ev)) { [void]\$ev.Set(); 'set' } else { 'no event' }" | tr -d '\r'
}
ini_name() {   # experiments/ini/msdoskr/trio64/bench.ini → msdoskr-trio64-bench (the Makefile's RUN_KEY, / → -)
    local p=${1//\\//}; p=${p#./}; p=${p#experiments/ini/}; p=${p#experiments/}; p=${p%.ini}; echo "${p//\//-}"
}
# ── the short form: wbox [--keep] [<ini> …] ───────────────────────────────────────────────────────────────────────
#   one ini   → (re)make its machine from the ini, the Manager, Start it
#   several   → make them all, the Manager stays on its list (pick one there)
#   none      → the Manager with the machines made so far
case "${1:-}" in
""|--keep|*.ini|*.INI)
    K=""; INIS=()
    for a in "$@"; do
        case "$a" in
            --keep) K=--keep ;;
            *) a=${a//\\//}
               [ -f "$a" ] || [ -f "$R/$a" ] || { echo "[wbox] no ini $a"; exit 1; }
               [ -f "$a" ] && a=$(realpath --relative-to="$R" "$a")
               INIS+=("$a") ;;
        esac
    done
    if alive; then echo "[wbox] stopping the previous run (pid $(pid))"; "$0" stop >/dev/null; fi
    for I in "${INIS[@]}"; do
        N=$(ini_name "$I")
        echo "[wbox] machine $N ← $I${K:+ (--keep)}"
        "$0" make "$N" "$I" $K | grep -aE '^\[install\] .*ready|ERROR|error|FAIL|missing' || true
        [ -d "$INST/machines/$N" ] || { echo "[wbox] machine $N was not made (see above)"; exit 1; }
        # §box-lib — the ini's library disks (doskit · winkit · media folders), given to the Manager at start
        mkdir -p "$H/lib"; rm -f "$H/lib/$N.env"
        LIBOUT=$("$R/tools/win-lib-disks.sh" "$I" "$H/lib/$N" ${K:+keep}) || { echo "[wbox] library disks of $N failed (above)"; exit 1; }
        printf '%s\n' "$LIBOUT" > "$H/lib/$N.env"
        sed -n 's/^HD=\(..*\)/[wbox]   library disks: \1/p; s/^FV=\(..*\)/[wbox]   media folders: \1/p' "$H/lib/$N.env"
    done
    if [ "${#INIS[@]}" -eq 1 ]; then exec "$0" start "$(ini_name "${INIS[0]}")"; fi
    exec "$0" start ;;
make)
    N=${2:?name}; I=${3:?ini}; K=""; [ "${4:-}" = --keep ] && K=--keep
    ( cd "$R" && "$PY" tools/config.py runs-on box "$I" ) || exit 1      # not one about this computer's own disks
    mkdir -p "$INST"
    # boot/PIECES (self-update piece hashes) needs `osa-install piece-hash`, which the Windows build lacks (self-update is
    # not ported) — its noise is dropped and the empty file removed: this folder is never self-updated.
    # §wbox-cow (12-19) — the guest disks are not copied: a disk of ≥ 256 MB is the master (read-only) + an overlay of
    #   this machine's writes (run-guest-images.sh RUN_GUEST_COW · disk.c §run-cow) — remaking the machine = deleting the
    #   overlay (an 8 GB XP master copy took ~2 min a run).  Smaller disks (the scenario disk the harness reads back) stay
    #   copies.  ★the C: image file is then a stand-in: read the guest's C: through the VMM, not the file.  WBOX_COW=0 = copies.
    "$OSARUN" "cd '$(cygpath -u "$R")' && RUN_GUEST_COW=${WBOX_COW:-1} RUN_GUEST_COW_MIN_MB=256 OSA_INSTALL_TOOL=build/win/osa-install.exe tools/make-install-dir.sh '$(cygpath -u "$INST")' --machine '$N=$I' --no-kernel --no-assets $K" 2>&1 \
        | grep -avE '^usage: osa-install|^ +osa-install |^ +\[--(mok-password|check)'
    rm -f "$INST/boot/PIECES" ;;
start)
    N=${2:-}; S=${3:-3600}
    alive && { echo "[wbox] already running (pid $(pid))"; exit 1; }
    [ -d "$INST/machines" ] || { echo "[wbox] no install folder at $INST (wbox make … first)"; exit 1; }
    [ -f "$EXE" ] || { echo "[wbox] no $EXE (osa-run 'tools/win-vmm-build.sh')"; exit 1; }
    rm -f "$H/pid" "$H/shot.ppm"; : > "$H/key"; : > "$H/log"; : > "$H/err"
    mkdir -p "$INST/manager"
    SEL=""; [ -n "$N" ] && SEL="\$env:OSA_MANAGER_START='$N';"    # §multi: Enter in the list would open the machine in a process of its own — this way it is one run, one handle
    # §box-lib — the library disks of machines made by `wbox <ini>` (tools/win-lib-disks.sh · src/ui/ui_manager.c
    # box_lib_disks): disks per machine, media folders together; the media overlay of the selected machine (or the first)
    LIBENV=""; BL=""; BF=""; OV=""
    for f in "$H"/lib/*.env; do
        [ -f "$f" ] && [ -d "$INST/machines/$(basename "$f" .env)" ] || continue
        m=$(basename "$f" .env); hd=$(sed -n 's/^HD=//p' "$f" | tr -d '\r'); fv=$(sed -n 's/^FV=//p' "$f" | tr -d '\r')
        [ -n "$hd" ] && [ "$hd" != none ] && BL="${BL:+$BL;}$m=$hd"
        IFS=';' read -r -a FVS <<< "$fv"
        for v in "${FVS[@]}"; do [ -n "$v" ] || continue; case ";$BF;" in *";$v;"*) ;; *) BF="${BF:+$BF;}$v" ;; esac; done
        { [ -z "$OV" ] || [ "$m" = "$N" ]; } && OV=$(cygpath -w "$H/lib/$m/overlay")
    done
    [ -n "$BL" ] && LIBENV="\$env:OSA_BOX_LIB_DISKS='$BL';"
    [ -n "$BF" ] && LIBENV="$LIBENV \$env:OSA_FOLDER_VOLUMES='$BF';"
    [ -n "$OV" ] && LIBENV="$LIBENV \$env:OSA_MEDIA_OVERLAY_DIR='$OV';"
    # the shortcut's environment (osa_manager_win.c) + the harness's own (tag · pid file · shot/key paths · time limit),
    # started as the shortcut starts it: no console window (tools/wbox-launch.ps1 — CREATE_NO_WINDOW)
    powershell.exe -NoProfile -ExecutionPolicy Bypass -Command "\$env:OSA_MANAGER='1'; \$env:OSA_REMOTE='1'; \$env:OSA_INSTALL='$(WIN "$INST")'; \
        \$env:META_MOUNT='$(WIN "$INST")\\manager'; \$env:OSA_ASSETS='$(WIN "$INST")\\boot'; \$env:KVM_RUN_SECS='$S'; \
        \$env:OSA_RUN_TAG='$TAG'; \$env:OSA_PIDFILE='$(WIN "$H")\\pid'; \$env:SHOT_PATH='$(WIN "$H")\\shot.ppm'; \
        \$env:KEY_PATH='$(WIN "$H")\\key'; $SEL $LIBENV ${WBOX_ENV:-} \
        & '$(WIN "$R/tools/wbox-launch.ps1")' -Exe '$(WIN "$EXE")' -Dir '$(WIN "$R")' -Out '$(WIN "$H")\\log' -Err '$(WIN "$H")\\err'" </dev/null >/dev/null 2>&1   # no pipe: the VMM would inherit it
    for i in $(seq 1 100); do [ -s "$H/pid" ] && break; sleep 0.2; done
    echo "[wbox] Manager pid $(pid) · install $INST · log $H/log"
    if [ -n "$N" ]; then
        "$0" wait '\[manager\] screen' 60 >/dev/null || { echo "[wbox] the Manager did not come up"; exit 1; }
        grep -aq "\[manager\] .*machine(s)" "$H/log" && echo "[wbox] $(grep -a '\[manager\] .*machine(s)' "$H/log" | tail -1)"
        "$0" wait "\[manager\] start '$N'" 60 >/dev/null && echo "[wbox] Start '$N' (box runner)" \
            || { echo "[wbox] Start did not happen — the status line says why: wbox shot"; exit 1; }
    fi ;;
shot)
    OUT=${2:-$H/shot.png}; alive || { echo "[wbox] not running"; exit 1; }
    before=$(stat -c %Y.%s "$H/shot.ppm" 2>/dev/null || echo none)
    sig shot >/dev/null
    for i in $(seq 1 100); do
        now=$(stat -c %Y.%s "$H/shot.ppm" 2>/dev/null || echo none); [ "$now" != "$before" ] && [ "$now" != none ] && break; sleep 0.1
    done
    "$PY" - "$(WIN "$H/shot.ppm")" "$(WIN "$OUT")" <<'PY'
import sys, zlib, struct
d = open(sys.argv[1], 'rb').read()
parts = d.split(b'\n', 3); w, h = map(int, parts[1].split()); px = parts[3]
raw = b''.join(b'\0' + px[y * w * 3:(y + 1) * w * 3] for y in range(h))
ch = lambda t, b: struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b) & 0xffffffff)
open(sys.argv[2], 'wb').write(b'\x89PNG\r\n\x1a\n' + ch(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                               ch(b'IDAT', zlib.compress(raw, 6)) + ch(b'IEND', b''))
print('[wbox] shot %dx%d -> %s' % (w, h, sys.argv[2]))
PY
    ;;
key)
    alive || { echo "[wbox] not running"; exit 1; }
    printf '%s\n' "${2:?directive}" > "$H/key"
    sig key;;
wait)
    RX=${2:?regex}; T=${3:-120}; t0=$(date +%s)
    while [ $(( $(date +%s) - t0 )) -lt "$T" ]; do
        grep -aqE "$RX" "$H/log" "$H/err" 2>/dev/null && { echo "[wbox] seen: $RX"; exit 0; }
        alive || { sleep 1; alive || { echo "[wbox] run ended"; exit 2; }; }
        sleep 0.5
    done
    echo "[wbox] timeout ($T s): $RX"; exit 1;;
stop)
    alive || { echo "[wbox] not running"; exit 0; }
    taskkill //F //PID "$(pid)" >/dev/null
    for i in $(seq 1 50); do alive || break; sleep 0.1; done
    alive && echo "[wbox] still running (pid $(pid))" || echo "[wbox] stopped";;
alive) alive && echo yes || echo no;;
pid)   pid; echo;;
log)   grep -a -v 'present\] pub-gap' "$H/log" | tail -n "${2:-40}";;
*) sed -n 2,26p "$0";;
esac
