#!/bin/bash
# tools/guestdrv/glide-pt/build.sh [out-dir] — X2 G2 · G6: the guest side of the Glide pass-through (Win9x · NT family)
#   GLIDE.DLL    wrapper/gl211dll.c  (Glide 2.1.1 · Voodoo 1 era games — the host runs it on its Glide 2 as «API 2.11»)
#   GLIDE2X.DLL  wrapper/glidedll.c  (qemu-3dfx 4776869 fork · GPL) — i686 mingw-w64 (msvcrt) · Pentium II code ·
#   GLIDE3X.DLL  wrapper/gl301dll.c  one DLL per Glide for both families (it picks OSAPT.VXD or osapt.sys at load)
#   OPENGL32.DLL mesa/wrapgl32.c     OpenGL (Mesa GL PT · on the CD as OPENGL\OPENGL32.DLL — copied next to a game's EXE)
#   D3D\         third_party/wine9x  Direct3D 1–9 on OpenGL (wine9x · Pentium II build) — copied next to a game's EXE with OPENGL32.DLL
#   GLIDE2X.OVL  ovl/glideovl.c      DOS (qemu-3dfx OVL fork · Open Watcom · DOS/4GW LE DLL) — on the CD as DOS\GLIDE2X.OVL:
#                copy it over the game's own GLIDE2X.OVL
#   OSAPT.VXD    vxd/ (Win9x · ours · Open Watcom 2.0 in tools/watcom)
#   OSAPT.SYS    nt/  (2000 · XP · 2003 · ours · llvm-mingw)
#   OSAPT.INF    one INF for both ($CHICAGO$ + .NT sections)
# Install in the guest: osaglide.iso in the CD tray → 9x: the Found New Hardware wizard («search the CD-ROM drive») ·
#   NT: run OSASETUP.EXE from the CD — OSAPT.INF claims the device and copies the driver and GLIDE2X.DLL into SYSTEM / system32.
set -e
H=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$H/../../.." && pwd)
O=$(readlink -f "${1:-$ROOT/build/glide-pt}"); mkdir -p $O/w
$H/vxd/build.sh $O
$H/nt/build.sh $O
W=$H/wrapper; CC=i686-w64-mingw32-gcc
CFLAGS="-march=pentium2 -mtune=generic -O2 -DNDEBUG -pipe -I$W -D__REV__=\"osa-\" -Wall -fomit-frame-pointer -Wno-unused-function -Wno-unused-variable"
LDFLAGS="-static-libgcc -Wl,--disable-auto-image-base,--no-seh,--dynamicbase,--nxcompat"
cd $O/w
OBJS=""
LIB=""
for f in fxhook fxhpat fxtime md5 osapt9x osaptnt; do $CC $CFLAGS -c $W/$f.c -o $f.o; LIB="$LIB $f.o"; done
$CC $CFLAGS -c $W/pciNoop.c -o pciNoop.o
# one wrapper DLL: <name> <source> <rc define> <exports qemu-3dfx has> [extra objects — glide2x carries the pci* stubs]
dll() {
    $CC $CFLAGS -c $W/$2.c -o $2.o
    local x="$2.o ${5:-}"
    i686-w64-mingw32-windres -Jrc -Ocoff -D$3 -o $1_res.o $W/version.rc
    $CC -shared $CFLAGS -o $1.dll $x $LIB $LDFLAGS
    # stdcall exports under both names (as qemu-3dfx: `_grFoo@4 = grFoo@4`)
    gendef - $1.dll 2>/dev/null | sed "s/\(@[0-9]*\)@.*/\1/;s/\(^.*@[0-9]*\)/_\1\ =\ \1/" | sed "s/\ ;\ Check!!!.*//" | \
        grep -e ^LIB -e ^EXP -e " = " > $1.def
    $CC -shared $CFLAGS -o $1.dll $1.def $1_res.o $x $LIB $LDFLAGS
    n=$(i686-w64-mingw32-objdump -x $1.dll | grep "\[[\ 0-9]*\]" | grep -v "^\[" | grep -v -e reloc -e Export\ RVA | wc -l)
    [ "$n" -eq $4 ] || { echo "★$1.dll exports $n (qemu-3dfx: $4)"; exit 1; }
}
dll glide2x glidedll GLIDE2 144 pciNoop.o
dll glide3x gl301dll GLIDE3 94
dll glide gl211dll GLIDE1 131
# OPENGL32.DLL — X2 Mesa GL PT (mesa/wrapgl32.c — generated from qemu-3dfx by mesa/fork.py · SPEC §8).  Not installed
#   into SYSTEM (that would take OpenGL from every other program): copied next to the game's EXE, as qemu-3dfx does
$CC $CFLAGS -I$H/mesa -c $H/mesa/szdata.c -o szdata.o
$CC $CFLAGS -I$H/mesa -c $H/mesa/wrapgl32.c -o wrapgl32.o
$CC -shared $CFLAGS -o opengl32.dll szdata.o wrapgl32.o $LIB -lgdi32 $LDFLAGS   # gdi32: §win SetDIBitsToDevice
gendef - opengl32.dll 2>/dev/null | sed "s/\(@[0-9]*\)@.*/\1/;s/\(^.*\)\(@[0-9]*\)/\1\ =\ \1\2/;s/^mgl/wgl/;s/wgd//" | \
    sed "s/\ ;\ Check!!!.*//;/lto_priv/d;/CallWndProc/d" | grep -e ^LIB -e ^EXP -e " = " > opengl32.def
