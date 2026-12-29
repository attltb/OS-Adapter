#!/bin/bash
# tools/glide-host/build-win.sh — the host Glide library for Windows (DESIGN-WINDOWS-PORT 할 일 12 · SPEC-GLIDE-PT §5):
#   build.sh's openglide (qemu-xtra f8d67d0 + openglide-osa.patch) with llvm-mingw → build/glide/libglide2x.dll.
#   The same OSA platform as on Linux (surfaceless context · two FBOs · osaGlideReadFront) — its EGL calls go to WGL
#   through the VMM's src/host/win/egl_wgl.c, built in.  openglide's «unix» flavour is kept (its Windows one asks
#   MessageBox and sets the process priority — the VMM's): WIN32 is undefined, the type sizes are LLP64's.
#   The VMM loads it (glidept.c load_lib — <exe dir>\libglide2x.dll · glide\ · $OSA_GLIDE_LIB); win-vmm-build.sh
#   copies it next to the exe when it is here.
#   Tools: llvm-mingw · msys2 with the EGL headers (tools/tools.conf) — Git Bash is enough.
#   ./build-win.sh [--test]   --test = tri.cpp's triangle (build/glide/tri.ppm) · edge.cpp's first row
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd); H=$ROOT/tools/glide-host; O=$ROOT/build/glide; S=$O/src
BIN=$("$ROOT/tools/osa-tool.sh" llvm-mingw); MS=$("$ROOT/tools/osa-tool.sh" msys2)
mkdir -p $O
if [ ! -d $S/openglide ]; then
  rm -rf $S; git clone -q https://github.com/kjliew/qemu-xtra.git $S && git -C $S checkout -q f8d67d0
  patch -d $S -p1 -s -i $H/openglide-osa.patch
fi
G=$S/openglide; B=$O/obj-win; mkdir -p $B
sed -e 's/@SIZEOF_UNSIGNED_CHAR@/1/;s/@SIZEOF_UNSIGNED_SHORT@/2/;s/@SIZEOF_UNSIGNED_INT@/4/' \
    -e 's/@SIZEOF_UNSIGNED_LONG@/4/;s/@SIZEOF_UNSIGNED_LONG_LONG@/8/;s/@SIZEOF_INT_P@/8/' $G/sdk2_unix.h.in > $B/sdk2_unix.h
CXX="$BIN/x86_64-w64-mingw32-g++ -O2 -w -DC_USE_OSA -DSIZEOF_INT_P=8 -D__unix__ -UWIN32 -U__WIN32__ -DWIN32_LEAN_AND_MEAN -DNOMINMAX
     -I$B -I$G -I$G/platform/osa -I$ROOT/src/host/win -I$MS/include"
SRC="grguDepth grguMisc grgu3df grguDraw grguSstGlide grguFog grguTex grguLfb GLRender OGLFogTables OGLTextureTables
     OGLColorAlphaTables TexDB PGUTexture Glide GLExtensions PGTexture FormatConversion grguBuffer grguColorAlpha GLutil
     gsplash g3wrap platform/linux/clock platform/linux/error platform/linux/library platform/osa/window platform/osa/files"
pids=(); for f in $SRC; do $CXX -c $G/$f.cpp -o $B/$(basename $f).o & pids+=($!); done
$BIN/x86_64-w64-mingw32-gcc -O2 -Wall -DOSA_EGL_WGL_STDERR -I$MS/include -c $ROOT/src/host/win/egl_wgl.c -o $B/egl_wgl.o & pids+=($!)
fail=0; for p in "${pids[@]}"; do wait $p || fail=1; done
[ $fail = 0 ] || { echo "build-win: compile failed" >&2; exit 1; }
$BIN/x86_64-w64-mingw32-g++ -shared -o $O/libglide2x.dll $B/*.o -Wl,--export-all-symbols -Wl,--out-implib,$O/libglide2x.dll.a -static -lglu32 -lopengl32 -lgdi32 -luser32 -lpthread
echo "ok: $O/libglide2x.dll"
if [ "$1" = --test ]; then
  $BIN/x86_64-w64-mingw32-g++ -O1 -w -D__unix__ -UWIN32 -U__WIN32__ -DNOMINMAX -I$B -I$G -I$G/platform/osa $H/tri.cpp -o $O/tri.exe \
      $O/libglide2x.dll.a -static
  (cd $O && OPENGLIDE_DIR=$(cygpath -m $O 2>/dev/null || echo $O) ./tri.exe tri.ppm) && echo "test: $O/tri.ppm"
  # §glide-yedge: a quad with its edges on pixel centres fills every row and column (exit 1 if one is short)
  $BIN/x86_64-w64-mingw32-g++ -O1 -w -D__unix__ -UWIN32 -U__WIN32__ -DNOMINMAX -I$B -I$G -I$G/platform/osa $H/edge.cpp -o $O/edge.exe \
      $O/libglide2x.dll.a -static
  (cd $O && OPENGLIDE_DIR=$(cygpath -m $O 2>/dev/null || echo $O) ./edge.exe)
fi
