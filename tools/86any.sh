#!/bin/bash
# tools/86any.sh — 86Box 를 «임의 기계» 로 띄우는 세션 (86run.sh 는 오라클 섀시 p65up5_cpknd 고정이다)
#
#   tools/86any.sh <dir> start <machine> <gfx> <disk|-> [C H S]   # 새 CMOS · PS/2 마우스 · SB16 · RAM 128 MB · 플로피 A: 3.5" (빈)
#   FDD=<floppy.img> tools/86any.sh … start …                     # 플로피 A: 에 이미지를 꽂는다
#   tools/86any.sh <dir> key <keysym…>   |   type <text>   |   shot   |   stop
#
#   machine = 86Box internal_name (src/machine/machine_table.c) · gfx = internal | cl_gd5446_migrated_pci | vga …
#   새 CMOS 라 첫 POST 에 BIOS 마다 다른 경고가 뜬다 (F1 = 설정 진입인 BIOS 가 많다 — ESC 를 먼저 시도).
#   쓰임 (2026-10-22): BIOS 메모리 배치 실측 (tools/tests/device/bioslay.c) · QTETRIS MCB 깨짐을 AP440FX 실 BIOS 에서 재현.
D=$1; cmd=$2; shift 2; ROOT="$(cd "$(dirname "$0")/.." && pwd)"
case $cmd in
start) M=$1 G=$2 DISK=$3 C=$4 H=$5 SP=$6
  BOX=$("$ROOT/tools/osa-tool.sh" 86box) || exit 2
  rm -rf "$D"; mkdir -p "$D/vm"
  cat > "$D/vm/86box.cfg" <<CFG
[General]
uuid = b9a635c2-0eab-5364-957f-22a5cf7c8e3c

[Machine]
machine = $M
mem_size = 131072
cpu_use_dynarec = 1

[Input devices]
mouse_type = ps2

[Video]
gfxcard = $G

[Sound]
sndcard = sb16

[Storage controllers]
hdc_1 = internal
CFG
  if [ "$DISK" != - ]; then cat >> "$D/vm/86box.cfg" <<CFG

[Hard disks]
hdd_01_fn = $DISK
hdd_01_ide_channel = 0:0
hdd_01_parameters = $SP, $H, $C, 0, ide
CFG
  fi
  cat >> "$D/vm/86box.cfg" <<CFG

[Floppy and CD-ROM drives]
fdd_01_type = 35_2hd
${FDD:+fdd_01_fn = $FDD}
CFG
  DNUM=""; for n in $(seq 120 160); do l=/tmp/.X${n}-lock; if [ -e $l ]; then o=$(tr -d ' ' < $l 2>/dev/null); [ -n "$o" ] && kill -0 $o 2>/dev/null && continue; rm -f $l /tmp/.X11-unix/X$n; fi; DNUM=$n; break; done
  setsid Xvfb :$DNUM -screen 0 1280x1024x24 -nolisten tcp >/dev/null 2>&1 & echo $! > $D/xvfb.pid; echo $DNUM > $D/dnum
  for _ in $(seq 1 100); do [ -e /tmp/.X${DNUM}-lock ] && break; sleep 0.05; done
  mkfifo "$D/mon"; setsid bash -c "exec sleep infinity > '$D/mon'" </dev/null >/dev/null 2>&1 & echo $! > $D/hold.pid
  setsid env DISPLAY=:$DNUM SDL_AUDIODRIVER=dummy "$BOX" -P "$D/vm" -R $ROOT/tools/86box/roms --noconfirm <"$D/mon" >"$D/86box.log" 2>&1 & echo $! > $D/box.pid
  echo "started :$DNUM";;
key|type) DN=$(cat $D/dnum); W=$(DISPLAY=:$DN xdotool search --name 86Box 2>/dev/null | head -1); [ -n "$W" ] && DISPLAY=:$DN xdotool windowfocus $W 2>/dev/null
  if [ $cmd = key ]; then DISPLAY=:$DN xdotool key --delay 120 --clearmodifiers "$@"; else DISPLAY=:$DN xdotool type --delay 120 --clearmodifiers "$*"; fi;;
shot) timeout 5 sh -c "printf 'screenshot\n' > '$D/mon'"; sleep 1.5; ls -t $D/vm/screenshots/* 2>/dev/null | head -1;;
stop) kill $(cat $D/box.pid) 2>/dev/null; sleep 1; kill -9 $(cat $D/box.pid) $(cat $D/hold.pid) $(cat $D/xvfb.pid) 2>/dev/null; DN=$(cat $D/dnum); rm -f /tmp/.X${DN}-lock /tmp/.X11-unix/X$DN; echo stopped;;
esac
