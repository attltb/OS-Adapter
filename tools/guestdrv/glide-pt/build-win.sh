#!/bin/bash
# tools/guestdrv/glide-pt/build-win.sh <current osaglide.iso> [out-dir] — on the Windows PC: GLIDE · GLIDE2X · GLIDE3X ·
# OPENGL32.DLL and GLIDE2X.OVL, and the install CD with them in place of the old ones (the drivers · Direct3D stay as build.sh
# made them on Linux).
#   Compiler = MSYS2's 32-bit gcc (msvcrt), unpacked to ~/opt/mingw32-gcc-*/mingw32 (packages gcc · gcc-libs · cc-libs · libgcc ·
#   binutils · crt · headers · gmp · mpfr · mpc · isl · zlib · zstd · libiconv · gettext-runtime · *winpthread* · windows-default-manifest of
#   repo.msys2.org/mingw/mingw32).  Not llvm-mingw: wrapgl32.c's inline assembly expects gcc.
# Run: ~/opt/bin/osa-run 'tools/guestdrv/glide-pt/build-win.sh <iso>'
set -e
H=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$H/../../.." && pwd)
ISO=$(readlink -f "$1"); O=${2:-$ROOT/build/glide-pt}; mkdir -p "$O/w-win"; O=$(cd "$O" && pwd)
G=$("$ROOT/tools/osa-tool.sh" mingw32)
export PATH=$G:$PATH; CC=$G/gcc.exe; HM=$(cygpath -m "$H"); W=$HM/wrapper
# as build.sh
CFLAGS="-march=pentium2 -mtune=generic -O2 -DNDEBUG -pipe -I$W -D__REV__=\"osa-\" -Wall -fomit-frame-pointer -Wno-unused-function -Wno-unused-variable"
LDFLAGS="-static-libgcc -Wl,--disable-auto-image-base,--no-seh,--dynamicbase,--nxcompat"
cd "$O/w-win"
$CC $CFLAGS -fno-builtin -c $HM/win/crt-p2.c -o crt-p2.o
LIB=crt-p2.o
for f in fxhook fxhpat fxtime md5 osapt9x osaptnt; do $CC $CFLAGS -c $W/$f.c -o $f.o; LIB="$LIB $f.o"; done
$CC $CFLAGS -I$HM/mesa -c $HM/mesa/szdata.c -o szdata.o
$CC $CFLAGS -I$HM/mesa -c $HM/mesa/wrapgl32.c -o wrapgl32.o
$CC -shared $CFLAGS -o opengl32.dll szdata.o wrapgl32.o $LIB -lgdi32 $LDFLAGS
gendef - opengl32.dll 2>/dev/null | tr -d '\r' | sed "s/\(@[0-9]*\)@.*/\1/;s/\(^.*\)\(@[0-9]*\)/\1\ =\ \1\2/;s/^mgl/wgl/;s/wgd//" | \
    sed "s/\ ;\ Check!!!.*//;/lto_priv/d;/CallWndProc/d" | grep -e ^LIB -e ^EXP -e " = " > opengl32.def
$CC -shared $CFLAGS -o opengl32.dll opengl32.def szdata.o wrapgl32.o $LIB -lgdi32 $LDFLAGS
n=$(objdump -x opengl32.dll | grep "\[[\ 0-9]*\]" | grep -v "^\[" | grep -v -e reloc -e Export\ RVA | wc -l)
[ "$n" -eq 2977 ] || { echo "★opengl32.dll exports $n (qemu-3dfx: 2977)"; exit 1; }
$CC $CFLAGS -c $W/pciNoop.c -o pciNoop.o
dll() {     # as build.sh: <name> <source> <rc define> <exports qemu-3dfx has> [extra objects]
    $CC $CFLAGS -c $W/$2.c -o $2.o
    local x="$2.o ${5:-}"
    windres -Jrc -Ocoff -D$3 -o $1_res.o $W/version.rc
    $CC -shared $CFLAGS -o $1.dll $x $LIB $LDFLAGS
    gendef - $1.dll 2>/dev/null | tr -d '\r' | sed "s/\(@[0-9]*\)@.*/\1/;s/\(^.*@[0-9]*\)/_\1\ =\ \1/" | sed "s/\ ;\ Check!!!.*//" | \
        grep -e ^LIB -e ^EXP -e " = " > $1.def
    $CC -shared $CFLAGS -o $1.dll $1.def $1_res.o $x $LIB $LDFLAGS
    n=$(objdump -x $1.dll | grep "\[[\ 0-9]*\]" | grep -v "^\[" | grep -v -e reloc -e Export\ RVA | wc -l)
    [ "$n" -eq $4 ] || { echo "★$1.dll exports $n (qemu-3dfx: $4)"; exit 1; }
}
dll glide2x glidedll GLIDE2 144 pciNoop.o
dll glide3x gl301dll GLIDE3 94
dll glide gl211dll GLIDE1 131
WC=$(cygpath -m "$ROOT/tools/watcom")
( export WATCOM=$WC INCLUDE=$WC/h PATH=$ROOT/tools/watcom/binnt:$PATH
  wcc386 -zq -we -6s -ohtx -bd -fpi87 -I$W -I$HM/ovl -fo=glideovl.obj $HM/ovl/glideovl.c
  wlink @$HM/ovl/glideovl.lnk )
cp "$ISO" cd.iso
for f in OPENGL/OPENGL32.DLL GLIDE.DLL GLIDE2X.DLL GLIDE3X.DLL DOS/GLIDE2X.OVL; do
    b=${f##*/}; l=$(echo $b | tr A-Z a-z)
    if [ "${b##*.}" = DLL ]; then
        n=$(objdump -d $l | grep -c xmm || true)
        [ "$n" = 0 ] || { echo "★$b: $n SSE instructions — not Pentium II code" >&2; exit 1; }
    fi
    cp $l "$O/$b"
    python3 "$HM/win/iso-put.py" cd.iso cd.iso $f $l
done
cp cd.iso "$O/osaglide.iso"
echo "ok: $O/{GLIDE,GLIDE2X,GLIDE3X,OPENGL32}.DLL · $O/GLIDE2X.OVL · $O/osaglide.iso"
