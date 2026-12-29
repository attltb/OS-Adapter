#!/usr/bin/env python3
"""SpeedSys 4.78 결과 화면(HDD 시험 뒤)에서 수치를 읽는다.

    tools/speedsys-score.py <결과화면.png>          → key=value 줄
    tools/speedsys-score.py <결과화면.png> --json

SpeedSys 는 점수를 전부 그래픽 화면(640×480, 16색)에만 그린다.  OCR 이 아니다: 글꼴이 5×7 고정
비트맵이고 필드마다 자리·글자색이 고정이라, 그 색의 빈 열로 글자를 나누면 글자마다 정확한 비트맵이
나온다 — 아래 표와 대조한다.  모르는 글자(단위 ms·KB/s 같은 영문)는 구분자로 보고 숫자만 모은다.

★표의 글자는 실제 화면에서 뜬 것만 넣었다(2026-09-25, 우리 축 실 BIOS 결과 화면을 눈으로 읽어 이름
붙임: CPU 87.98 · HDD 3301.65 · 탐색 1.13/1.99 · 선형 검증 218384 · 접근 2.26).  비트맵은 위아래 빈
줄을 잘라 비교한다(필드마다 세로 자리가 다르다).  표에 없는 모양은 구분자가 되므로, 숫자가 깨지면
그 항목이 비거나(값 없음 → 종료 코드 1) 짧게 읽힌다 — 짐작으로 채우지 않는다.  새 화면에서 값이
이상하면 tools/ 의 그 필드를 비트맵으로 찍어 표를 늘린다.
"""
import json, re, sys
from PIL import Image

GLYPHS = {
    "0": (".###.", "#...#", "#..##", "#.#.#", "##..#", "#...#", ".###."),
    "1": (".#.", "##.", ".#.", ".#.", ".#.", ".#.", "###"),
    "2": (".###.", "#...#", "....#", "..##.", ".#...", "#....", "#####"),
    "3": (".###.", "#...#", "....#", ".###.", "....#", "#...#", ".###."),
    "4": ("...#.", "..##.", ".#.#.", "#..#.", "#####", "...#.", "...#."),
    "5": ("#####", "#....", "#....", "####.", "....#", "#...#", ".###."),
    "6": ("..##.", ".#...", "#....", "####.", "#...#", "#...#", ".###."),
    "7": ("#####", "....#", "...#.", "..#..", ".#...", ".#...", ".#..."),
    "8": (".###.", "#...#", "#...#", ".###.", "#...#", "#...#", ".###."),
    "9": (".###.", "#...#", "#...#", ".####", "....#", "...#.", ".##.."),
    ".": ("##", "##"),
    "/": ("....#", "...#.", "..#..", ".#...", "#...."),
}
LOOKUP = {v: k for k, v in GLYPHS.items()}

W, B, R, M, G, BL, BR, Y = ((255, 255, 255), (0, 0, 0), (255, 85, 85), (255, 85, 255),
                            (0, 170, 0), (85, 85, 255), (170, 85, 0), (255, 255, 85))
# 이름: (x0, x1, y0, 높이, 글자색, 몇 번째 숫자)
FIELDS = {
    "cpu":            (10, 70, 318, 12, W, 0),
    "hdd":            (8, 70, 420, 12, W, 0),
    "vesa_kbs":       (18, 300, 88, 8, W, 1),
    "seek_avg_ms":    (470, 600, 32, 8, R, 0),
    "seek_max_ms":    (470, 600, 32, 8, R, 1),
    "seek_random_ms": (470, 600, 40, 8, M, 0),
    "seek_track_ms":  (470, 600, 48, 8, G, 0),
    "access_ms":      (470, 600, 56, 8, BL, 0),
    "read_buf_kbs":   (470, 600, 64, 8, M, 0),
    "verify_kbs":     (470, 600, 72, 8, BR, 0),
    "read_lin_kbs":   (470, 600, 80, 8, Y, 0),
}

def trim(bm):
    rows = list(bm)
    while rows and "#" not in rows[0]: rows.pop(0)
    while rows and "#" not in rows[-1]: rows.pop()
    return tuple(rows)

def decode(im, x0, x1, y0, h, col):
    on = lambda x, y: im.getpixel((x, y)) == col
    cols = [x for x in range(x0, x1) if any(on(x, y) for y in range(y0, y0 + h))]
    groups, cur = [], []
    for x in cols:
        if cur and x - cur[-1] > 1: groups.append(cur); cur = []
        cur.append(x)
    if cur: groups.append(cur)
    # 틈의 폭으로 단어를 나누지 않는다 — '.' 뒤의 '1' 은 글자 자체의 왼쪽 여백 때문에 단위 앞의
    # 빈칸만큼 벌어진다.  숫자 사이에는 늘 영문(단위)이나 '/' 가 끼므로 그것이 구분자다.
    out = ""
    for g in groups:
        bm = trim(tuple("".join("#" if on(x, y) else "." for x in range(g[0], g[-1] + 1))
                        for y in range(y0, y0 + h)))
        out += LOOKUP.get(bm, " ")
    return out

def read(path):
    im = Image.open(path).convert("RGB")
    if im.size != (640, 480):
        im = im.resize((640, 480), Image.NEAREST)
    res = {}
    for name, (x0, x1, y0, h, col, idx) in FIELDS.items():
        nums = re.findall(r"\d+(?:\.\d+)?", decode(im, x0, x1, y0, h, col))
        res[name] = float(nums[idx]) if len(nums) > idx else None
    return res

if __name__ == "__main__":
    r = read(sys.argv[1])
    if "--json" in sys.argv:
        print(json.dumps(r))
    else:
        for k, v in r.items():
            print(f"{k}={'' if v is None else v}")
    sys.exit(0 if all(v is not None for v in r.values()) else 1)
