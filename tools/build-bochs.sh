#!/usr/bin/env bash
# tools/build-bochs.sh — build Bochs for OS Adapter device-emulation comparison.
#
# Source:   tools/bochs/  (upstream snapshot; local patches expected)
# Build:    build/bochs/        (VPATH out-of-tree, leaves source pristine)
# Binary:   build/bochs/bochs
#
# Rebuild trigger: any source file under tools/bochs/ newer than the
# binary forces a rebuild.  This mirrors the user-facing promise that
# "modify Bochs source → next run picks it up automatically."
#
# Usage:
#   tools/build-bochs.sh              # rebuild only if source changed
#   tools/build-bochs.sh --force      # unconditional rebuild
#   tools/build-bochs.sh --clean      # wipe build/bochs/ then rebuild
#   tools/build-bochs.sh --debugger   # include --enable-debugger (+magic-break)
#
# Configure flags are fixed: --with-sdl2 (GUI window for screenshots) +
# --with-nogui (blank-stub display for headless Claude runs via brun.sh
# --headless; both compiled in, bochsrc display_library picks at runtime),
# --enable-cdrom (CD ATAPI dev), --enable-logging, --enable-a20-pin,
# --enable-x86-64, --disable-docbook.  When --debugger is given the flags
# differ, so a flag-signature file forces reconfigure on mismatch.

set -euo pipefail

PROJECT_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BOCHS_SRC="$PROJECT_ROOT/tools/bochs"
BOCHS_BUILD="$PROJECT_ROOT/build/bochs"
BOCHS_BIN="$BOCHS_BUILD/bochs"
FLAG_FILE="$BOCHS_BUILD/.bochs-flags"

FORCE=0
CLEAN=0
DEBUGGER=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --force)    FORCE=1; shift ;;
        --clean)    CLEAN=1; shift ;;
        --debugger) DEBUGGER=1; shift ;;
        -h|--help)  sed -n '2,20p' "$0"; exit 0 ;;
        *) echo "build-bochs: unknown arg: $1" >&2; exit 2 ;;
    esac
done

if [[ ! -d "$BOCHS_SRC" ]]; then
    echo "build-bochs: source not found: $BOCHS_SRC" >&2
    exit 1
fi

if [[ "$CLEAN" == 1 ]]; then
    rm -rf "$BOCHS_BUILD"
fi

CONFIG_FLAGS=(
    --enable-cdrom
    --enable-logging
    --enable-a20-pin
    --enable-x86-64
    --with-sdl2
    # nogui = blank-stub display so Bochs runs fully headless (no X / no Xvfb,
    # no SDL "resolution out of display bounds" panic).  Both GUIs are compiled
    # in; bochsrc `display_library:` picks at runtime — sdl2 for the user's
    # interactive `make new-bochs`, nogui for Claude's headless 3-way axis
    # (brun.sh --headless).  Required so the 3-way comparison is Claude-runnable.
    --with-nogui
    --disable-docbook
    # Match OS Adapter's fixed guest device set (experiments/README.md §"고정
    # 세트"): SB16 ISA + NE2000 PCI are always present on our side, so the
    # 3-way baseline must include them too.  Changing this list bumps the
    # flag-signature file and forces a reconfigure on next build.
    --enable-sb16
    --enable-ne2000
    # OS Adapter's guest video adapter is a Cirrus Logic GD5446 (PCI 1013:00b8).  The 3-way baseline must present the SAME card,
    # so Bochs is built with its CLGD54xx SVGA extension (iodev/display/
    # svga_cirrus.cc).  Paired with brun.sh's `vga: extension=cirrus` +
    # cirrus VGABIOS.  Was std VGA before the Cirrus pivot — see
    # experiments/README.md §"고정 세트".
    --enable-clgd54xx
)
if [[ "$DEBUGGER" == 1 ]]; then
    CONFIG_FLAGS+=(--enable-debugger --enable-magic-break)
fi
FLAG_SIG="${CONFIG_FLAGS[*]}"

