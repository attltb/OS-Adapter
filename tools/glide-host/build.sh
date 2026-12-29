#!/bin/bash
# tools/glide-host/build.sh — X2 G3 호스트 Glide 라이브러리 (docs/device/SPEC-GLIDE-PT.md §5)
#   qemu-xtra openglide (kjliew · LGPL-2.1 · f8d67d0) + openglide-osa.patch (창 시스템 없는 EGL 플랫폼 ·
#   앞/뒤 버퍼 = FBO 둘 · osaGlideReadFront) → build/glide/libglide2x.so.  VMM 이 dlopen 한다 (빌드 의존성 아님).
#   필요한 패키지: libegl-dev libopengl-dev libglu1-mesa-dev (Ubuntu 24.04)
#   ./build.sh [--test]   --test = tri.cpp 로 삼각형 한 장 (build/glide/tri.png)
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd); H=$ROOT/tools/glide-host; O=$ROOT/build/glide; S=$O/src
mkdir -p $O
if [ ! -d $S/openglide ]; then
  rm -rf $S; git clone -q https://github.com/kjliew/qemu-xtra.git $S && git -C $S checkout -q f8d67d0
  patch -d $S -p1 -s -i $H/openglide-osa.patch
fi
G=$S/openglide; B=$O/obj; mkdir -p $B
sed -e 's/@SIZEOF_UNSIGNED_CHAR@/1/;s/@SIZEOF_UNSIGNED_SHORT@/2/;s/@SIZEOF_UNSIGNED_INT@/4/' \
    -e 's/@SIZEOF_UNSIGNED_LONG@/8/;s/@SIZEOF_UNSIGNED_LONG_LONG@/8/;s/@SIZEOF_INT_P@/8/' $G/sdk2_unix.h.in > $B/sdk2_unix.h
CXX="g++ -O2 -fPIC -w -DC_USE_OSA -DSIZEOF_INT_P=8 -D__unix__ -D__linux__ -I$B -I$G -I$G/platform/osa -I$ROOT/src/host"
SRC="grguDepth grguMisc grgu3df grguDraw grguSstGlide grguFog grguTex grguLfb GLRender OGLFogTables OGLTextureTables
     OGLColorAlphaTables TexDB PGUTexture Glide GLExtensions PGTexture FormatConversion grguBuffer grguColorAlpha GLutil
     gsplash g3wrap platform/linux/clock platform/linux/error platform/linux/library platform/osa/window platform/osa/files"
pids=(); for f in $SRC; do $CXX -c $G/$f.cpp -o $B/$(basename $f).o & pids+=($!); done
for p in "${pids[@]}"; do wait $p; done
g++ -shared -o $O/libglide2x.so -Wl,-soname,libglide2x.so -Wl,--no-undefined $B/*.o -lEGL -lOpenGL -lGLU
echo "ok: $O/libglide2x.so"
if [ "$1" = --test ]; then
  g++ -O1 -w -D__unix__ -D__linux__ -I$B -I$G -I$G/platform/osa $H/tri.cpp -o $O/tri -L$O -lglide2x -Wl,-rpath,$O
  (cd $O && OPENGLIDE_DIR=$O ./tri $O/tri.ppm) && python3 -c "from PIL import Image; Image.open('$O/tri.ppm').save('$O/tri.png')" && echo "test: $O/tri.png"
  g++ -O1 -w -D__unix__ -D__linux__ -I$B -I$G -I$G/platform/osa $H/edge.cpp -o $O/edge -L$O -lglide2x -Wl,-rpath,$O
  (cd $O && OPENGLIDE_DIR=$O ./edge) || { echo "edge test FAILED (§glide-yedge)"; exit 1; }
fi
