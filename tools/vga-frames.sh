#!/usr/bin/env bash
# vga-frames.sh — get every frame a scenario draws, on both axes, in one boot.
#
#   tools/vga-frames.sh clsbisec         # every step, both axes
#   tools/vga-frames.sh clsbisec 5       # only step 5
#   tools/vga-frames.sh vgacase "00 01 02 05 06 08"   # those rows, one boot each axis
#   tools/vga-frames.sh clsbisec off     # stop dumping
#   tools/vga-frames.sh clsbisec --extract-only   # re-extract without re-running
#
# The scenario dumps its own frames to files on the guest disk (vga_dump.h,
# through the unit tester's READ_RECT command), so this needs no screenshot
# tooling and works identically on the oracle: 86Box implements the same
# protocol, and both axes therefore produce their frames through the same path.
#
# Why this exists.  The hold switch (vga-hold.sh) gives ONE frame per boot, so
# looking at a 22-scenario catalogue of ~20 steps each would have been hundreds
# of boots.  And the pixels here are the same snapshot the screen CRC is
# computed over, so a picture can never disagree with the number beside it.
#
# Output: build/frames/<scenario>/{ours,86box}/F<nn>.png
set -u
cd "$(dirname "$0")/.."

name=${1:?usage: vga-frames.sh <scenario> [step|off|--extract-only]}
what=${2:-all}
ini=experiments/ini/video/$name.ini
[ -f "$ini" ] || { echo "vga-frames: no ini for $name" >&2; exit 1; }

out=build/frames/$name

# Largest partition start = the guest FAT volume, same rule read-guest-report.sh
# uses.  Deriving it beats a constant: the masters have been re-laid-out before.
part_off() {
    sfdisk -d "$1" 2>/dev/null |
        awk '/start=/{ s=$4; gsub(",","",s); if (s+0 > m) m = s+0 } END{ print (m+0) * 512 }'
}

inject() {   # $1 = image, $2 = tmpfile ("" removes DUMP.TXT)
    [ -f "$1" ] || return 0
    local off; off=$(part_off "$1")
    [ "${off:-0}" -gt 0 ] || return 0
    if [ -n "$2" ]; then
        MTOOLS_SKIP_CHECK=1 mcopy -o -i "$1"@@"$off" "$2" ::/DUMP.TXT 2>/dev/null &&
            echo "  $1 <- DUMP.TXT=$what"
    else
        MTOOLS_SKIP_CHECK=1 mdel -i "$1"@@"$off" ::/DUMP.TXT 2>/dev/null &&
            echo "  $1 -- DUMP.TXT removed"
    fi
}

extract() {  # $1 = image, $2 = destination dir
    [ -f "$1" ] || { echo "  (no image $1)"; return 0; }
    local off; off=$(part_off "$1")
    [ "${off:-0}" -gt 0 ] || return 0
    rm -rf "$2"; mkdir -p "$2"
    MTOOLS_SKIP_CHECK=1 mcopy -n -i "$1"@@"$off" "::/F*.RAW" "$2/" 2>/dev/null
    local n; n=$(ls "$2"/*.RAW 2>/dev/null | wc -l)
    if [ "$n" -eq 0 ]; then
        echo "  no frames in $1"
        return 0
    fi
    # Keep the .RAW on a conversion failure: re-extracting is cheap but the
    # images are the only copy, and deleting the source because the converter
    # choked would throw away a run.
    tools/frame-raw2png.py "$2"/*.RAW -o "$2" && rm -f "$2"/*.RAW
}

ourimg=$(make --no-print-directory print-c-img CONFIG="$ini" 2>/dev/null)

# The image the ini actually boots, and the oracle's flat copy of it.  Both are
# READ OUT of the ini rather than guessed from the scenario name, because a
# scenario name and its fixture are not the same thing: vgafuzz-trio64.ini runs the
# vgafuzz binary off build/fixtures/installed-vgafuzz.img, and build-86box-disk.sh
# names its flat disk after that MASTER (`build/86box-$(basename master)`).  Guessed
# names simply do not exist for such an ini, so the gate landed nowhere and the
# extraction reported "no frames" — which reads exactly like a broken dumper.
fixture=$(tools/config.py c-image-source "$ini")

# RESOLVED ON EACH USE, never once up front.  86run.sh CREATES this file during
# the run, so a resolution done before the run tests `-f` on a path that does not
# exist yet, falls through to the `ls` fallback, and — when no older 86box-*
# image happens to match either — yields the EMPTY STRING.  extract() then prints
# "(no image )" and exits 0, which reads exactly like an oracle that drew nothing.
# Measured: a full 25-minute both-axes run whose oracle frames were silently
# never collected, with the failure visible only as two spaces in the log.
orc_img() {
    local p="build/86box-$(basename "${fixture%.img}").img"
    [ -f "$p" ] || p=$(ls -t build/86box-installed-*.img 2>/dev/null | head -1)
    printf '%s' "$p"
}

if [ "$what" = "--extract-only" ]; then
    orcimg=$(orc_img)
    echo "=== $name : our axis"    ; extract "$ourimg" "$out/ours"
    echo "=== $name : 86Box oracle"; extract "$orcimg" "$out/86box"
    exit 0
fi

tmp=""
if [ "$what" != "off" ]; then
    tmp=$(mktemp); trap 'rm -f "$tmp"' EXIT
    [ "$what" = "all" ] && printf '*\n' > "$tmp" || printf '%s\n' "$what" > "$tmp"
fi

# The FIXTURE is the source both axes copy from — prun rebuilds its GPT wrapper
# and 86run rebuilds its converted image on every launch, so a file written only
# into those is wiped before the guest ever sees it.  vga-hold.sh learned this
# the expensive way; the run simply went straight through to the end.
#
# Which forces the ORDER: build the fixture, THEN inject.  verify-vga.sh below
# runs make, and a make that decides to rebuild the fixture re-clones it from the
# master and takes the DUMP.TXT with it — the run then dumps nothing and looks
# like the gate is broken.  This used to be a note telling the reader to run
# `make` first; remembering it is precisely what failed, so it is done here.
build_fixture() {
    [ -n "$fixture" ] || return 0
    make --no-print-directory "$fixture" >/dev/null 2>&1 ||
        { echo "vga-frames: fixture build failed ($fixture)" >&2; exit 1; }
}
build_fixture

echo "=== DUMP.TXT"
inject "$fixture" "$tmp"
inject "$ourimg" "$tmp"
inject "$(orc_img)" "$tmp"

[ "$what" = "off" ] && exit 0

bash tools/verify-vga.sh "$name"

echo "=== extracting frames"
extract "$ourimg" "$out/ours"
extract "$(orc_img)" "$out/86box"
echo "[frames] $out/{ours,86box}/"
