#!/usr/bin/env python3
"""컷이 골든 타이틀에 대해 «얼마나 돌아가 있나»:  <파일> <상관피크> <이동량>

★왜 픽셀 비교를 버렸나: 「골든과 다른 픽셀 %」는 **색이 바뀌어도** 커진다.  실측으로
`307fda86 vga(dac): 6→8비트 확장을 오라클 곡선으로` 가 37.77% 를 냈고(화면은 멀쩡하다),
BAD 기준 30% 를 넘겨 이분이 거기서 멈췄다 — 색 변경을 감김으로 오판한 것이다.

★대신 **순환 상호상관**을 쓴다.  화면이 시작주소 어긋남으로 감기면 그림은 원본의
라스터 순환 이동이다.  그레이스케일을 평균 0·분산 1 로 정규화하고 FFT 로 순환 상관을
내면, 피크의 «위치» 가 이동량이고 «높이» 가 같은 그림인지를 말한다.  색 곡선이 바뀌어도
(단조 재사상) 피크 위치는 안 움직인다 = 위치에 민감하고 색에 둔감하다.

판정:  피크가 낮다 → 타이틀이 아님(국면 밖).   피크 높고 이동량 0 → 제자리(GOOD).
       피크 높고 이동량 ≠ 0 → 감김(BAD).
"""
import sys
import numpy as np
from PIL import Image

def norm(p):
    a = np.asarray(Image.open(p).convert("L"), dtype=np.float64).ravel()
    a -= a.mean()
    s = a.std()
    return a / (s if s else 1.0)

def load(p):
    im = Image.open(p)
    return im.size

g = norm(sys.argv[1]); G = np.fft.rfft(g); n = g.size
for p in sys.argv[2:]:
    if load(p) != (800, 600):
        print(f"{p} - -"); continue
    a = norm(p)
    c = np.fft.irfft(np.fft.rfft(a) * np.conj(G), n) / n
    k = int(np.argmax(c))
    print(f"{p} {c[k]:.3f} {k if k <= n//2 else k-n}")
