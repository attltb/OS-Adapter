#!/bin/bash
# tools/guestdrv/glide-pt/baseline/setup.sh <work-dir> — X2 G0a 기준선 (DESIGN-PARAVIRT-DEVICES §8.7.2 G0)
#   업스트림 QEMU 9.2.2 + qemu-3dfx (kjliew · 4776869) 패치 + qemu-xtra openglide (f8d67d0) + 원본 Glide 래퍼 (Win9x DLL).
#   ★우리 포크와 계보가 같다 — 그림 대조 «기준» 이지 독립 증거가 아니다.
# 필요한 패키지 (Ubuntu 24.04): meson autoconf automake libtool libpixman-1-dev libepoxy-dev libsdl2-dev
#   libglu1-mesa-dev gcc-mingw-w64-i686 mingw-w64-tools (gendef) xxd socat Xvfb ffmpeg xorriso mtools
set -e
W=$(readlink -f "${1:?work dir}"); H=$(dirname $(readlink -f $0)); mkdir -p $W; cd $W
[ -d qemu-3dfx ] || { git clone -q https://github.com/kjliew/qemu-3dfx.git && git -C qemu-3dfx checkout -q 4776869; }
[ -d qemu-xtra ] || { git clone -q https://github.com/kjliew/qemu-xtra.git && git -C qemu-xtra checkout -q f8d67d0; }
[ -f qemu-9.2.2.tar.xz ] || curl -sSfLO https://download.qemu.org/qemu-9.2.2.tar.xz
if [ ! -d qemu-9.2.2 ]; then
  tar xf qemu-9.2.2.tar.xz; cd qemu-9.2.2
  rsync -a ../qemu-3dfx/qemu-0/hw/3dfx ../qemu-3dfx/qemu-1/hw/mesa ./hw/
  patch -p0 -s -i ../qemu-3dfx/00-qemu92x-mesa-glide.patch
  bash ../qemu-3dfx/scripts/sign_commit -git=../qemu-3dfx
  patch -p1 -s -i $H/qemu3dfx-g0b-counters.patch          # G0b 계측: [g0b] 초인종 · FIFO · 호스트 시간 (5 초마다 stderr)
  patch -p1 -s -i $H/qemu3dfx-mesa-xvfb-depth.patch       # Mesa PT 호스트: Xvfb 에서 창 깊이 비주얼 (OGL_MATCH_DEFAULT_DEPTH=1)
  cd ..
fi
mkdir -p qbuild; cd qbuild
[ -f build.ninja ] || ../qemu-9.2.2/configure --target-list=i386-softmmu --enable-kvm --enable-sdl --enable-opengl --disable-docs --disable-werror >conf.log
make -j$(nproc) >make.log; cd $W
# 호스트 Glide = qemu-xtra openglide (LGPL) — Xvfb 에서는 창 깊이 비주얼을 고르게 (OGL_MATCH_DEFAULT_DEPTH=1)
if [ ! -f glhost/lib/libglide2x.so ]; then
  patch -d qemu-xtra -p1 -s -i $H/openglide-xvfb-depth.patch; cd qemu-xtra/openglide
  bash ./bootstrap >/dev/null; mkdir -p ../build; cd ../build
  ../openglide/configure --disable-sdl --prefix=$W/glhost >/dev/null; make -j$(nproc) >/dev/null; make install >/dev/null; cd $W
fi
# ★3dfxgl (Q2 MiniGL · Voodoo 1 시절) 은 fbRam 2 / 4 MB 만 안다 — openglide 기본 8 이면 최대 해상도 0 → 창 크기 검사에서 포기
[ -f OpenGLid.ini ] || printf '[Options]\nFrameBufferMemorySize=4\n' > OpenGLid.ini
# 게스트 래퍼 (Win9x · msvcrt mingw)
if [ ! -f qemu-3dfx/wrappers/3dfx/build/glide2x.dll ]; then
  mkdir -p qemu-3dfx/wrappers/3dfx/build; cd qemu-3dfx/wrappers/3dfx/build
  bash ../../../scripts/conf_wrapper >/dev/null; make >/dev/null; cd $W
fi
echo "ok: $W/qbuild/qemu-system-i386 · $W/glhost/lib · $W/qemu-3dfx/wrappers/3dfx/build/*.dll"
