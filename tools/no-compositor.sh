#!/bin/bash
# no-compositor.sh <command...> — run <command> with the desktop compositor off,
# then put it back as it was.
#
# The dev-box window goes through the X compositor (xfwm4) like any window, and
# that costs about two frames between our submit and the screen: measured
# 2026-10-31 on a Win98 desktop, host pointer → guest cursor on screen 69 ms
# with compositing, 42 ms without.  The window's _NET_WM_BYPASS_COMPOSITOR hint
# (SDL sets it) is not honoured for a non-fullscreen window, so the switch is
# the desktop's own setting — flipped only while the VMM runs.
#
# Runs as the desktop user (xfconf talks to the session bus), so it wraps the
# sudo, not the other way round.  No xfwm4 / xfconf → runs the command as is.
# NO_COMPOSITOR=0 leaves the desktop alone.

if [ "${NO_COMPOSITOR:-1}" = 0 ] || ! command -v xfconf-query >/dev/null 2>&1 \
   || ! pgrep -x xfwm4 >/dev/null 2>&1; then
    exec "$@"
fi

prev=$(xfconf-query -c xfwm4 -p /general/use_compositing 2>/dev/null)
if [ "$prev" != true ]; then
    exec "$@"                          # already off — nothing to restore
fi

restore() { xfconf-query -c xfwm4 -p /general/use_compositing -s true 2>/dev/null; }
trap restore EXIT
trap 'exit 130' INT TERM HUP
xfconf-query -c xfwm4 -p /general/use_compositing -s false 2>/dev/null \
    && echo "[no-compositor] desktop compositing off while the VMM runs (NO_COMPOSITOR=0 keeps it)"
"$@"
