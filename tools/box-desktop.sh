#!/bin/bash
# tools/box-desktop.sh CMD… — run CMD on a desktop of its own: a headless GNOME (Ubuntu's mode, its dock too) with its own session bus and
# runtime folder.  The box runner's window tests go here, never on the user's desktop: 2026-12-31 the dock crashed gnome-shell twice while our
# windows restarted, and the whole login session went with it (docs/cpu/BOX-RUNNER-CHECK.md).  Exit = CMD's; 99 = the desktop itself died.
#   BOXD_SIZE="1920x1080 1280x1024" = two monitors · the desktop's log: build/box-desktop/<pid>/shell.log · sound still goes to the user's speakers
set -u
[ $# -gt 0 ] || { sed -n 2,5p "$0"; exit 2; }
R=$(cd "$(dirname "$0")/.." && pwd); D=$R/build/box-desktop/$$; mkdir -p "$D"/{config,data,cache,state}
RT=$(mktemp -d "${TMPDIR:-/tmp}/osa-desk.XXXXXX"); chmod 700 "$RT"       # short: socket paths have a limit
export PULSE_SERVER="${PULSE_SERVER:-unix:$XDG_RUNTIME_DIR/pulse/native}" REAL_RT=$XDG_RUNTIME_DIR
export XDG_RUNTIME_DIR=$RT D RT; unset WAYLAND_DISPLAY DISPLAY DBUS_SESSION_BUS_ADDRESS GNOME_SETUP_DISPLAY XAUTHORITY
exec 3>&1; dbus-run-session -- bash -c '
    env XDG_CONFIG_HOME=$D/config XDG_DATA_HOME=$D/data XDG_CACHE_HOME=$D/cache XDG_STATE_HOME=$D/state XDG_CURRENT_DESKTOP=ubuntu:GNOME GNOME_SHELL_SESSION_MODE=ubuntu \
        gnome-shell --mode=ubuntu --headless $(for m in ${BOXD_SIZE:-1920x1080}; do echo --virtual-monitor $m; done) --wayland-display=osa-desk > "$D/shell.log" 2>&1 &
    S=$!
    for _ in $(seq 100); do [ -S "$RT/osa-desk" ] && break; kill -0 $S 2>/dev/null || break; sleep .1; done
    [ -S "$RT/osa-desk" ] || { echo "box-desktop: no desktop: $D/shell.log" >&3; exit 99; }
    sleep 1; export WAYLAND_DISPLAY=osa-desk SDL_VIDEODRIVER=wayland XDG_CURRENT_DESKTOP=ubuntu:GNOME
    "$@" >&3; r=$?
    if ! kill -0 $S 2>/dev/null; then echo "box-desktop: ★the desktop died: $D/shell.log" >&3; r=99; fi
    kill $S 2>/dev/null; wait $S 2>/dev/null; exit $r' box "$@" 2> "$D/bus.log"
r=$?; rm -rf -- "$RT"; exit $r
