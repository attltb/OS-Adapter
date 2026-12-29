#!/usr/bin/env bash
# tools/win-place-selftest.sh — the Windows helper's ① under wine (DESIGN-INSTALL-LAYOUT.md §own-grub · §ins-change · §ins-move):
# what is put on the ESP (OSA_WIN_ESP_TEST: two folders stand in for the computer's ESPs) · one install per computer · an install
# of before 2026-12-18 · change · move · uninstall · what Linux's own installer makes of it.  Not here: bcdedit · real ESPs ·
# Secure Boot · BitLocker (tools/win10-vm.sh).  About half a minute; needs tools/win-build.sh, build/osa-install, wine.
# On Windows itself (Git Bash, NOT as administrator): the same on two real volumes — the repository's and the temp folder's —
# without wine and build/osa-install.  ESPs = folders there too, %ProgramData% = a folder: the computer's own are not touched.
set -euo pipefail
cd "$(dirname "$0")/.."
NATIVE=; case "$(uname -s)" in MINGW*|MSYS*) NATIVE=1 ;; esac
W=build/win-place-test; rm -rf -- "$W"; mkdir -p "$W"; W=$(realpath "$W"); EXE=$(realpath build/win/osa-install.exe)
if [ -n "$NATIVE" ]; then
    net session >/dev/null 2>&1 && { echo "WPLACE: not as administrator"; exit 1; }
    V2=$(mktemp -d); trap 'rm -rf -- "$V2"' EXIT; mkdir -p "$W/d" "$W/pd"
    [ "$(stat -c %d "$V2")" != "$(stat -c %d "$W")" ] || { echo "WPLACE: the temp folder is on the repository's volume"; exit 1; }
else
    LX=$(realpath build/osa-install)
    export WINEPREFIX="$W/prefix" WINEDEBUG=-all DISPLAY=
    quiet() { wine reg add 'HKCU\Software\Wine\WineDbg' /v ShowCrashDialog /t REG_DWORD /d 0 /f >/dev/null 2>&1; }; quiet      # a crash is a line in the log, not a window
    trap '/usr/lib/x86_64-linux-gnu/wine/wineserver -k 2>/dev/null || true' EXIT
