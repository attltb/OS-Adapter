#!/usr/bin/env python3
"""chrisb-score.py <결과 화면.png...> — Chris's Bench 결과 화면 («...Bench Score of X» · «That is Y frames per second») 을 읽는다.
  숫자 본보기는 tools/tb-series.py 와 같은 것 (사람이 읽은 TopBench 화면 · 축별 화면 크기).  '.' 은 칸 아래쪽에만 점이 있는 칸.
  점수 = 'Score of ' 뒤 (48 번째 칸부터) · fps = 'That is ' 뒤 (8 번째 칸부터) — 그 두 줄은 화면에서 '그 자리에 숫자가 읽히는' 줄로 찾는다.
"""
import os, sys, importlib.util
spec = importlib.util.spec_from_file_location("tb", os.path.join(os.path.dirname(os.path.abspath(__file__)), "tb-series.py"))
tb = importlib.util.module_from_spec(spec); spec.loader.exec_module(tb)
from PIL import Image

def read_at(im, cw, ch, T, row, col):
    out = ""
    for c in range(col, col + 9):
        x0, y0 = int(c * cw), int(row * ch)
        cell = im.crop((x0, y0, int(x0 + cw), int(y0 + ch))).resize((tb.GW, tb.GH), Image.BOX)
        px = [1 if v > 100 else 0 for v in cell.getdata()]
        if not any(px): break
        top = sum(px[:tb.GW * 10])
        if top == 0 and sum(px) <= 12: out += "."; continue
        g = tuple(px[:tb.GW * (tb.GH - 3)])
        d, ch_ = min((sum(a != b for a, b in zip(g, tg)), cc) for tg, cc in T)
        if d > tb.MAXD: break
        out += ch_
    try: return float(out) if out and out[0] != "." else None
    except ValueError: return None

def read(path, T):
    im = Image.open(path).convert("L"); W, H = im.size; cw, ch = W / 80.0, H / 25.0
    tl = T.get(im.size)
    if not tl: return None, None
    sc = fps = None
    for r in range(25):
        if sc is None:
            v = read_at(im, cw, ch, tl, r, 48)
            if v is not None and r + 1 < 25:
                f = read_at(im, cw, ch, tl, r + 1, 8)
                if f is not None: sc, fps = v, f
    return sc, fps

if __name__ == "__main__":
    T = tb.load_templates()
    for p in sys.argv[1:]:
        s, f = read(p, T)
        print(f"{p} {s if s is not None else '?'} {f if f is not None else '?'}")
