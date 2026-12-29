#!/usr/bin/env bash
# win31-cirrus-mode.sh — derive a Win3.1/Cirrus master at a chosen colour depth
# and resolution, without a hand-driven Windows session.
#
#   tools/win31-cirrus-mode.sh <master.img> <depth> <WxH> <out.img>
#   (masters are .osad now — expand one first; the result is a plain image)
#   tools/osad.py copy-out experiments/masters/installed/WIN31KR-cirrus-installed.osad build/w31.img
#   tools/win31-cirrus-mode.sh build/w31.img 24 800x600 build/w31-16m.img
#
# WHY THIS IS FAITHFUL, not a shortcut.  The CL-GD5436/46 v1.14 driver is a
# MULTIMODE driver: Windows Setup does not bake a mode in, the WinMode applet
# picks depth and resolution at run time and writes the choice to SYSTEM.INI.
# Diffed across the three frozen masters (256 / 64K / 16M), the ENTIRE
# difference is two lines:
#
#     [CL_WinAccel]
#     colordepth=8|16|24
#     resolution=640x480|800x600|1024x768
#
# `svgamode`, `videomode` and `[Svga256.drv] Resolution` are identical in all
# three — they are not the selector.  So writing those two keys is what WinMode
# does, and it turns a manual reinstall into a scripted one.
#
# WHY IT WAS NEEDED.  The three masters of the time were frozen one depth at one resolution
# each (256@640x480, 64K@800x600, 16M@1024x768), so the DEPTH axis was covered
# and the RESOLUTION axis was never exercised at all.  16M turned out to render
# only at 1024x768; 800x600 and 640x480 are broken and nothing recorded them.
set -eu
cd "$(dirname "$0")/.."

master=${1:?usage: win31-cirrus-mode.sh <master.img> <depth> <WxH> <out.img>}
depth=${2:?}
res=${3:?}
out=${4:?}

[ -f "$master" ] || { echo "no master: $master" >&2; exit 1; }
case "$depth" in 8|16|24) ;; *) echo "depth must be 8/16/24" >&2; exit 1 ;; esac
case "$res" in *x*) ;; *) echo "resolution must look like 800x600" >&2; exit 1 ;; esac

# Find the guest C: volume by ASKING each partition whether it is one, instead
# of by a rule about which is biggest or last.  The rule the other tools use
# ("largest start") once picked the old GPT layout's trailing reserved partition
# and mcopy answered "non DOS media" (masters are C: images since 2026-11-13, but
# a C: may carry several partitions).  A probe cannot be wrong about a layout it
# has not seen.
part_off() {
    local img=$1 off
    while read -r off; do
        [ "${off:-0}" -gt 0 ] || continue
        if MTOOLS_SKIP_CHECK=1 mdir -i "$img"@@$((off * 512)) ::/WINDOWS >/dev/null 2>&1; then
            echo $((off * 512)); return 0
        fi
    done < <(sfdisk -d "$img" 2>/dev/null |
             awk '/start=/{ s=$4; gsub(",","",s); print s+0 }' | sort -rn)
    return 1
}

echo "[mode] copying $(basename "$master") -> $(basename "$out")"
cp --reflink=auto "$master" "$out"

off=$(part_off "$out")
[ "${off:-0}" -gt 0 ] || { echo "could not find the guest partition" >&2; exit 1; }

tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
MTOOLS_SKIP_CHECK=1 mcopy -n -i "$out"@@"$off" ::/WINDOWS/SYSTEM.INI "$tmp/SYSTEM.INI"

# Rewrite only inside [CL_WinAccel].  A blind global substitution would also hit
# any other section that happens to carry the same key name, and SYSTEM.INI has
# several sections with overlapping vocabulary.
awk -v d="$depth" -v r="$res" '
    # SYSTEM.INI is CRLF.  Without this the section name compares as
    # "[cl_winaccel]\r", never matches, and the file comes back unchanged —
    # which looks exactly like "the keys are not there".
    { sub(/\r$/, "") }
    /^\[/ { sect = tolower($0) }
    sect == "[cl_winaccel]" && /^colordepth=/ { print "colordepth=" d; next }
    sect == "[cl_winaccel]" && /^resolution=/ { print "resolution=" r;  next }
    { print }
' "$tmp/SYSTEM.INI" > "$tmp/SYSTEM.NEW"

grep -q "^colordepth=$depth" "$tmp/SYSTEM.NEW" && grep -q "^resolution=$res" "$tmp/SYSTEM.NEW" || {
    echo "[mode] SYSTEM.INI did not take the new keys — is this a Cirrus master?" >&2
    exit 1
}
# DOS text files are CRLF and awk just wrote LF.  Windows 3.1's INI parser
# tolerates it, but keeping the file byte-shaped like the one it replaced means
# a later diff of two masters shows the mode change and nothing else.
sed -i 's/\r*$/\r/' "$tmp/SYSTEM.NEW"
MTOOLS_SKIP_CHECK=1 mcopy -o -i "$out"@@"$off" "$tmp/SYSTEM.NEW" ::/WINDOWS/SYSTEM.INI

echo "[mode] $out  <-  colordepth=$depth resolution=$res"
