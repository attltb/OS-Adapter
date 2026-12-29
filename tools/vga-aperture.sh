#!/usr/bin/env bash
# vga-aperture.sh — get the BYTES behind an `rb` mismatch, on both axes, one boot each.
#
#   tools/vga-aperture.sh vgafuzz-trio64 "05 18 4A 51 AE"
#   tools/vga-aperture.sh vgafuzz-trio64 off            # remove the gate
#   tools/vga-aperture.sh vgafuzz-trio64 --extract-only # re-extract, no run
#
# The scenario reads its own 0xA0000 window back into V<nn>.RAW (vga_dump.h
# §aperture) for the rows a VDUMP.TXT gate names, so both axes produce the file
# through the identical guest code and no host tooling is in the loop.
#
# Same shape as vga-frames.sh, one thing different and it matters: the gate has to
# land in the FIXTURE, not in the images.  prun rebuilds its GPT wrapper and 86run
# rebuilds its flat disk on every launch, both from the fixture, so a file written
# only into those is gone before the guest boots (vga-frames.sh pays for this
# lesson in a comment; here the scenario's ini can also name a fixture whose name
# does not match the scenario — vgafuzz-trio64 runs the vgafuzz binary — so the
# fixture is read out of the ini instead of guessed from the name).
#
# Output: build/aperture/<scenario>/{ours,86box}/V<nn>.RAW  + tools/aperture-diff.py
set -u
cd "$(dirname "$0")/.."

name=${1:?usage: vga-aperture.sh <scenario> [hex-steps|off|--extract-only]}
what=${2:-all}
ini=experiments/ini/video/$name.ini
[ -f "$ini" ] || { echo "vga-aperture: no ini for $name" >&2; exit 1; }

out=build/aperture/$name

part_off() {   # largest partition start = the guest FAT volume
    sfdisk -d "$1" 2>/dev/null |
        awk '/start=/{ s=$4; gsub(",","",s); if (s+0 > m) m = s+0 } END{ print (m+0) * 512 }'
}

# The image the ini boots.  `image = build/fixtures/installed-vgafuzz.img` for the
# fuzz scenarios; both axes derive from it.
fixture=$(tools/config.py c-image-source "$ini")

inject() {   # $1 = image, $2 = tmpfile ("" removes the gate)
    [ -f "$1" ] || return 0
    local off; off=$(part_off "$1")
    [ "${off:-0}" -gt 0 ] || return 0
    if [ -n "$2" ]; then
        MTOOLS_SKIP_CHECK=1 mcopy -o -i "$1"@@"$off" "$2" ::/VDUMP.TXT 2>/dev/null &&
            echo "  $1 <- VDUMP.TXT=$what"
    else
        MTOOLS_SKIP_CHECK=1 mdel -i "$1"@@"$off" ::/VDUMP.TXT 2>/dev/null &&
            echo "  $1 -- VDUMP.TXT removed"
    fi
}

extract() {  # $1 = image, $2 = destination dir
    [ -f "$1" ] || { echo "  (no image $1)"; return 0; }
    local off; off=$(part_off "$1")
    [ "${off:-0}" -gt 0 ] || return 0
    rm -rf "$2"; mkdir -p "$2"
    MTOOLS_SKIP_CHECK=1 mcopy -n -i "$1"@@"$off" "::/V*.RAW" "$2/" 2>/dev/null
    local n; n=$(ls "$2"/V*.RAW 2>/dev/null | wc -l)
    echo "  $1 -> $n dump(s) in $2"
}

ourimg=$(make --no-print-directory print-c-img CONFIG="$ini" 2>/dev/null)
# The oracle's flat disk is named after the MASTER, not the scenario
# (build-86box-disk.sh: `build/86box-$(basename master)`), so two inis that share
# a master share the file — which is exactly the vgafuzz / vgafuzz-trio64 pair.
# Guessing "86box-installed-$name.img" finds nothing and the extraction silently
# reports zero dumps, so derive it, and keep verify-vga.sh's newest-file fallback.
orcimg="build/86box-$(basename "${fixture%.img}").img"
[ -f "$orcimg" ] || orcimg=$(ls -t build/86box-installed-*.img 2>/dev/null | head -1)

if [ "$what" = "--extract-only" ]; then
    echo "=== $name : our axis"    ; extract "$ourimg" "$out/ours"
    echo "=== $name : 86Box oracle"; extract "$orcimg" "$out/86box"
    tools/aperture-diff.py "$out"
    exit 0
fi

tmp=""
if [ "$what" != "off" ]; then
    tmp=$(mktemp); trap 'rm -f "$tmp"' EXIT
    [ "$what" = "all" ] && printf '*\n' > "$tmp" || printf '%s\n' "$what" > "$tmp"
fi

# Build the fixture BEFORE injecting — a make that rebuilds it re-clones from the
# master and takes the gate with it (vga-frames.sh §ORDER).
[ -n "$fixture" ] && make --no-print-directory "$fixture" >/dev/null 2>&1 || true

echo "=== VDUMP.TXT"
inject "$fixture" "$tmp"
inject "$ourimg" "$tmp"
inject "$orcimg" "$tmp"

[ "$what" = "off" ] && exit 0

bash tools/verify-vga.sh "$name"

echo "=== extracting aperture dumps"
extract "$ourimg" "$out/ours"
extract "$orcimg" "$out/86box"
tools/aperture-diff.py "$out"