$CC -shared $CFLAGS -o opengl32.dll opengl32.def szdata.o wrapgl32.o $LIB -lgdi32 $LDFLAGS
n=$(i686-w64-mingw32-objdump -x opengl32.dll | grep "\[[\ 0-9]*\]" | grep -v "^\[" | grep -v -e reloc -e Export\ RVA | wc -l)
[ "$n" -eq 2977 ] || { echo "★opengl32.dll exports $n (qemu-3dfx: 2977)"; exit 1; }
# GLIDE2X.OVL — DOS (qemu-3dfx wrappers/3dfx/ovl fork · the Makefile's flags)
( export WATCOM=$ROOT/tools/watcom; export PATH=$WATCOM/binl64:$PATH; export INCLUDE=$WATCOM/h; mkdir -p $O/ovl; cd $O/ovl
  wcc386 -zq -we -6s -ohtx -bd -fpi87 -I$W -I$H/ovl -fo=glideovl.obj $H/ovl/glideovl.c
  wlink @$H/ovl/glideovl.lnk )
cp $O/ovl/glide2x.ovl $O/GLIDE2X.OVL
# G3TRI.EXE — the Glide 3 smoke test (test/g3tri.c · not on the install CD)
$CC -O2 -Wall -mwindows -march=pentium2 -static-libgcc -o $O/G3TRI.EXE $H/test/g3tri.c
# Direct3D — wine9x (third_party/wine9x · LGPL · README.osa.md) built for Pentium II (the public binaries need SSE2):
#   DirectDraw/D3D 1–9 on OpenGL, i.e. on our OPENGL32.DLL.  On the CD as D3D\ (+ D3D\XP\ for 2000/XP) — copied next to a game's EXE with OPENGL32.DLL.
rm -rf $O/wine9x; cp -r $ROOT/third_party/wine9x $O/wine9x; cp $O/wine9x/config.mk-sample $O/wine9x/config.mk
make -s -C $O/wine9x GIT=false -j$(nproc) >$O/wine9x.log 2>&1 || { tail -20 $O/wine9x.log; exit 1; }
D=$O/D3D; rm -rf $D; mkdir -p $D
cp $O/wine9x/ddraw_98.dll $D/DDRAW.DLL; cp $O/wine9x/d3d8_98.dll $D/D3D8.DLL; cp $O/wine9x/d3d9_98.dll $D/D3D9.DLL
for f in wined3d winedd wined8 wined9; do cp $O/wine9x/$f.dll $D/$(echo $f | tr a-z A-Z).DLL; done
# the NT family (2000 · XP) takes the _xp switchers (wine9x README: XP's own opengl32 calls ddraw — the XP ddraw switcher
# breaks that loop by looking at its caller) — D3D\XP\ holds those three, under the same names, in place of the 9x ones
mkdir -p $D/XP; cp $O/wine9x/ddraw_xp.dll $D/XP/DDRAW.DLL; cp $O/wine9x/d3d8_xp.dll $D/XP/D3D8.DLL; cp $O/wine9x/d3d9_xp.dll $D/XP/D3D9.DLL
n=$(for f in $D/*.DLL $D/XP/*.DLL; do i686-w64-mingw32-objdump -d $f; done | grep -c xmm || true)
[ "$n" = 0 ] || { echo "wine9x: $n SSE instructions — not Pentium II code" >&2; exit 1; }
crlf() { sed 's/\r$//; s/$/\r/' "$1" > "$2"; }                          # the texts are read in Notepad
crlf $H/D3D.TXT $D/README.TXT; crlf $ROOT/third_party/wine9x/LICENSE $D/LICENSE.TXT; crlf $ROOT/third_party/wine9x/pthread9x/licence.txt $D/PTHREAD.TXT; crlf $H/../LGPL-2.1.txt $D/LGPL.TXT
crlf $H/README.TXT $O/README.TXT; crlf $ROOT/LICENSE $O/COPYING.TXT; tr -d '\r' < $H/vxd/vmm.h | sed -n '3,/^THE SOFTWARE\.$/p' > $O/mit.txt; crlf $O/mit.txt $O/MIT.TXT
cp opengl32.dll $O/OPENGL32.DLL; cp glide.dll $O/GLIDE.DLL; cp glide2x.dll $O/GLIDE2X.DLL; cp glide3x.dll $O/GLIDE3X.DLL; cp $O/osapt.vxd $O/OSAPT.VXD; cp $O/osapt.sys $O/OSAPT.SYS; cp $O/osasetup.exe $O/OSASETUP.EXE; cp $H/OSAPT.INF $O/OSAPT.INF
# on a CD — 9x: the Found New Hardware wizard finds OSAPT.INF · NT: OSASETUP.EXE (XP binds the function itself first)
rm -f $O/osaglide.iso
xorriso -as mkisofs -quiet -graft-points -V OSA_GLIDEPT -J -r -o $O/osaglide.iso $O/README.TXT $O/COPYING.TXT $O/MIT.TXT $O/OSAPT.INF $O/OSAPT.VXD $O/OSAPT.SYS $O/OSASETUP.EXE $O/GLIDE.DLL $O/GLIDE2X.DLL $O/GLIDE3X.DLL DOS/GLIDE2X.OVL=$O/GLIDE2X.OVL OPENGL/OPENGL32.DLL=$O/OPENGL32.DLL D3D/=$D
echo "ok: $O/GLIDE2X.OVL · $O/GLIDE.DLL · $O/GLIDE2X.DLL · $O/GLIDE3X.DLL · $O/OSAPT.VXD · $O/OSAPT.SYS · $O/OSAPT.INF · $O/osaglide.iso"
