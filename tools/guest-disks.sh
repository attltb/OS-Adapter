#!/usr/bin/env bash
# tools/guest-disks.sh [outdir] — the three disks for the guest, ready for a GitHub release of their own (not part of the app's):
#   osa-win9xfix.img (Windows 95/98/Me fix floppy) · osa-bochsvbe.iso (XP display driver) · osa-glidept.iso (3D pass-through drivers)
#   + what their licences ask for beside them: our source, FreeDOS' source, SHA256SUMS and the text of the release (RELEASE.md).
# Default out = build/guest-disks.  Needs what the three build.sh under tools/guestdrv/ need.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); OUT=${1:-$ROOT/build/guest-disks}; G=$ROOT/tools/guestdrv; DL=$ROOT/build/p9x/dl
rm -rf "$OUT"; mkdir -p "$OUT" "$DL"
"$G/win9x-fix/build.sh" "$OUT/osa-win9xfix.img" & a=$!
"$G/nt-bochs/build.sh" "$ROOT/build/guestdrv/nt-bochs" >/dev/null & b=$!
"$G/glide-pt/build.sh" "$ROOT/build/glide-pt" >/dev/null & c=$!
wait $a; wait $b; wait $c
cp "$ROOT/build/guestdrv/nt-bochs/bochsvbe.iso" "$OUT/osa-bochsvbe.iso"; cp "$ROOT/build/glide-pt/osaglide.iso" "$OUT/osa-glidept.iso"
# FreeDOS 1.4's own packages (program + source): KERNEL.SYS and COMMAND.COM on the floppy are byte for byte the ones in here
FD=https://www.ibiblio.org/pub/micro/pc-stuff/freedos/files/repositories/1.4/base
while read -r f sha; do
    [ -f "$DL/freedos-1.4-$f.zip" ] || curl -fsSL -o "$DL/freedos-1.4-$f.zip" "$FD/$f.zip"
    echo "$sha  $DL/freedos-1.4-$f.zip" | sha256sum -c --quiet; cp "$DL/freedos-1.4-$f.zip" "$OUT/"
done <<'S'
kernel 43ed55fec6e795bb24e658302c7fae9eec9eb8dfeaba15734317b3f8302706d6
freecom 3a7cfa03cce242031926cd67b69e1fd030d1c27127885d927629945f3137b6f0
S
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
same() { mtype -i "$OUT/osa-win9xfix.img" "::/$1" > "$t/a"; unzip -p "$OUT/freedos-1.4-$2.zip" "$3" > "$t/b"; cmp "$t/a" "$t/b"; }
same KERNEL.SYS kernel BIN/KERNL386.SYS; same COMMAND.COM freecom BIN/COMMAND.COM
tar -C "$ROOT" --sort=name --owner=0 --group=0 --mtime="@$(git -C "$ROOT" log -1 --format=%ct)" -czf "$OUT/osa-guest-disks-source.tar.gz" \
    LICENSE THIRD-PARTY.md $(git -C "$ROOT" ls-files tools/guest-disks.sh tools/guestdrv third_party/wine9x third_party/reactos-framebuf)
cp "$G/RELEASE.md" "$OUT/"
( cd "$OUT"; sha256sum osa-* freedos-* > SHA256SUMS; ls -la | cut -c24- )
