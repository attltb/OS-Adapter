#!/usr/bin/env python3
"""tb-series.py — TopBench «연속 점수» 화면 시간열의 점수를 읽고 중앙값을 낸다.

  tools/tb-series.py <png...>            # 한 판의 시간열 (bench-app `series` 단계: <앱>.<판>-sNN.png)
  tools/tb-series.py --self-test         # 본보기 화면을 다시 읽어 사람이 읽은 값과 맞는지

★왜: DOSBox (cpu_cycles=max) 는 «한 판 안» 에서 반복마다 점수가 1 000 ~ 9 000 을 오간다 (12-11 · 2 초 간격 32 장).
  판 끝 한 장은 그 수열에서 아무거나 집은 것이라, 축 대조는 반복들의 중앙값으로 한다 (docs/cpu/BENCH-COMPARISON.md J2).
★읽는 법: 텍스트 모드 화면은 80×25 글자 칸이다 (칸 = 폭/80 × 높이/25 — 우리 720×400 · DOSBox 1600×1200 둘 다).
  점수 줄 = 글자가 있는 마지막 줄 · 점수는 47 번째 칸부터 («Iteration #XXXX This system's TOPBENCH Score: »).
  칸을 9×16 으로 줄여 이진화하고, 축 (화면 크기) 별 본보기 숫자와 해밍 거리로 맞댄다.  본보기 = 사람이 읽은 결과 화면.
  본보기와 멀면 '?' — 그 장은 버린다 (커서 칸 · 화면 바뀌는 중).
"""
import os, sys, statistics
from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BR = os.path.join(ROOT, "bench-results")
# (화면, 칸, 글자열) — 사람이 결과 화면을 직접 읽은 값 (2026-12-11)
LABELS = [
    ("20261211-j2x/ours-JIT_ONLY/topbench.1-result.png", 46, "2462"),
    ("20261211-j2x/ours-JIT_ONLY/topbench.3-result.png", 46, "2438"),
    ("20261211-j2f/ours-JIT_ONLY/topbench.1-result.png", 46, "1807"),
    ("20261211-j2d/ours-JIT_ONLY/topbench.1-result.png", 46, "1159"),
    ("20261211-j2fix/ours-JIT_ONLY/topbench.1-result.png", 46, "829"),
    ("20261211-j2c/ours-JIT_ONLY/topbench.2-result.png", 46, "865"),
    ("20261211-j2x/dosbox/topbench.1-result.png", 46, "2074"),
    ("20261211-j2x/dosbox/topbench.2-result.png", 46, "1050"),
    ("20261211-j2x/dosbox/topbench.3-result.png", 46, "7333"),
    ("20261211-dbxvar/r1/dosbox/topbench.1-result.png", 46, "1577"),
    ("20261211-dbxvar/r2/dosbox/topbench.1-result.png", 46, "6645"),
    ("20261211-dbxvar/r2/dosbox/topbench.1-result.png", 11, "01A8"),
    ("20261211-dbxvar/r3/dosbox/topbench.1-result.png", 46, "7319"),
]
GW, GH = 9, 16
MAXD = 12            # 해밍 거리 한도 (117 픽셀 중)


def cells(im):
    im = im.convert("L")
    W, H = im.size
    cw, ch = W / 80.0, H / 25.0
    px = im.load()
    row = None
    for r in range(24, -1, -1):                      # 글자가 있는 마지막 줄
        y0, y1 = int(r * ch), int((r + 1) * ch)
        if any(px[x, y] > 100 for y in range(y0, y1, 2) for x in range(0, int(60 * cw), 2)):
            row = r; break
    return im, cw, ch, row


def glyph(im, cw, ch, row, col):
    x0, y0 = int(col * cw), int(row * ch)
    c = im.crop((x0, y0, int(x0 + cw), int(y0 + ch))).resize((GW, GH), Image.BOX)
    # ★아래 3 줄은 뺀다 — 커서 밑줄이 숫자 칸에 겹친다 (TopBench 가 점수를 다시 쓰는 동안 커서가 그 칸 밑에 있다: «9436» 의 3)
    return tuple(1 if v > 100 else 0 for v in list(c.getdata())[:GW * (GH - 3)])


def cursor(im, cw, ch, row, col):
    """커서 밑줄 — 칸 아래 3 줄 (숫자 글리프엔 없다) 에 밝은 점이 폭의 반 넘게."""
    x0, y0 = int(col * cw), int(row * ch)
    c = im.crop((x0, y0, int(x0 + cw), int(y0 + ch))).resize((GW, GH), Image.BOX)
    d = list(c.getdata())[GW * (GH - 3):]
    return sum(1 for v in d if v > 100) >= GW * 3 // 2


def load_templates():
    t = {}                                            # 크기 → [(비트, 글자)]
    for path, col, text in LABELS:
        p = os.path.join(BR, path)
        if not os.path.exists(p): continue
        im, cw, ch, row = cells(Image.open(p))
        for i, chr_ in enumerate(text):
            if chr_.isdigit():
                t.setdefault(im.size, []).append((glyph(im, cw, ch, row, col + i), chr_))
    return t


def read_score(path, T):
    im, cw, ch, row = cells(Image.open(path))
    tl = T.get(im.size)
    if not tl or row is None: return None, False
    out = ""; seen = False
    for col in range(46, 52):
        if cursor(im, cw, ch, row, col): seen = True; break        # ★커서 칸 = 방금 쓴 점수의 바로 뒤 — 그 칸 숫자는 예전 (더 긴) 점수의 찌꺼기 (12-14 «974» + «3»)
        g = glyph(im, cw, ch, row, col)
        if not any(g): break                          # 빈 칸 = 끝
        d, c = min((sum(a != b for a, b in zip(g, tg)), c) for tg, c in tl)
        if d > MAXD: break                            # 커서 · 숫자 아님 = 끝
        out += c
    return (int(out) if out else None), seen


def main(a):
    T = load_templates()
    if a and a[0] == "--self-test":
        bad = 0
        for path, col, text in LABELS:
            if col != 46: continue
            v, _ = read_score(os.path.join(BR, path), T)
            ok = v == int(text); bad += not ok
            print(f"{'ok ' if ok else 'BAD'} {text:>5} → {v}  {path}")
        return 1 if bad else 0
    vals, sure = [], []
    for p in a:
        v, seen = read_score(p, T)
        print(f"{os.path.basename(p)} {v if v is not None else '?'}{' (커서)' if seen else ''}")
        if v is not None:
            vals.append(v)
            if seen: sure.append(v)
    # ★커서가 꺼진 장은 점수 끝을 모른다 (짧아진 점수 뒤의 찌꺼기 숫자를 못 가림) — 커서가 보인 장이 5 장 이상이면 그것만 쓴다
    use, how = (sure, "커서 보인 장만") if len(sure) >= 5 else (vals, "모든 장")
    if use:
        print(f"n {len(use)}/{len(a)} ({how}) · 중앙 {statistics.median(use):.0f} · 최소 {min(use)} · 최대 {max(use)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
