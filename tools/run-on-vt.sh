#!/bin/bash
# run-on-vt.sh <log> <rcfile> <command...> — run <command> as root on a fresh VT,
# then come back to the VT we started from.  `make new DRM=1` uses it.
#
# The DRM tier (kvm-vmm-drm: KMS page flips + evdev) needs DRM master, which the X
# server holds while its VT is in front.  Typing the run on a bare VT means no
# shell history, no clipboard — so the run is started from the X terminal instead
# and only the VMM goes to the other VT (openvt -s switches to it; X drops master
# when its VT goes to the back).  When the command ends — or dies — the trap
# switches back (Ctrl+Alt+F<n> by hand if even that fails).
#
# The VT shows the output; <log> keeps it for reading back on the desktop and
# <rcfile> the command's exit status (openvt does not pass it through).

log=$1 rcf=$2; shift 2
prev=$(cat /sys/class/tty/tty0/active 2>/dev/null); prev=${prev#tty}
owner=$(stat -c %u:%g "$(dirname "$log")")
: > "$log"; echo 1 > "$rcf"

echo "[run-on-vt] the VMM runs on a new VT; this terminal waits.  Back to tty${prev:-?} when it ends."
sudo openvt -s -w -- bash -c '
    prev=$1 log=$2 rcf=$3 owner=$4; cd "$5" || exit 1; shift 5
    trap "chown $owner \"$log\" \"$rcf\" 2>/dev/null; [ -n \"$prev\" ] && chvt $prev" EXIT
    "$@" 2>&1 | tee "$log"
    echo "${PIPESTATUS[0]}" > "$rcf"
' _ "$prev" "$log" "$rcf" "$owner" "$PWD" "$@"
exit "$(cat "$rcf" 2>/dev/null || echo 1)"
