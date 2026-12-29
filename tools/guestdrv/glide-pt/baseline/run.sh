#!/bin/bash
# run.sh <work-dir> <win98.img> [qemu 인자…] — Xvfb :77 위에서 기준선 QEMU.  모니터 = /tmp/osa-g0-mon.sock
#   ★Win98 마스터 (우리 VMM 설치) 는 우리 SeaBIOS 포크로 띄운다 — QEMU 동봉 SeaBIOS 1.16.3 은 Win98 이 PnP BIOS 를
#     못 찾아 (Code 24) PCI 버스 자체가 없다.  -display sdl 만 (qemu-3dfx 는 gl=on 과 충돌).
W=$(readlink -f "$1"); IMG=$(readlink -f "$2"); shift 2; R=$(cd $(dirname $0)/../../../.. && pwd)
pgrep -x Xvfb >/dev/null || { Xvfb :77 -screen 0 1280x1024x24 +extension GLX -extension MIT-SHM >$W/xvfb.log 2>&1 & sleep 1; }
cd $W; export DISPLAY=:77 LD_LIBRARY_PATH=$W/glhost/lib OGL_MATCH_DEFAULT_DEPTH=1
exec $W/qbuild/qemu-system-i386 -M pc,accel=kvm -cpu pentium2 -m 128 -vga cirrus -bios $R/third_party/seabios/out/bios.bin \
  -drive file=$IMG,format=raw,if=ide,index=0 -display sdl -monitor unix:/tmp/osa-g0-mon.sock,server,nowait \
  -rtc base=localtime -nic none "$@" >$W/qemu.log 2>&1
