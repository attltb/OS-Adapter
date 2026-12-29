#!/bin/bash
# stage-glide.sh — the X2 Glide pass-through host library into an install folder's boot/GLIDE.
#
# The glide_pt device (src/guest/glidept/glidept.c load_lib) dlopens libglide2x.so — OpenGLide with our
# window-less EGL platform (tools/glide-host/build.sh · SPEC-GLIDE-PT §5).  Not linked, so not in the initramfs
# ldd closure; appliance/appliance-init puts boot/GLIDE on LD_LIBRARY_PATH and the soname lookup finds it.
# It draws through Mesa's EGL — boot/MESA (tools/stage-mesa.sh) — so what MESA already carries is not copied
# twice.  Missing = the guest's GLIDE2X.DLL is told «load refused» and the game falls back as on a machine with
# no Voodoo; nothing else.
#
# REDISTRIBUTION: OpenGLide is LGPL-2.1 (qemu-xtra) — dynamic loading satisfies it; the licence travels along.
#
# Usage: tools/stage-glide.sh --dir DIR      (DIR = an install folder's boot/)
set -eu
cd "$(dirname "$0")/.."
OUTDIR=""
while [ $# -gt 0 ]; do
    case "$1" in
        --dir) shift; OUTDIR=$1 ;;
        *) echo "usage: $0 --dir DIR"; exit 2 ;;
    esac
    shift
done
[ -n "$OUTDIR" ] || { echo "usage: $0 --dir DIR"; exit 2; }
LIB=build/glide/libglide2x.so
[ -f "$LIB" ] || tools/glide-host/build.sh >/dev/null || { echo "[glide] cannot build $LIB — not staged" >&2; exit 1; }
D="$OUTDIR/GLIDE"
rm -rf -- "$D"
mkdir -p "$D"
cp -L "$LIB" "$D/"
# the closure — glibc and the loader are the VMM's own (initramfs); what boot/MESA has stays there
ldd "$LIB" | awk '/=>/ {print $3}' | while read -r l; do
    b=$(basename "$l")
    case "$b" in
        libc.so.*|libm.so.*|libpthread.so.*|libdl.so.*|librt.so.*|ld-linux*) continue ;;
    esac
    [ -f "$OUTDIR/MESA/$b" ] && continue
    [ -f "$D/$b" ] || cp -L "$l" "$D/"
done
cp build/glide/src/LICENSE "$D/LICENSE.openglide.txt"
echo "OpenGLide (qemu-xtra f8d67d0 · LGPL-2.1) + tools/glide-host/openglide-osa.patch — staged by tools/stage-glide.sh" \
    > "$D/SOURCE.txt"
echo "[glide] staged $D ($(du -sh "$D" | cut -f1), $(ls "$D" | grep -c '\.so') libraries)"
