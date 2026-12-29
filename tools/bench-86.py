#!/usr/bin/env python3
# tools/bench-86.py — 86Box 축의 BENCH.COM 국면 시간을 «게스트 시계» 로 읽는다.
#
#   OSA_86BOX_BIN=tools/86box/build-iolog/src/86Box OSA86_IOLOG=1 OSA86_CPU_SPEED=120000000 \
#       tools/86run.sh --config experiments/ini/perf/bench.ini --headless --name bench120
#   tools/bench-86.py build/86session/bench120/86box.stdout
#
# ★벽시계로 읽지 마라 — 86Box 는 실시간 페이싱이 목표치를 못 따라가면 벽시계가 늘어난다
#   (2026-09-20 실측: PPro-120 벽시계 34 s ↔ 게스트 시계 20 s).  게스트 시계(BIOS 틱)는
#   에뮬 사이클로 가므로 «그 시대 실기가 걸릴 시간» 이고, 120↔200 MHz 가 정확히 반비례한다.
# 채널: bench.c 의 tick_stamp() 가 포트 0x80 에 마커(B0|id) 뒤 니블 8개를 C0/E0 번갈아
#   (pclog 의 «같은 줄 반복 접기» 를 피하려고), sink 는 D0/F0 번갈아 보낸다.
import re, sys
# outb(0080, XX): B0|id 마커 → 니블 8개(C/E 번갈아) = 틱, D/F 번갈아 = sink
txt = open(sys.argv[1], 'rb').read().decode('utf-8', 'replace')
vals = [int(m.group(1), 16) for m in re.finditer(r"outb\(0080, ([0-9A-F]{2})\)", txt)]
ph = {}; nib = []; cur = None; sink = None; snib = []
for v in vals:
    hi = v & 0xF0
    if 0xB0 <= v <= 0xB7: cur = v & 0xF; nib = []
    elif hi in (0xC0, 0xE0) and cur is not None:
        nib.append(v & 0xF)
        if len(nib) == 8: ph[cur] = int(''.join('%x' % n for n in nib), 16); cur = None
    elif hi in (0xD0, 0xF0) and 7 in ph:
        snib.append(v & 0xF)
        if len(snib) == 8: sink = int(''.join('%x' % n for n in snib), 16)
names = {1:'movs',2:'bytes',3:'csum',4:'sort',5:'wide',6:'repmov',7:'done'}
tot = 0
for i in range(1, 7):
    if i in ph and i+1 in ph:
        d = ph[i+1] - ph[i]; tot += d
        print(f"  p{i} {names[i]:7s} {d:5d} ticks = {d*0.054925:6.2f} s")
    else: print(f"  p{i} {names[i]:7s} (없음)")
print(f"  ── 합계 {tot} ticks = {tot*0.054925:.2f} s   sink=" + (f"{sink:08x}" if sink is not None else "(없음)"))