fi
bad=0; chk() { if eval "$2"; then echo "WPLACE: ok — $1"; else echo "WPLACE: FAIL — $1"; bad=1; fi; }
A="$W/espA/EFI/OSAdapter"; B="$W/espB/EFI/OSAdapter"; mkdir -p "$W"/{espA/EFI/Microsoft,espB/EFI/ubuntu,d,e,pay/EFI,pay2}; echo stays > "$W/espB/EFI/ubuntu/grub.cfg"
if [ -z "$NATIVE" ]; then
# (P: · Q: — wine itself gives D: and on to the USB sticks that are plugged in)
ln -s "$W/d" "$WINEPREFIX/dosdevices/p:"; ln -s "$W/e" "$WINEPREFIX/dosdevices/q:"
for v in p q; do wine reg add 'HKLM\Software\Wine\Drives' /v $v: /d hd /f >/dev/null 2>&1; done; /usr/lib/x86_64-linux-gnu/wine/wineserver -w
echo AAAA0001 > "$W/d/.windows-serial"; echo BBBB0002 > "$W/e/.windows-serial"
export OSA_WIN_ESP_TEST="Z:$W/espA;Z:$W/espB"
oi() { wine "$EXE" "$@" 2>&1 | tr -d '\r' | { grep -v '^WARNING: radv' || :; }; }
win() { echo "Z:$1"; }; DV='P:'; EV='Q:'; DU=AAAA-0001; EU=BBBB-0002; DR=; ER=; V2="$W/e"
hold() { printf 'more > "P:\\OS Adapter\\disks\\held.txt"\r\n' > "$W/hold.bat"; sleep 5 | wine cmd /c "Z:$W/hold.bat" >/dev/null 2>&1; }
INI="$WINEPREFIX/drive_c/ProgramData/OS Adapter/install.ini"
else
win() { cygpath -w "$1"; }
export ProgramData="$(win "$W/pd")" OSA_WIN_ESP_TEST="$(win "$W/espA");$(win "$W/espB")"; INI="$W/pd/OS Adapter/install.ini"
oi() { "$EXE" "$@" 2>&1 | tr -d '\r'; }
DV=$(win "$W/d"); EV=$(win "$V2"); unix_rel() { cygpath -m "$1" | cut -c3-; }; DR=$(unix_rel "$W/d"); ER=$(unix_rel "$V2")
vu() { oi volumes | awk -v d="${1%%:*}:" '$1 == d { print $3 }'; }; DU=$(vu "$DV"); EU=$(vu "$EV")
hold() { sleep 5 > "$D/disks/held.txt"; }
fi
mk() { head -c 900000 /dev/urandom > "$1/bzImage"; head -c 700000 /dev/urandom > "$1/initramfs.gz"; head -c 300000 /dev/urandom > "$1/GRUBX64.EFI"; echo "$2" > "$1/VERSION"; }
mk "$W/pay" 1.0; mk "$W/pay2" 2.0
D="$W/d/OS Adapter"; E="$V2/한글 폴더/OS Adapter"; DW="$DV\\OS Adapter"; EW="$EV\\한글 폴더\\OS Adapter"; P=$(win "$W/pay"); P2=$(win "$W/pay2")
ini() { cat "$INI" 2>/dev/null | tr -d '\r'; }
espsum() { (cd "$W" && find espA espB -type f -exec md5sum {} + | sort); }
chk "nothing installed"                          '[ "$(oi there)" = none ]'
chk "--check: nothing is written"                'oi install --check --dest "$DW" > "$W/l0" && [ ! -s "$W/l0" ] && [ ! -e "$D" ] && [ ! -e "$A" ]'
oi install --payload "$P" --dest "$DW" > "$W/l1" || cat "$W/l1"
mkdir -p "$D/machines/W98"; printf '[machine]\nid = id-1\n' > "$D/machines/W98/MACHINE.INI"; head -c 300000 /dev/urandom > "$D/disks/c.img"; printf '[hdd.0]\nimage = c.img\n' > "$D/machines/W98/TOPOLOGY.INI"
id=$(tr -d '\r' < "$D/OSADAPTER.INI" | sed -n 's/^id = //p')
chk "our GRUB on Windows' ESP, the other one not" 'cmp "$W/pay/GRUBX64.EFI" "$A/grubx64.efi" && [ ! -e "$B" ] && [ "$(stat -c %s "$A/next.env")" = 1024 ]'
chk "grub.cfg finds the folder"                  'grep -qi "$DU" "$A/grub.cfg" && grep -qF "osa_dir=\"$DR/OS Adapter\"" "$A/grub.cfg" && grep -qx "# install $id" "$A/grub.cfg" && { [ -n "$NATIVE" ] || grub-script-check "$A/grub.cfg"; }'
chk "the folder has this computer's time zone"    'tr -d "\r" < "$D/manager/settings.ini" | grep -qE "^timezone = <[+-][0-9]{2,4}>-?[0-9]"'
chk "the folder and Windows know the place"      'grep -qx "volume = 7E57-0001" "$D/manager/BOOTESP.INI" && ini | grep -qxF "dest = $DW"'
chk "there: where it is"                         'oi there | grep -F "here	$DW	1.0	" | grep -qE "	1[.]0	[0-9]{6}"'
S0=$(espsum)
chk "a second install is refused, and why"       'oi install --check --dest "$EW" > "$W/l3"; grep -q "^refuse	place	" "$W/l3" && grep -qF "installed on this computer already, on $DW" "$W/l3" && ! oi install --payload "$P" --dest "$EW" >/dev/null && [ ! -e "$E" ] && [ "$S0" = "$(espsum)" ]'
oi install --payload "$P2" --dest "$DW" > "$W/l4" || cat "$W/l4"
chk "change: the new version, the machine stays"  'cmp "$W/pay2/bzImage" "$D/boot/bzImage" && cmp "$W/pay2/GRUBX64.EFI" "$A/grubx64.efi" && [ -f "$D/machines/W98/MACHINE.INI" ] && grep -q "osa_start \"W98\"" "$A/menu.cfg"'
cp -r "$W/espA" "$W/espL"; if [ -z "$NATIVE" ]; then OSA_BOOTPLACE_TEST="$W/espL" "$LX" boot-place-sync --dir "$D" > "$W/l2" 2>&1 || cat "$W/l2"
chk "the appliance takes the place for its own"  'cmp "$A/grub.cfg" "$W/espL/EFI/OSAdapter/grub.cfg" && grep -q "osa_start \"W98\"" "$W/espL/EFI/OSAdapter/menu.cfg"'; fi
oi install --payload "$P" --dest "$DW" > "$W/l5" || cat "$W/l5"
chk "an older installer leaves a newer program"  'grep -q "newer OS Adapter 2.0 already" "$W/l5" && grep -q "^.osa-install. done" "$W/l5" && cmp "$W/pay2/bzImage" "$D/boot/bzImage" && cmp "$W/pay2/GRUBX64.EFI" "$A/grubx64.efi"'
# move
chk "move: the same volume is refused"           'oi move --check --from "$DW" --dest "$DV\\Other" > "$W/l6"; grep -q "^refuse	same" "$W/l6" && [ ! -e "$W/d/Other" ]'
hold & h=$!
for _ in $(seq 100); do [ -e "$D/disks/held.txt" ] && break; sleep .05; done; sleep .2
chk "move: a folder in use is refused"           'oi move --check --from "$DW" --dest "$EW" > "$W/l7"; grep -q "^refuse	inuse	." "$W/l7"'
wait $h || true; rm -f "$D/disks/held.txt"
S0=$(espsum); : > "$W/cancel"
chk "move: cancelled, all as before"             '! oi move --payload "$P2" --from "$DW" --dest "$EW" --cancel-file "$(win "$W/cancel")" > "$W/l8"; grep -q cancelled "$W/l8" && [ ! -e "$E" ] && [ "$S0" = "$(espsum)" ] && oi there | grep -qF "here	$DW"'
chk "move: --check says yes and writes nothing"  'oi move --check --from "$DW" --dest "$EW" > "$W/l9" && [ ! -s "$W/l9" ] && [ ! -e "$E" ]'
oi move --payload "$P2" --from "$DW" --dest "$EW" > "$W/l10" || cat "$W/l10"
chk "move: the folder is there, the old one kept" 'cmp "$D/disks/c.img" "$E/disks/c.img" && cmp "$W/pay2/bzImage" "$E/boot/bzImage" && [ -f "$E/OSADAPTER.INI" ] && [ ! -e "$D/OSADAPTER.INI" ] && [ -f "$D/OSADAPTER.OLD" ] && [ ! -e "$E/.moving" ]'
chk "move: the boot menu and Windows follow"     'grep -qi "$EU" "$A/grub.cfg" && grep -qF "osa_dir=\"$ER/한글 폴더/OS Adapter\"" "$A/grub.cfg" && ini | grep -qxF "dest = $EW" && oi there | grep -qF "here	$EW"'
chk "move-forget: only a folder moved away from" '! oi move-forget --dest "$EW" >/dev/null && [ -f "$E/OSADAPTER.INI" ] && oi move-forget --dest "$DW" >/dev/null && [ ! -e "$D" ]'
# uninstall
oi uninstall > "$W/l11" || cat "$W/l11"
chk "uninstall: out of the boot menu, the folder stays" '[ ! -e "$A" ] && [ -f "$E/machines/W98/MACHINE.INI" ] && [ ! -e "$E/manager/BOOTESP.INI" ] && [ -z "$(ini)" ]'
if [ -z "$NATIVE" ]; then mv "$E" "$W/e/OS Adapter"          # (looked for at a volume's top: not on real ones)
chk "there: a folder in no boot menu"             'oi there | grep -qF "left	Q:\OS Adapter"'; mv "$W/e/OS Adapter" "$E"; fi
# §rm-any: made by another system — this Windows has no record of it · or has another one's (③)
oi install --payload "$P2" --dest "$EW" >/dev/null; rm -f "$INI"
chk "uninstall --dest: another system's install"  'oi uninstall --dest "$EW" > "$W/l15"; grep -q "out of the boot menu" "$W/l15" && [ ! -e "$A" ] && [ -f "$E/machines/W98/MACHINE.INI" ] && [ ! -e "$E/manager/BOOTESP.INI" ] && ! oi uninstall --dest "$DV\\nothing" >/dev/null'
oi install --payload "$P2" --dest "$EW" >/dev/null; oi bundle --dest "$EW" >/dev/null; oi uninstall --dest "$EW" >/dev/null
chk "uninstall --dest: ③'s record is left"       '[ ! -e "$A" ] && ini | grep -q bundle'
# an install of before 2026-12-18 at the place: «GRUB first», no mark
old() { mkdir -p "$1"; echo oldgrub > "$1/grubx64.efi"; printf 'menuentry "Windows" {\n  chainloader /EFI/Microsoft/Boot/bootmgfw.efi\n}\nsearch --no-floppy --fs-uuid --set=osa_root %s\nset osa_vol=%s\nset osa_dir="%s"\nexport osa_root osa_vol osa_dir\nsource "($osa_root)$osa_dir/boot/grub/machines.cfg"\n' "$2" "$2" "$3" > "$1/grub.cfg"; }
old "$A" "$EU" "$ER/한글 폴더/OS Adapter"
chk "an older install is recognised"             'oi there | grep -qF "here	$EW"'
chk "… another folder is refused"                'oi install --check --dest "$DW" > "$W/l14"; grep -q "^refuse	place" "$W/l14"'
oi install --payload "$P2" --dest "$EW" > "$W/l12" || cat "$W/l12"
chk "… and brought to the new form"              'grep -qx "# install $id" "$A/grub.cfg" && ! grep -q "menuentry \"Windows\"" "$A/grub.cfg" && cmp "$W/pay2/GRUBX64.EFI" "$A/grubx64.efi"'
# a place on the other ESP: its install gone (the disk was taken out) · there
oi uninstall >/dev/null; mkdir -p "$B"; sed -e "s/$EU/DEAD-0009/I" -e "s/$id/someone/" "$W/espL/EFI/OSAdapter/grub.cfg" | sed "s/$DU/DEAD-0009/I" > "$B/grub.cfg"
oi install --payload "$P2" --dest "$EW" > "$W/l13" || cat "$W/l13"
chk "a place whose disk is gone is replaced"     '[ -f "$A/grub.cfg" ] && [ ! -e "$B" ]'
chk "nothing else on the ESPs is touched"        '[ "$(cat "$W/espB/EFI/ubuntu/grub.cfg")" = stays ] && [ -d "$W/espA/EFI/Microsoft" ] && [ "$(ls "$W/espB/EFI")" = ubuntu ]'
[ $bad = 0 ] && { [ -n "${KEEP:-}" ] || rm -rf -- "$W"; echo "WPLACE: OK"; }; exit $bad
