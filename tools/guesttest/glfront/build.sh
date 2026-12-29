#!/bin/bash
# tools/guesttest/glfront/build.sh [out-dir] — GLFRONT.EXE (see glfront.c) · default build/glfront
set -e
H=$(cd "$(dirname "$0")" && pwd)
O=$(readlink -f "${1:-$H/../../../build/glfront}"); mkdir -p "$O"
i686-w64-mingw32-gcc -O2 -mwindows -o "$O/GLFRONT.EXE" "$H/glfront.c" -lopengl32 -lgdi32 -static-libgcc
echo "ok: $O/GLFRONT.EXE"