# ── Decide whether to skip rebuild ────────────────────────────────────
# Skip only if: binary exists AND flags haven't changed AND no source file
# is newer than the binary.
if [[ "$FORCE" == 0 && -x "$BOCHS_BIN" && -f "$FLAG_FILE" ]]; then
    if [[ "$(cat "$FLAG_FILE")" == "$FLAG_SIG" ]]; then
        # awk (not `sort | head -1`) — a `head -1` pipeline races against
        # find/sort when the pipe closes early and pipefail catches the
        # SIGPIPE as a 141 exit, killing the whole script intermittently.
        NEWEST_SRC_TS=$(find "$BOCHS_SRC" -type f \
            \( -name '*.c' -o -name '*.cc' -o -name '*.h' -o -name '*.hpp' \
            -o -name '*.S' -o -name '*.in' -o -name 'Makefile*' \
            -o -name 'configure' \) \
            -printf '%T@\n' 2>/dev/null \
            | awk 'BEGIN{m=0} $1+0>m{m=$1+0} END{printf "%.0f", m}')
        BIN_TS=$(stat -c '%Y' "$BOCHS_BIN")
        if [[ -n "$NEWEST_SRC_TS" && "$NEWEST_SRC_TS" -le "$BIN_TS" ]]; then
            echo "build-bochs: $BOCHS_BIN up to date"
            exit 0
        fi
    fi
fi

mkdir -p "$BOCHS_BUILD"

# ── Reconfigure if Makefile missing or flags changed ──────────────────
NEED_CONFIGURE=1
if [[ -f "$BOCHS_BUILD/Makefile" && -f "$FLAG_FILE" \
      && "$(cat "$FLAG_FILE")" == "$FLAG_SIG" ]]; then
    NEED_CONFIGURE=0
fi

# An out-of-tree (VPATH) build bakes the ABSOLUTE source path into every
# generated Makefile.  If the project tree is moved or renamed (e.g.
# UEFI-DOS → OS-Adapter) the baked srcdir no longer exists, so VPATH can't
# resolve the .cc sources — make fails with "no rule to make target
# 'hdimage.cc'".  The flag-signature check above doesn't catch this (flags
# are unchanged), so detect a stale baked srcdir and force a reconfigure
# (which wipes + regenerates all Makefiles against the current path).
if [[ "$NEED_CONFIGURE" == 0 ]]; then
    baked_srcdir=$(sed -n 's/^srcdir[[:space:]]*=[[:space:]]*//p' \
                   "$BOCHS_BUILD/Makefile" 2>/dev/null | head -1)
    if [[ "$baked_srcdir" != "$BOCHS_SRC" ]]; then
        echo "build-bochs: build tree configured for '$baked_srcdir' but source" \
             "is now '$BOCHS_SRC' (tree moved) — reconfiguring"
        NEED_CONFIGURE=1
    fi
fi

if [[ "$NEED_CONFIGURE" == 1 ]]; then
    echo "build-bochs: configuring (${CONFIG_FLAGS[*]})"
    # Wipe build tree when flags change to avoid stale objects.
    find "$BOCHS_BUILD" -mindepth 1 -not -name '.bochs-flags' -exec rm -rf {} + 2>/dev/null || true
    (cd "$BOCHS_BUILD" && "$BOCHS_SRC/configure" "${CONFIG_FLAGS[@]}") \
        > "$BOCHS_BUILD/configure.log" 2>&1 || {
        echo "build-bochs: configure failed, see $BOCHS_BUILD/configure.log" >&2
        tail -20 "$BOCHS_BUILD/configure.log" >&2
        exit 1
    }
    echo "$FLAG_SIG" > "$FLAG_FILE"
fi

echo "build-bochs: make -j$(nproc)"
(cd "$BOCHS_BUILD" && make -j"$(nproc)") > "$BOCHS_BUILD/build.log" 2>&1 || {
    echo "build-bochs: make failed, see $BOCHS_BUILD/build.log" >&2
    tail -30 "$BOCHS_BUILD/build.log" >&2
    exit 1
}

if [[ ! -x "$BOCHS_BIN" ]]; then
    echo "build-bochs: binary not produced: $BOCHS_BIN" >&2
    exit 1
fi
touch "$BOCHS_BIN"   # refresh mtime so next no-op run sees binary newer than sources
echo "build-bochs: built $BOCHS_BIN"
