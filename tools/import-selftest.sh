#!/usr/bin/env bash
# tools/import-selftest.sh — §bm-install: machines with their disks from one install folder into another
# (`osa-install import-list` · `import`), on plain folders: shared disks · names already taken · what a machine names on
# another disk · the snapshot guard's record · a copy stopped half way.  A few seconds; needs build/osa-install.
# WINE=1: the same with the Windows helper (build/win/osa-install.exe · tools/win-build.sh) under wine.
set -euo pipefail
cd "$(dirname "$0")/.."
OI=$(realpath build/osa-install); W=build/import-test${WINE:+-wine}; [ -z "${WINE:-}" ] || OI=$(realpath tools/wine-osa-install.sh); rm -rf -- "$W"; mkdir -p "$W"; W=$(realpath "$W")
S="$W/usb"; G=11111111-2222-3333-4444-555555555555; export OSA_IMPORT_PARTUUID=$G OSA_IMPORT_ROOT=$S
mkdir -p "$S"/{disks,machines,ISO}
truncate -s 64M "$S/disks/W98-C.IMG"; printf 'BOOT' | dd of="$S/disks/W98-C.IMG" conv=notrunc status=none; head -c 3000000 /dev/urandom | dd of="$S/disks/W98-C.IMG" bs=1M seek=20 conv=notrunc status=none
head -c 5000001 /dev/urandom > "$S/disks/GAMES.IMG"; head -c 700000 /dev/urandom > "$S/ISO/game.iso"; head -c 9000 /dev/urandom > "$S/ISO/logo.bmp"
# (not `stat -c %.9Y`: Ubuntu 26.04's stat rounds the nanoseconds)
mt() { python3 -c 'import os,sys; n=os.stat(sys.argv[1]).st_mtime_ns; print("%d.%09d"%(n//10**9,n%10**9))' "$1"; }
osaw() { printf 'disk_id = 0badf00d\ngen = 7\nsize = %s\nmtime = %s\nopen_by = %s\nw = 1 7 id-W98-0001 1700000000 W98\n' "$(stat -c %s "$1")" "$(mt "$1")" "${2:-}" > "$1.osaw"; }
osaw "$S/disks/W98-C.IMG"; osaw "$S/disks/GAMES.IMG" "id-X X"
mkdir -p "$S"/{GAMES/Sub,Docs,boot,disks/OLD,"System Volume Information"}; echo x > "$S/boot/a.iso"; echo x > "$S/System Volume Information/b.iso"; echo text > "$S/Docs/readme.txt"; echo loose > "$S/loose.img"
printf 'FILE "track one.bin" BINARY\r\n' > "$S/GAMES/Sub/disc.cue"; head -c 50000 /dev/urandom > "$S/GAMES/Sub/track one.bin"; echo hi > "$S/GAMES/note.txt"; head -c 4000 /dev/urandom > "$S/GAMES/a.iso"
echo fl > "$S/disks/OLD/f.ima"; echo pooliso > "$S/disks/pool.iso"
mkdir -p "$S/My Stuff"/{Photos,Old/CD/Scans}; echo jpg > "$S/My Stuff/Photos/p.jpg"; echo y > "$S/My Stuff/Old/CD/y.iso"; echo t > "$S/My Stuff/Old/CD/y.txt"; echo s > "$S/My Stuff/Old/CD/Scans/s.jpg"; echo r > "$S/My Stuff/r.txt"
mk() { mkdir -p "$S/machines/$1/SNAPSHOT"; printf '[machine]\nid = id-%s-0001\n' "$1" > "$S/machines/$1/MACHINE.INI"; printf '[system]\nram_mb = 64\n' > "$S/machines/$1/SETUP.INI"; cat > "$S/machines/$1/TOPOLOGY.INI"; echo log > "$S/machines/$1/HOSTLOG.TXT"; }
mk W98 <<E2
[hdd.0]
ide = primary_master
image = W98-C.IMG
[hdd.1]
ide = primary_slave
image = games.img
[cd.0]
ide = secondary_master
image = gpt:${G^^}:/ISO/game.iso
[fdd.a]
image = gpt:99999999-2222-3333-4444-555555555555:/x.img
last = meta:/ASSETS/a.img
E2
sed -i 's/games.img/GAMES.IMG/' "$S/machines/W98/TOPOLOGY.INI"
printf 'snapshot_dir = /mnt/x\npost_logo = gpt:%s:/ISO/logo.bmp\npost_mark = meta:/ASSETS/MARK.BMP\n' $G >> "$S/machines/W98/SETUP.INI"
head -c 100000 /dev/urandom > "$S/machines/W98/SNAPSHOT/S1.BIN"
printf '[hdd.0]\nimage = GAMES.IMG\n' | mk "Second one"
printf '[hdd.0]\nidentity_mbr = 12345678\n' | mk Phys
printf '[hdd.0]\nimage = gpt:99999999-2222-3333-4444-555555555555:/y.img\n' | mk Off
printf '[hdd.0]\nimage = NOPE.IMG\n' | mk Gone
bad=0; chk() { if eval "$2"; then echo "IMPORT: ok — $1"; else echo "IMPORT: FAIL — $1"; bad=1; fi; }
D="$W/pc"; mkdir -p "$D/machines/w98" "$D/disks"; echo keep > "$D/disks/games.img"; printf '[machine]\nid = id-W98-0001\n' > "$D/machines/w98/MACHINE.INI"
L=$("$OI" import-list --from "$S" --dir "$D")
chk "a machine on a physical disk is refused, and why"  'grep -q "^machine	Phys	.*physical disk" <<<"$L"'
chk "a hard disk on another drive / missing: refused"   'grep -q "^machine	Off	.*another disk" <<<"$L" && grep -q "^machine	Gone	.*missing" <<<"$L"'
chk "a floppy image elsewhere: told, not refused"       'grep -qP "^machine	W98	\d+		an image on another" <<<"$L"'
chk "a shared disk has one number"                      '[ "$(grep -oP "^machine\tW98.*\K\d+(?=:5000001)" <<<"$L")" = "$(grep -oP "^machine\tSecond.*\K\d+(?=:5000001)" <<<"$L")" ]'
"$OI" import --from "$S" --dir "$D" --machine W98 --machine "Second one" > "$W/log" || { cat "$W/log"; exit 1; }
M="$D/machines/W98 2"
chk "names already there are left alone (any case)"     '[ "$(cat "$D/disks/games.img")" = keep ] && [ -d "$M" ] && [ -f "$D/disks/GAMES-2.IMG" ]'
chk "same bytes"                                        'cmp -s "$S/disks/W98-C.IMG" "$D/disks/W98-C.IMG" && cmp -s "$S/disks/GAMES.IMG" "$D/disks/GAMES-2.IMG" && cmp -s "$S/ISO/game.iso" "$D/disks/ISO/game.iso"'
[ -n "${WINE:-}" ] || chk "holes stay holes"                                  '[ "$(stat -c %b "$D/disks/W98-C.IMG")" -lt 12000 ]'
chk "both machines use the one copy"                    'grep -qx "image = GAMES-2.IMG" "$M/TOPOLOGY.INI" && grep -qx "image = GAMES-2.IMG" "$D/machines/Second one/TOPOLOGY.INI" && [ "$(ls "$D"/disks/GAMES*.IMG | wc -l)" = 1 ]'
chk "the CD came along"                                 'grep -qx "image = pool:/ISO/game.iso" "$M/TOPOLOGY.INI"'
chk "the floppy drive is empty, the rest as it was"     'grep -qx "image =" "$M/TOPOLOGY.INI" && grep -q "last = meta:/ASSETS/a.img" "$M/TOPOLOGY.INI"'
chk "settings: logo copied, a folder outside dropped"   'grep -qx "post_logo = pool:/ISO/logo.bmp" "$M/SETUP.INI" && ! grep -q snapshot_dir "$M/SETUP.INI" && grep -q MARK.BMP "$M/SETUP.INI"'
chk "snapshots came along, logs did not"                'cmp -s "$S/machines/W98/SNAPSHOT/S1.BIN" "$M/SNAPSHOT/S1.BIN" && [ ! -e "$M/HOSTLOG.TXT" ]'
chk "the disk's history holds for the copy"             'grep -q "disk_id = 0badf00d" "$D/disks/W98-C.IMG.osaw" && grep -qx "mtime = $(mt "$D/disks/W98-C.IMG")" "$D/disks/W98-C.IMG.osaw"'
chk "a disk that was not closed keeps its record"       'cmp -s "$S/disks/GAMES.IMG.osaw" "$D/disks/GAMES-2.IMG.osaw"'
chk "an identity already there is not doubled"          '! grep -q id-W98-0001 "$M/MACHINE.INI" && grep -q "id-Second one-0001" "$D/machines/Second one/MACHINE.INI"'
chk "progress ends at its total"                        'tail -2 "$W/log" | head -1 | awk -F"\t" "{exit !(\$2==\$3 && \$2>0)}"'
chk "the source is untouched"                           'grep -qx "image = GAMES.IMG" "$S/machines/W98/TOPOLOGY.INI"'
# the CDs and floppies that are in no drive
ml() { grep "^media" <<<"$L" | grep -v "My Stuff" | cut -f2-3 | tr '\t\n' ': '; }
chk "media found: folders with images, loose ones, the pool's — not documents, machines' disks, ours" '[ "$(ml | tr " " "\n" | LC_ALL=C sort | xargs)" = ".:1 GAMES:4 ISO:2 disks/.:1 disks/OLD:1" ]'
chk "a folder deep in another: its path, its images"    'grep -qxP "media\tMy Stuff\t2\t4\t1\tMy Stuff/Old/CD" <<<"$L" && grep -qP "^media\tGAMES\t4\t\d+\t3\tGAMES$" <<<"$L" && grep -qP "^media\tdisks/OLD\t1\t3\t1\tOLD$" <<<"$L" && grep -qP "^media\tdisks/\.\t1\t8\t1\t\.$" <<<"$L"'
F="$W/pc3"; mkdir -p "$F/disks/OLD"; echo other > "$F/disks/OLD/f.ima"; printf '[cd.0]\nimage = gpt:%s:/GAMES/Sub/disc.cue\n' $G | mk Cue
imp() { "$OI" import --from "$S" --dir "$F" "$@"; }
imp --machine Cue > "$W/log3"
chk "a cue sheet in a drive brings its track"           '[ -f "$F/disks/GAMES/Sub/track one.bin" ] && [ ! -e "$F/disks/GAMES/a.iso" ] && grep -qx "image = pool:/GAMES/Sub/disc.cue" "$F/machines/Cue/TOPOLOGY.INI"'
imp --media GAMES --media . --media disks/. --media disks/OLD --media ISO --media "My Stuff" > "$W/log4"
chk "only the folders with images are taken"            '[ "$(cd "$F/disks" && find "My Stuff" -type f | sort | tr "\n" " ")" = "My Stuff/Old/CD/y.iso My Stuff/Old/CD/y.txt " ]'
chk "the folders come as they are"                      'diff -r "$S/GAMES" "$F/disks/GAMES" && diff -r "$S/ISO" "$F/disks/ISO" && cmp "$S/loose.img" "$F/disks/loose.img" && cmp "$S/disks/pool.iso" "$F/disks/pool.iso"'
chk "no machine's disk came as media"                   '[ ! -e "$F/disks/W98-C.IMG" ]'
chk "a folder that differs there is left alone"         '[ "$(cat "$F/disks/OLD/f.ima")" = other ] && cmp "$S/disks/OLD/f.ima" "$F/disks/OLD-2/f.ima"'
imp --media GAMES --media . > "$W/log5"
chk "media already there are not copied again"          '[ ! -e "$F/disks/GAMES-2" ] && [ ! -e "$F/disks/loose-2.img" ] && grep -q "^done" "$W/log5"'
# stopped half way: the first machine whole, nothing of the second
head -c 400000000 /dev/zero | tr '\0' x > "$S/disks/BIG.IMG"; printf '[hdd.0]\nimage = BIG.IMG\n' | mk Zbig
E="$W/pc2"; mkdir -p "$E"; "$OI" import --from "$S" --dir "$E" --machine "Second one" --machine Zbig > "$W/log2" & q=$!
for _ in $(seq 400); do [ -e "$E/disks/.BIG.IMG.making" ] && break; sleep .005; done; kill $q; wait $q && r=0 || r=$?
[ -n "${WINE:-}" ] || chk "stopped: the whole machine stays, the half one does not" '[ $r = 1 ] && grep -q "^error	cancelled" "$W/log2" &&  [ "$(ls -A "$E/disks" | tr "\n" " ")" = "GAMES.IMG GAMES.IMG.osaw " ] && [ "$(ls -A "$E/machines")" = "Second one" ]'
# §machine-pkg: the same through one file — a package made of it, brought into an install like the one above
G1="$W/pkg"; mkdir -p "$G1/disks" "$G1/machines/w98" "$G1/t2/disks"; echo keep > "$G1/disks/games.img"; printf '[machine]\nid = id-W98-0001\n' > "$G1/machines/w98/MACHINE.INI"; K="$W/two.osapkg"
echo "KVM_HOST_DISKS=/dev/sda" > "$S/machines/W98/OSAENV"; echo old > "$S/GAMES/old.osapkg"
"$OI" pkg-export --from "$S" --file "$K" --machine W98 --machine "Second one" --media GAMES --media . --media disks/. --media disks/OLD > "$W/log8" || cat "$W/log8"
rm "$S/GAMES/old.osapkg"
chk "package: made, holes left out, nothing half-made beside it" 'tail -1 "$W/log8" | grep -qx done && [ "$(stat -c %s "$K")" -lt 12000000 ] && [ "$(ls "$W" | grep -c osapkg)" = 1 ]'
PL=$("$OI" pkg-list --file "$K" --dir "$G1")
chk "package: says what is in it"                       '[ "$(grep -c "^machine" <<<"$PL")" = 2 ] && grep -qP "^media\tdisks/GAMES\t4\t\d+\t3\tGAMES$" <<<"$PL" && grep -qP "^media\tdisks/\.\t2\t" <<<"$PL" && [ "$(grep -oP "^machine\tW98.*,\K\d+(?=:)" <<<"$PL")" = "$(grep -oP "^machine\tSecond.*\t\K\d+(?=:)" <<<"$PL")" ]'
pin() { local d=$1; shift; "$OI" pkg-import --file "${KF:-$K}" --dir "$d" "$@"; }
pin "$G1" --machine W98 --machine "Second one" > "$W/log9" || cat "$W/log9"
same_tree() { diff <(cd "$1" && find . -type f ! -name '*.osaw' ! -name MACHINE.INI -exec md5sum {} + | sort -k2) <(cd "$2" && find . -type f ! -name '*.osaw' ! -name MACHINE.INI -exec md5sum {} + | sort -k2) >&2; }
rm -rf "$G1/t2"; chk "package: what comes out is what a USB copy gives (OSAENV aside)" 'rm -f "$M/OSAENV" && same_tree "$D" "$G1" && [ -z "$(find "$G1" -name OSAENV)" ] && [ ! -e "$G1/.osapkg-import" ]'
chk "package: the disk's history holds for the copy"    'grep -q "gen = 7" "$G1/disks/W98-C.IMG.osaw" && grep -qx "mtime = $(mt "$G1/disks/W98-C.IMG")" "$G1/disks/W98-C.IMG.osaw" && cmp -s "$S/disks/GAMES.IMG.osaw" "$G1/disks/GAMES-2.IMG.osaw"'
chk "package: an identity already there is not doubled" '! grep -q id-W98-0001 "$G1/machines/W98 2/MACHINE.INI"'
[ -n "${WINE:-}" ] || chk "package: holes stay holes"                  '[ "$(stat -c %b "$G1/disks/W98-C.IMG")" -lt 12000 ]'
chk "package: progress ends at its total"               'tail -2 "$W/log9" | head -1 | awk -F"\t" "{exit !(\$2==\$3 && \$2>0)}"'
G2="$W/pkg2"; mkdir -p "$G2"; pin "$G2" --machine "Second one" --media disks/GAMES > "$W/log9"; pin "$G2" --media disks/GAMES > "$W/log9"
chk "package: only what was chosen; a medium there is not doubled" '[ "$(ls "$G2/disks" | tr "\n" " ")" = "GAMES GAMES.IMG GAMES.IMG.osaw " ] && [ "$(ls "$G2/machines")" = "Second one" ] && diff -r "$S/GAMES" "$G2/disks/GAMES"'
mkdir -p "$S/CCD"; echo ccd > "$S/CCD/j.ccd"; head -c 300000 /dev/urandom > "$S/CCD/j.img"; head -c 9000 /dev/urandom > "$S/CCD/j.sub"; echo no > "$S/CCD/k.img"
printf '[cd.0]\nimage = gpt:%s:/CCD/j.ccd\n[cd.1]\nimage = gpt:%s:/GAMES/Sub/disc.cue\n' $G $G | mk Parts; mkdir -p "$W/pkgp"
"$OI" pkg-export --from "$S" --file "$W/parts.osapkg" --machine Parts > "$W/log9"; KF="$W/parts.osapkg" pin "$W/pkgp" --machine Parts > "$W/log9" || cat "$W/log9"
chk "package: a CD image in several files comes whole"  '[ "$(ls "$W/pkgp/disks/CCD" | tr "\n" " ")" = "j.ccd j.img j.sub " ] && cmp "$S/CCD/j.img" "$W/pkgp/disks/CCD/j.img" && cmp "$S/GAMES/Sub/track one.bin" "$W/pkgp/disks/GAMES/Sub/track one.bin"'
chk "package: its parts count in the machine's size"    '[ "$("$OI" pkg-list --file "$W/parts.osapkg" --dir "$W/pkgp" | awk -F"\t" "/^machine/{print \$3}")" -gt 350000 ] && [ "$("$OI" import-list --from "$S" --dir "$W/pkgp" | awk -F"\t" "/^machine\tParts/{print \$3}")" -gt 350000 ]'
rm -rf "$S/CCD" "$S/machines/Parts" "$W/pkgp"
no() { local w=$1; shift; "$@" > "$W/log10" 2>&1 && return 1; grep -q "^error	.*$w" "$W/log10"; }
nothing() { [ -z "$(find "$1" -type f -o -type d ! -path "$1" ! -path "$1/disks" ! -path "$1/machines")" ]; }
G3="$W/pkg3"; mkdir -p "$G3"; head -c -5000 "$K" > "$W/cut.osapkg"; echo x > "$W/not.osapkg"
python3 - "$K" "$W/bad.osapkg" <<'P'
import sys; b = bytearray(open(sys.argv[1], 'rb').read()); b[len(b) // 2] ^= 1; open(sys.argv[2], 'wb').write(b)
P
chk "package: cut short, damaged, something else: refused, nothing left" 'no "not whole" "$OI" pkg-list --file "$W/cut.osapkg" --dir "$G3" && no "not an OS" "$OI" pkg-list --file "$W/not.osapkg" --dir "$G3" && KF="$W/bad.osapkg" no damaged pin "$G3" --machine W98 --machine "Second one" --media disks/GAMES && nothing "$G3"'
chk "package: a machine that cannot go"                 'no "physical disk" "$OI" pkg-export --from "$S" --file "$W/x.osapkg" --machine Phys && [ ! -e "$W/x.osapkg" ]'
[ -n "${WINE:-}" ] || chk "package: a disk in use by a machine: refused"  'flock -x "$S/disks/GAMES.IMG" -c "sleep 2" & sleep .3; no "in use" "$OI" pkg-export --from "$S" --file "$W/x.osapkg" --machine "Second one"; r=$?; wait; [ $r = 0 ] && [ -z "$(ls "$W" | grep "^x")" ]'
# someone else's package: hand-made — paths out of the folder, references to this computer's files
cat > "$W/evil.py" <<'P'
import struct, sys, zlib
out, kind, victim = sys.argv[1:4]
files = [('f', '0', 'machines/E/TOPOLOGY.INI', b'[hdd.0]\nimage = %s\n[cd.0]\nimage = %s\n' % ((b'E.IMG' if kind != 'hdd' else victim.encode()), (victim.encode() if kind == 'cd' else b''))),
         ('f', '0', 'machines/E/OSAENV', b'A=1\n'), ('d', '0', 'disks/E.IMG', b'disk')]
if kind == 'path': files.append(('m', '0', 'disks/../../' + 'esc', b'esc'))
if kind == 'drive': files.append(('m', '0', 'disks/C:x', b'esc'))
b = b'OSAPKG1\n'; ix = 'machine\t%s\t10\t\n' % ('E' if kind != 'name' else 'E$x')
for k, w, n, d in files:
    h = struct.pack('<QI', 0, len(d)); at = len(b); b += h + struct.pack('<I', zlib.crc32(h + d)) + d
    ix += f'file\t{k}\t0\t{w}\t{len(d)}\t1700000000\t{at}\t{len(b) - at}\t{n}\n'
ix = ix.encode(); b += ix + struct.pack('<QII', len(b), len(ix), zlib.crc32(ix)) + b'OSAPKGE\n'
open(out, 'wb').write(b)
P
echo secret > "$W/victim.img"; ev() { python3 "$W/evil.py" "$W/evil.osapkg" "$1" "${2:-}"; rm -rf "$W/ev"; mkdir "$W/ev"; KF="$W/evil.osapkg" pin "$W/ev" --machine E > "$W/log11" 2>&1; }
chk "package: a hand-made one works, without its OSAENV" 'ev ok && [ "$(cat "$W/ev/disks/E.IMG")" = disk ] && [ ! -e "$W/ev/machines/E/OSAENV" ]'
chk "package: names that lead out are refused"          '! ev path && ! ev drive && ! ev name && [ -z "$(find "$W" -name esc)" ] && [ ! -d "$W/ev/disks" ]'
evil_refs() { local v; for v in "$W/victim.img" "../../victim.img" "pool:/../../../victim.img" "gpt:$G:/disks/W98-C.IMG" "meta:/../../../../victim.img"; do ev hdd "$v" && return 1; [ ! -d "$W/ev/machines/E" ] || return 1
  if ev cd "$v"; then grep -A1 "^.cd.0" "$W/ev/machines/E/TOPOLOGY.INI" | grep -qx "image =" || return 1; fi; done; [ "$(cat "$W/victim.img")" = secret ] && [ -f "$S/disks/W98-C.IMG" ]; }
chk "package: a reference to this computer's files names nothing, moves nothing" evil_refs
mkdir -p "$G3/.osapkg-import/disks"; echo half > "$G3/.osapkg-import/disks/x"; "$OI" pkg-clean --dir "$G3" > /dev/null
chk "package: what a power cut left is cleared"         '[ ! -e "$G3/.osapkg-import" ]'
[ -n "${KEEP:-}" ] || rm -rf "$W"/pkg "$W"/pkg2 "$W"/pkg3 "$W"/ev "$W"/*.osapkg "$W/victim.img" "$W/evil.py" "$S/machines/W98/OSAENV"
# §menu-drift: a machine folder put in by hand is in the boot menu after an install over it, a removed one is not
Q="$W/drift"; mkdir -p "$W/pay/grub" "$Q/machines"/{A,"B two",Hid}; echo k > "$W/pay/bzImage"; printf '[manager]\nboot_menu = hidden\n' > "$Q/machines/Hid/MACHINE.INI"
cr() { "$OI" create --payload "$W/pay" --dest "$Q" --bare-metal --vol-uuid 1234-ABCD --vol-rel /x > /dev/null; grep '^menuentry' "$Q/boot/grub/machines.cfg" | cut -d'"' -f2 | xargs -d '\n' | sed 's/OS Adapter Manager/M/'; }
m1=$(cr); cp "$Q/boot/grub/machines.cfg" "$W/m1"; printf '# after the Manager\n' >> "$Q/boot/grub/machines.cfg"; mkdir "$Q/machines/c01"; rmdir "$Q/machines/A"; m2=$(cr)
chk "the boot menu: what is there, by hand too"         '[ "$m1" = "A B two M" ] && [ "$m2" = "B two c01 M" ] && grep -q "osa.machine=c01" "$Q/boot/grub/machines.cfg" && [ "$(tail -1 "$Q/boot/grub/machines.cfg")" = "# after the Manager" ]'
# §mach-order: the user's order (manager/MACHINES.LST) first, the rest by name
mkdir -p "$Q/manager" "$Q/machines"/{A,Z}; printf 'c01\r\nGone\nZ\n' > "$Q/manager/MACHINES.LST"; m3=$(cr); rm "$Q/manager/MACHINES.LST"; m4=$(cr)
chk "the boot menu: in the user's order, else by name"  '[ "$m3" = "c01 Z A B two M" ] && [ "$m4" = "A B two c01 Z M" ]'
# §ins-move: the whole folder to another disk of the same computer
V="$W/old"; O="$V/OS Adapter"; N="$W/new"; mkdir -p "$O"/{disks/SUB,machines,manager/hosts,boot/grub,"my isos"} "$V"/{ISO,IMG}; export OSA_IMPORT_ROOT=$V; S="$O"
printf '[install]\nid = 1\n' > "$O/OSADAPTER.INI"; echo m > "$O/boot/grub/machines.cfg"; echo k > "$O/boot/bzImage"; echo tz > "$O/manager/hosts/a.ini"; echo own > "$O/my isos/x.iso"
truncate -s 64M "$O/disks/W98-C.IMG"; head -c 3000000 /dev/urandom | dd of="$O/disks/W98-C.IMG" bs=1M seek=20 conv=notrunc status=none; osaw "$O/disks/W98-C.IMG"
echo data > "$O/disks/SUB/d.img"; echo spare > "$O/disks/spare.img"; echo iso > "$V/ISO/game.iso"; printf 'FILE "t.bin" BINARY\n' > "$V/ISO/d.cue"; echo trk > "$V/ISO/t.bin"; echo far > "$V/IMG/far.img"; echo spare2 > "$V/IMG/spare.img"
mk W98 <<E2
[hdd.0]
image = W98-C.IMG
[hdd.1]
identity_mbr = 12345678
[hdd.2]
image = gpt:$G:/IMG/far.img
[hdd.3]
image = gpt:$G:/OS Adapter/disks/SUB/d.img
[cd.0]
image = gpt:$G:/ISO/d.cue
last = gpt:$G:/ISO/game.iso
[cd.1]
image = gpt:99999999-2222-3333-4444-555555555555:/x.iso
last = gpt:$G:/ISO/gone.iso
[fdd.a]
image = gpt:$G:/OS Adapter/machines/W98/a.ima
last = pool:/SUB/d.img
[fdd.b]
image = gpt:$G:/IMG/spare.img
E2
echo fl > "$O/machines/W98/a.ima"; head -c 100000 /dev/urandom > "$O/machines/W98/SNAPSHOT/S1.BIN"
printf 'snapshot_dir = /mnt/v/OS Adapter/shots\ncapture_dir = /home/u/shots\n' >> "$O/machines/W98/SETUP.INI"; mkdir "$O/shots"; echo sh > "$O/shots/s"
[ -z "${WINE:-}" ] || sed -i "s|= /mnt/v/OS Adapter|= Z:$O|" "$O/machines/W98/SETUP.INI"
mv_() { "$OI" move-files --from "$O" --dir "$N" --old-path "/mnt/v/OS Adapter" "$@"; }
before=$(cd "$V" && find . -type f -exec md5sum {} + | sort)
mv_ --new-path "/mnt/n/OS Adapter" > "$W/log6" || cat "$W/log6"
T="$N/machines/W98/TOPOLOGY.INI"
chk "move: every file of the folder is there"           '[ "$(cd "$O" && find . -type f ! -path "./boot/bzImage" ! -name OSADAPTER.INI | sort)" = "$(cd "$N" && find . -type f ! -path "./disks/ISO/*" ! -path "./disks/IMG/*" ! -name far.img | sort)" ]'
chk "move: disks, snapshots, the user's own files same" 'cmp "$O/disks/W98-C.IMG" "$N/disks/W98-C.IMG" && cmp "$O/machines/W98/SNAPSHOT/S1.BIN" "$N/machines/W98/SNAPSHOT/S1.BIN" && cmp "$O/my isos/x.iso" "$N/my isos/x.iso" && cmp "$O/machines/W98/MACHINE.INI" "$N/machines/W98/MACHINE.INI"'
chk "move: the disk's history holds (snapshots load)"   'grep -qx "mtime = $(mt "$N/disks/W98-C.IMG")" "$N/disks/W98-C.IMG.osaw" && grep -q "gen = 7" "$N/disks/W98-C.IMG.osaw"'
chk "move: the CD in the drive came, with its track"    'grep -qx "image = pool:/ISO/d.cue" "$T" && cmp "$V/ISO/t.bin" "$N/disks/ISO/t.bin"'
chk "move: the last disc, a disk outside the folder"    'grep -qx "last = pool:/ISO/game.iso" "$T" && cmp "$V/ISO/game.iso" "$N/disks/ISO/game.iso" && h=$(grep -A1 "^.hdd.2" "$T" | sed -n "s/^image = \(pool:\/\)\?//p") && cmp "$V/IMG/far.img" "$N/disks/$h"'
chk "move: a path into the folder itself"               'grep -A1 "^.hdd.3" "$T" | grep -q "d.img" && ! grep -qi "OS Adapter" "$T" && grep -qx "image = meta:/a.ima" "$T" && grep -qx "last = pool:/SUB/d.img" "$T"'
chk "move: names do not collide"                        '[ "$(cat "$N/disks/spare.img")" = spare ] && f=$(grep -A1 "^.fdd.b" "$T" | sed -n "s/^image = pool:.//p") && cmp "$V/IMG/spare.img" "$N/disks/$f"'
chk "move: other disks' and gone references stay"       'grep -qx "image = gpt:99999999-2222-3333-4444-555555555555:/x.iso" "$T" && grep -qx "last = gpt:$G:/ISO/gone.iso" "$T" && grep -qx "identity_mbr = 12345678" "$T"'
chk "move: folders by path: ours new, others as they were" 'grep -qx "snapshot_dir = ${WINE:+Z:}/mnt/n/OS Adapter/shots" "$N/machines/W98/SETUP.INI" && grep -qx "capture_dir = /home/u/shots" "$N/machines/W98/SETUP.INI"'
chk "move: the old place is untouched"                  '[ "$before" = "$(cd "$V" && find . -type f -exec md5sum {} + | sort)" ]'
chk "move: progress ends at its total"                  'tail -2 "$W/log6" | head -1 | awk -F"\t" "{exit !(\$2==\$3 && \$2>0)}"'
ln -s /etc/hosts "$O/link"; N="$W/new2"; mv_ > "$W/log7" && r=0 || r=$?
[ -n "${WINE:-}" ] || chk "move: what cannot go stops it, by name"            '[ $r = 1 ] && grep -q "^error.*link" "$W/log7"'
[ -n "${KEEP:-}" ] || rm -rf -- "$W/usb" "$W/pc" "$W/drift" "$W/pay" "$W/m1" "$W/pc2" "$W/pc3" "$W/old" "$W/new" "$W/new2"
[ -z "${WINE:-}" ] || WINEPREFIX=$(realpath build/wine-test) /usr/lib/x86_64-linux-gnu/wine/wineserver -k || true
[ $bad = 0 ] && echo "IMPORT: OK"; exit $bad
