#!/usr/bin/env bash
# vgatrace-record.sh — record one app's VGA activity into a trace file.
#
#   tools/vgatrace-record.sh <name> <ini> <boot_secs> [step...]
#
# A step is one of:
#   wait:<secs>        sleep
#   key:<name>         inject a named key (enter/esc/left/right/up/down/space...)
#   cmd:<text>         type <text> + Enter
#   note:<n>           phase marker inside the trace (cut points for analysis)
#   shot:<file>        screenshot (evidence that the app really got where we think)
#   settle:<secs>      wait until the screen STOPS changing (or <secs> elapse)
#
# Prefer settle: over wait: before injecting keys.  Boot time varies per app and
# per boot-menu memory choice — Tyrian with full EMM takes noticeably longer —
# and keys typed into a still-booting guest are swallowed (the keyboard buffer
# beeps) or, worse, leave a trace that recorded only a DOS prompt.
#
# Ends by dumping the trace to traces/<name>.vgtr and copying it out of the
# META stage.  The recording is the INPUT to the verifier's scenario list —
# see docs/device/DESIGN-VGA-VERIFIER.md.
set -u

cd "$(dirname "$0")/.."
name=${1:?usage: vgatrace-record.sh <name> <ini> <boot_secs> [steps...]}
ini=${2:?}
boot=${3:?}
shift 3

out=traces
mkdir -p "$out"

tools/prun.sh stop >/dev/null 2>&1
sleep 2
# REC_ENV lets a caller add extra env to the run.
tools/prun.sh start "$ini" VGATRACE=1 ${REC_ENV:-} >/dev/null 2>&1 || {
    echo "[rec] failed to start $ini"; exit 1; }
echo "[rec] $name: booting ${boot}s ($ini)"
sleep "$boot"

for step in "$@"; do
    what=${step%%:*}; arg=${step#*:}
    case "$what" in
        wait) sleep "$arg" ;;
        key)  tools/prun.sh key "$arg"  >/dev/null 2>&1 ;;
        cmd)  tools/prun.sh cmd "$arg"  >/dev/null 2>&1 ;;
        note) tools/prun.sh note "$arg" >/dev/null 2>&1 ;;
        shot) tools/prun.sh shot "$arg" >/dev/null 2>&1 ;;
        settle)
            # settle:<max>[:<min>] — poll the framebuffer until two consecutive
            # captures match, i.e. the guest stopped drawing.
            #
            # ★<min> is a FLOOR, and it is not optional in practice.  "Two
            # identical captures" is also true of a screen that has not started
            # changing yet: a boot menu sitting at "Time remaining: 00", a black
            # screen between stages, a BIOS page.  Measured — tyrian and keen1
            # both reported "settled after 15s" while still in the MS-DOS startup
            # menu, so every cmd: after them was typed into a booting guest and
            # swallowed, and both recordings captured a DOS prompt and nothing
            # else.  The failure is silent: the recipe runs, the trace is written,
            # and the table is simply missing the app.
            #
            # Boot time is also not a constant to hardcode past — the menu default
            # here is entry 3 (HIMEM + EMM386, 32MB EMS) and Tyrian under full EMM
            # takes substantially longer to reach its title than the other games.
            _max=${arg%%:*}; _min=${arg#*:}
            [ "$_min" = "$arg" ] && _min=0
            _prev=""; _t=0
            while [ "$_t" -lt "$_max" ]; do
                sleep 5; _t=$((_t + 5))
                tools/prun.sh shot /tmp/osa-settle.png >/dev/null 2>&1
                _cur=$(md5sum /tmp/osa-settle.png 2>/dev/null | cut -d' ' -f1)
                if [ "$_t" -ge "$_min" ] && [ -n "$_prev" ] && [ "$_cur" = "$_prev" ]; then break; fi
                _prev=$_cur
            done
            echo "[rec]   settled after ${_t}s (max=${_max} min=${_min})"
            ;;
        *)    echo "[rec] unknown step: $step" ;;
    esac
    echo "[rec]   $step"
done

tools/prun.sh vgatrace "/${name^^}.VGTR" 2>&1 | tail -1
# The staged META directory comes from the RUN HANDLE, not from a glob.
# `ls -d /dev/shm/osa-meta.* | tail -1` was picking whichever stale stage sorted
# last — five of them had accumulated from killed runs — so the dump landed in
# the live stage and the copy read an old one.  The symptom was
# "WARN: trace not found", after which the recorder left the PREVIOUS trace in
# place and exited 0: the next generation then regenerated the committed header
# from the untouched file and the run looked like a perfect reproduction.
# A silent false PASS is the worst outcome available here, so this reads the
# handle and fails loudly instead.
stage=$(cat "/tmp/osa-run/${OSA_SLOT:-default}/stage" 2>/dev/null)
src="$stage/${name^^}.VGTR"
if [ -n "$stage" ] && [ -f "$src" ]; then
    cp "$src" "$out/$name.vgtr"
    echo "[rec] $out/$name.vgtr  ($(stat -c%s "$out/$name.vgtr") bytes)"
else
    echo "[rec] ERROR: trace not written — stage='${stage:-<no handle>}' src='$src'" >&2
    echo "[rec]        leaving $out/$name.vgtr untouched; this run produced NOTHING." >&2
    exit 1
fi
