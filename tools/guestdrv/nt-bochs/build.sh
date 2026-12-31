#!/bin/bash
# build.sh [outdir] — §X1 the NT-family (NT 4 · 2000 · XP · 2003) Bochs VBE display driver for the «std» card (PCI 1234:1111):
#   bochsvid.sys  our video miniport (miniport.c)
#   bochsdsp.dll  ReactOS framebuf (third_party/reactos-framebuf · GPL)
#   bochsreg.exe  every logon: when the registry mode is empty, sets the monitor's preferred size (EDID) or the INF's (bochsreg.c)
#   bochsvbe.inf  the Display-class INF
# and bochsvbe.iso (the three on a CD — XP's Found New Hardware wizard «search removable media» finds it).
# Toolchain = llvm-mingw (i686-w64-mingw32 · its ddk headers + videoprt / win32k import libs) — OSA_LLVM_MINGW or ~/opt/llvm-mingw-*.
set -euo pipefail
cd "$(dirname "$0")"
here=$PWD; root=$(cd ../../.. && pwd)
out=${1:-$root/build/guestdrv/nt-bochs}
LM=${OSA_LLVM_MINGW:-$(ls -d "$HOME"/opt/llvm-mingw-* 2>/dev/null | tail -1)}
CC=$LM/bin/i686-w64-mingw32-gcc
[ -x "$CC" ] || { echo "build.sh: no llvm-mingw i686 compiler (OSA_LLVM_MINGW)" >&2; exit 1; }
mkdir -p "$out/obj"
CF="-O2 -Wall -fno-builtin -fno-stack-protector -mno-stack-arg-probe -I$here/inc"
# the miniport
$CC $CF -c miniport.c -o "$out/obj/miniport.o"
$CC -nostdlib -shared -Wl,--entry,_DriverEntry@8 -Wl,--subsystem,native -o "$out/bochsvid.sys" "$out/obj/miniport.o" -lvideoprt
# the display DLL (framebuf) + the two CRT routines it needs
FB=$root/third_party/reactos-framebuf
for f in enable palette pointer screen surface; do $CC $CF -Wno-unused -Wno-missing-braces -c "$FB/$f.c" -o "$out/obj/$f.o"; done
$CC $CF -c crt.c -o "$out/obj/crt.o"
$CC $CF -I$FB -c ddraw.c -o "$out/obj/ddraw.o"   # §x1-dd — the DirectDraw HAL
$CC -nostdlib -shared -Wl,--entry,_DrvEnableDriver@12 -Wl,--subsystem,native -o "$out/bochsdsp.dll" \
    "$out/obj/"{enable,palette,pointer,screen,surface,crt,ddraw}.o -lwin32k
python3 pefix.py "$out/bochsvid.sys"
python3 pefix.py "$out/bochsdsp.dll"
# msvcrt mingw (as osasetup.exe) — llvm-mingw is the UCRT flavour, whose api-ms-win-crt-* DLLs XP does not have
i686-w64-mingw32-gcc -O2 -Wall -mwindows -static-libgcc -o "$out/bochsreg.exe" bochsreg.c
python3 pefix.py "$out/bochsreg.exe"
cp bochsvbe.inf "$out/"
rm -f "$out/bochsvbe.iso"
sed 's/\r$//; s/$/\r/' README.TXT > "$out/README.TXT"; sed 's/\r$//; s/$/\r/' "$root/LICENSE" > "$out/COPYING.TXT"
xorriso -as mkisofs -quiet -V OSA_BOCHSVBE -J -r -o "$out/bochsvbe.iso" "$out/bochsvbe.inf" "$out/bochsvid.sys" "$out/bochsdsp.dll" "$out/bochsreg.exe" "$out/README.TXT" "$out/COPYING.TXT"
ls -la "$out"/bochsvid.sys "$out"/bochsdsp.dll "$out"/bochsreg.exe "$out"/bochsvbe.iso
