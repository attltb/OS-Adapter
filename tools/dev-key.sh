#!/usr/bin/env bash
# tools/dev-key.sh — drive a running `make new` (dev-run-vmm) session by keystroke.
#
# The VMM already has a headless key-injection path: with KEY_PATH set it
# reads ONE line from that file each time it gets SIGUSR2 (src/host/vmm_test.c,
# key_pump_tick / key_sig).  prun.sh drives it for the appliance harness; this is
# the same protocol for the dev-box harness, where the VMM runs under sudo and so
# needs a privileged kill.
#
# Why it exists: an interactive install is 12 minutes of hand-driven dialogs, and
# every instrument change means driving it again.  With a snapshot .ini for the
# starting state plus this, a repro becomes one reproducible command line.
#
# Usage — launch with the key path set, then send a whole sequence in one go
# (one sudo prompt for the lot):
#
#   KEY_PATH=/tmp/osa-key make new CONFIG=experiments/ini/win95/cirrus/install-kor.ini
#
#   tools/dev-key.sh 'key enter' 'key enter' \
#                    open 'cmd log io on' 'cmd cont' \
#                    'key enter'
#
# Commands are passed through verbatim; see vmm_test.c for the full set:
#   key <name>      tap a named key   (enter esc tab up down left right f1..f12 …)
#   open            Ctrl+Alt+B (debug console)
#   cmd <text>      type <text> into the console + Enter  (console must be OPEN)
#   cont            leave the console
#   keysnap <name> [ms]  tap the key, [let the guest run ms], then save /SNAPSHOT/SNAPDBG.BIN
#   note <text>     drop a marker line into the serial log
#
# Env:
#   KEY_PATH  key file (default /tmp/osa-key) — must match the launch
#   DELAY         seconds between commands (default 1.5).  The VMM polls at
#                 100 ms, but a dialog needs time to repaint before the next key
#                 lands, and `cmd` types a whole string one scancode at a time.
set -euo pipefail

KEY_PATH="${KEY_PATH:-/tmp/osa-key}"
DELAY="${DELAY:-1.5}"

[ $# -gt 0 ] || { sed -n '2,40p' "$0" | sed 's/^# \?//'; exit 2; }

# The VMM runs as root under dev-run-vmm.sh, so find it and signal it as root.
PID=$(pgrep -f '[k]vm-vmm' | head -1 || true)
[ -n "$PID" ] || { echo "dev-key: no running kvm-vmm found (start it first)" >&2; exit 1; }

# Make sure the VMM (root) can read what we write, and that we can rewrite it.
: > "$KEY_PATH"; chmod 666 "$KEY_PATH" 2>/dev/null || true

# SIGUSR2 kills a VMM that has not installed its handler yet (default action =
# terminate) — wait for its bit (12 → bit 11) in SigCgt first.
for _ in $(seq 1 1200); do
    cgt=$(awk '/^SigCgt:/{print $2}' "/proc/$PID/status" 2>/dev/null)
    [ -n "$cgt" ] && (( (16#$cgt >> 11) & 1 )) && break
    sleep 0.05
done
(( (16#${cgt:-0} >> 11) & 1 )) || { echo "dev-key: pid $PID does not catch SIGUSR2 (KEY_PATH unset or not up yet)" >&2; exit 1; }

echo "dev-key: pid=$PID key=$KEY_PATH delay=${DELAY}s  ($# command(s))"
for c in "$@"; do
    printf '%s\n' "$c" > "$KEY_PATH"
    sudo kill -USR2 "$PID"
    echo "  -> $c"
    sleep "$DELAY"
done
echo "dev-key: done"
