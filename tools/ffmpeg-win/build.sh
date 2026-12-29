#!/usr/bin/env bash
# tools/ffmpeg-win/build.sh — the FFmpeg the Windows Manager records with (§win-vidcap · 2026-12-25): the pinned release (VERSION),
# only what src/tools/{vidcap,mp4}.c use — the AAC encoder, writing MP4, reading our MP4 / MKV back for their details.
# Plain LGPL-2.1+ with nothing else inside, so its source is one tarball (tools/make-sources.py --windows).  It took the place of
# BtbN's ready-made build: ~60 more libraries in one DLL, LGPL-3 (we are GPL-2.0 only), +110 MB.
#   → build/ffmpeg-win/out/{bin/av*.dll, include, lib}     (tools/win-vmm-build.sh takes it from there)
# Needs llvm-mingw (tools/tools.conf) · nasm · make · curl.  Runs on Linux; for a build on Windows copy out/.
set -euo pipefail
cd "$(dirname "$0")/../.."
. tools/ffmpeg-win/VERSION
B=$(tools/osa-tool.sh llvm-mingw)
W=$PWD/build/ffmpeg-win; T=build/source-cache/ffmpeg-$FFVER.tar.xz
KEY=$(cat tools/ffmpeg-win/VERSION tools/ffmpeg-win/build.sh | sha256sum | cut -c1-16)
[ "$(cat "$W/out/KEY" 2>/dev/null)" = "$KEY" ] && { echo "[ffmpeg-win] have $FFVER"; exit 0; }
mkdir -p build/source-cache
[ -f "$T" ] || { curl -sSfL --retry 3 -o "$T.part" "https://ffmpeg.org/releases/ffmpeg-$FFVER.tar.xz" && mv "$T.part" "$T"; }
echo "$FFSHA256  $T" | sha256sum -c --quiet - || { echo "ffmpeg-win: ★$T is not the pinned one" >&2; exit 1; }
rm -rf "$W"; mkdir -p "$W/src"
tar -C "$W/src" --strip-components=1 -xf "$T"
cd "$W/src"        # built in its own tree: from another folder every __FILE__ is an absolute path, and the DLLs are shipped
export PATH="$B:$PATH"
./configure --prefix=/ --target-os=mingw32 --arch=x86_64 --enable-cross-compile --cross-prefix=x86_64-w64-mingw32- \
    --cc=x86_64-w64-mingw32-gcc --enable-shared --disable-static --disable-autodetect --disable-everything --disable-programs --disable-doc \
    --disable-network --disable-debug --disable-avdevice --disable-avfilter --disable-swscale --disable-swresample --enable-w32threads \
    --enable-encoder=aac --enable-decoder=aac,flac,h264 --enable-parser=aac,flac,h264 --enable-muxer=mp4 --enable-demuxer=mov,matroska \
    --enable-protocol=file --enable-bsf=aac_adtstoasc --extra-ldflags=-static > "$W/build.log" 2>&1 || { tail -20 "$W/build.log"; exit 1; }
make -j"$(nproc)" >> "$W/build.log" 2>&1 && make DESTDIR="$W/stage" install >> "$W/build.log" 2>&1 || { grep -iE "error" "$W/build.log" | head; exit 1; }
cp COPYING.LGPLv2.1 "$W/stage/"; echo "$KEY" > "$W/stage/KEY"
mv "$W/stage" "$W/out"; cd "$W"; rm -rf "$W/src"
echo "[ffmpeg-win] $FFVER: $(ls -s --block-size=KB "$W"/out/bin/*.dll | awk '{n=split($2,a,"/"); printf "%s %s · ", a[n], $1}')"
