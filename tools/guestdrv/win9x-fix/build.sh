#!/usr/bin/env bash
# tools/guestdrv/win9x-fix/build.sh [out.img] — the Windows 95/98/Me fix floppy (1.44 MB, starts by itself).
# FreeDOS, CWSDPMI and PATCH9X.EXE come unmodified from patcher9x's own boot floppy; the menu text and the licences are here.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../../.." && pwd); OUT=${1:-$ROOT/build/guestdrv/osa-win9xfix.img}
VER=0.9.91; SHA=ca4fddeb6ad44f63f42f50c668b5e9e1587f9686b21d5a68c3beac1f5781ed03
W=$ROOT/build/p9x/floppy; IMA=$ROOT/build/p9x/dl/patcher9x-$VER-boot.ima
mkdir -p "$W" "$(dirname "$IMA")" "$(dirname "$OUT")"
[ -f "$IMA" ] || curl -fsSL -o "$IMA" "https://github.com/JHRobotics/patcher9x/releases/download/v$VER/patcher9x-$VER-boot.ima"
echo "$SHA  $IMA" | sha256sum -c --quiet
rm -f "$W"/*
for f in KERNEL.SYS COMMAND.COM CWSDPMI.EXE CWSDPMI.TXT PATCH9X.EXE LICENSE.TXT; do mcopy -i "$IMA" "::/$f" "$W/$f"; done
mv "$W/LICENSE.TXT" "$W/PATCH9X.LIC"
# the boot sector stays theirs (it loads FreeDOS); the files are replaced one by one
T=$OUT.tmp; cp "$IMA" "$T"
mdeltree -i "$T" ::/EXTRA
mdel -i "$T" $(mdir -b -i "$T" :: | grep -viE '/(KERNEL\.SYS|COMMAND\.COM)$')
for f in "$HERE"/files/*; do sed 's/\r$//; s/$/\r/' "$f" > "$W/$(basename "$f")"; done
sed 's/\r$//; s/$/\r/' "$ROOT/LICENSE" > "$W/COPYING.TXT"      # FreeDOS is under the GPL: its text goes along
rm -f "$W/KERNEL.SYS" "$W/COMMAND.COM"
mcopy -i "$T" "$W"/* ::/
mlabel -i "$T" ::WIN9XFIX
mv "$T" "$OUT"; echo "win9xfix: $OUT"
