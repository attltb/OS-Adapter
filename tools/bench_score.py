"""bench_score.py — DOS 벤치 앱 결과에서 점수를 읽는다 (tools/bench-suite.sh 표 · tools/bench-run-check.py 가 같이 쓴다).

score(app, txt, out_path) → float 또는 None.  3DBench 는 점수가 결과 화면에만 있어 <out>-result.png 를 해독한다.
SCREEN_ONLY = 점수가 화면에만 남고 숫자로 안 읽히는 앱 (표엔 화면 링크) — 점수 없음이 실패가 아니다.
"""
import os, re, subprocess

SCREEN_ONLY = {"topbench", "speedsys", "chrisb"}   # chrisb: 점수는 결과 화면 (BENCH-COMPARISON «#3 화면»)

def score(app, txt, out_path=None):
    m = None
    if app in ("dhry", "dhryL", "dhryXL"):  m = re.search(r"Dhrystones per Second:\s*([\d.]+)", txt)
    if app in ("whet", "whetL"):  m = re.search(r"Whetstones:\s*([\d.]+) MIPS", txt)
    if app == "pcpb":  m = re.search(r"Framerate.*?:\s*([\d.]+) fps", txt)
    if app in ("quake", "quaked2", "quaked3"): m = re.search(r"(\d+) frames\s+([\d.]+) seconds\s+([\d.]+) fps", txt)
    if app == "chrisb": m = re.search(r"([\d.]+)\s*fps", txt, re.I) or re.search(r"[Ff]rames per second\D*([\d.]+)", txt)
    if app in ("doom2", "doom2d1", "doom2d2", "heretic"):
        d = re.search(r"timed (\d+) gametics in (\d+) realtics", txt)
        return round(int(d.group(1)) * 35 / int(d.group(2)), 1) if d else None
    if app == "3dbench" and out_path:
        png = out_path[:-4] + "-result.png"
        if os.path.exists(png):
            here = os.path.dirname(os.path.abspath(__file__))
            p = subprocess.run([os.path.join(here, "3dbench-score.py"), png], capture_output=True, text=True)
            if p.returncode == 0:
                try: return float(p.stdout.strip())
                except ValueError: return None
        return None
    if not m: return None
    return float(m.group(3) if app in ("quake", "quaked2", "quaked3") else m.group(1))
