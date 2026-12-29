#!/bin/bash
# tools/virgl-win/build.sh — virglrenderer for the Windows box runner (DESIGN-WINDOWS-PORT 할 일 14 · 사용자 결정 12-06:
# virgl 지원 · Venus 없음 · dma-buf 대신 읽어 오기).  Git Bash or MSYS2 bash on the Windows dev PC.
#
#   virglrenderer 1.3.0 (the MSYS2 ucrt64 package's version · its two patches — msys2-00*.patch, from MSYS2
#   MINGW-packages mingw-w64-virglrenderer, contributed by qemu-3dfx) + ours (osa-00*.patch — strict GL drivers:
#   AMD on Windows), built with llvm-mingw + meson.  The VMM gives it WGL contexts through its callbacks
#   (host/win/virgl_wgl.c) — no EGL / GLX flag.
#
# Needs (all under ~/opt, outside the repo, as the other Windows deps — tools/win-vmm-build.sh):
#   llvm-mingw-*/bin · msys2-ucrt/ucrt64 with the MSYS2 packages libepoxy · pkgconf · egl-headers (unpacked) ·
#   python-3.13.* + `python -m pip install --target ~/opt/pytools meson ninja pyyaml`.
# Out: ~/opt/virglrenderer-win/{bin/libvirglrenderer-1.dll, include, lib} — tools/win-vmm-build.sh copies the DLL
#   (and libepoxy-0.dll) next to osa-vmm.exe when it is there; without it virtio-gpu stays 2D.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
O=$HOME/opt
VER=1.3.0
SHA=088040d130eaa0458a978fe7867fbfb1fcf1fdff52bf3b27a00658828bc4189f
B=$("$HERE/../osa-tool.sh" llvm-mingw); MS=$("$HERE/../osa-tool.sh" msys2)
PY=$(ls -d "$O"/python-3.*/tools/python.exe | tail -1)
OUT=$O/virglrenderer-win
WORK=$O/src/virgl-$VER
for x in "$B/x86_64-w64-mingw32-gcc.exe" "$MS/lib/pkgconfig/epoxy.pc" "$MS/bin/pkg-config.exe" "$MS/include/EGL/eglplatform.h" "$PY" \
         "$O/pytools/mesonbuild/mesonmain.py" "$O/pytools/bin/ninja.exe"; do
    [ -e "$x" ] || { echo "virgl-win: missing $x (see the header)" >&2; exit 1; }
done
mkdir -p "$O/dl" "$WORK"
TB=$O/dl/virglrenderer-$VER.tar.bz2
[ -f "$TB" ] || curl -sSfL -o "$TB" "https://gitlab.freedesktop.org/virgl/virglrenderer/-/archive/$VER/virglrenderer-$VER.tar.bz2"
echo "$SHA *$TB" | sha256sum -c - >/dev/null || { echo "virgl-win: checksum mismatch on $TB" >&2; exit 1; }
rm -rf "$WORK/src" "$WORK/build"
mkdir -p "$WORK/src"
tar -xjf "$TB" -C "$WORK/src" --strip-components=1
for p in "$HERE"/msys2-00*.patch "$HERE"/osa-00*.patch; do patch -d "$WORK/src" -Np1 -s -i "$p"; done
m() { cygpath -m "$1"; }
cat > "$WORK/native.ini" <<EOF
[binaries]
c = '$(m "$B")/x86_64-w64-mingw32-gcc.exe'
cpp = '$(m "$B")/x86_64-w64-mingw32-g++.exe'
ar = '$(m "$B")/llvm-ar.exe'
strip = '$(m "$B")/llvm-strip.exe'
pkg-config = '$(m "$MS")/bin/pkg-config.exe'
ninja = '$(m "$O")/pytools/bin/ninja.exe'
python3 = '$(m "$PY")'
python = '$(m "$PY")'
[built-in options]
pkg_config_path = '$(m "$MS")/lib/pkgconfig'
EOF
export PATH="$B:$MS/bin:$O/pytools/bin:$PATH" PYTHONPATH="$(m "$O/pytools")" PYTHONUTF8=1
"$PY" -m mesonbuild.mesonmain setup "$WORK/build" "$WORK/src" --native-file "$WORK/native.ini" --buildtype=release \
    --prefix="$(m "$OUT")" -Dunstable-apis=true -Dplatforms=auto -Dvenus=false >/dev/null
"$PY" -m mesonbuild.mesonmain compile -C "$WORK/build" >/dev/null
"$PY" -m mesonbuild.mesonmain install -C "$WORK/build" >/dev/null
cp "$MS/bin/libepoxy-0.dll" "$OUT/bin/"
ls -la "$OUT/bin"
