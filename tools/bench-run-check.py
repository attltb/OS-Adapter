#!/usr/bin/env python3
"""bench-run-check.py — 판 하나가 «믿을 만한가» 를 본다.  캠페인이 판마다 부르고, 실패면 캠페인을 멈춘다 (tools/bench-guard.sh).

  bench-run-check.py dos <판.out> <앱> [--base <예전 결과 폴더> --axis <축 폴더 이름>] [--tol 0.30]
  bench-run-check.py win <판 폴더>     [--base <예전 캠페인 폴더> --axis <축 폴더 이름>] [--tol 0.30]

통과 = 종료 코드 0 · 한 줄 «OK …».  실패 = 1 · 한 줄 «STOP: 이유».
검사:
  dos — 판정 OK · 벽시계/게스트 0.97–1.03 (있을 때) · 점수가 읽힘 (화면 전용 앱 빼고) ·
        --base 가 있으면 같은 축 · 같은 앱의 판정 OK 판 중앙값에서 ±tol 안.
  win — clock.txt 판정 OFF (OFF-forced 포함) · 비율 0.98–1.02 · OUT.TXT 의 단계가 있음 ·
        --base 가 있으면 «예전 판들이 고르던 단계» (최대/최소 ≤ 1.2 · 중앙값 ≥ 50 ms) 만 중앙값 ±tol 안.
        (파일·콘솔 단계처럼 원래 판마다 크게 흔들리는 단계는 기준으로 안 쓴다 — 헛 멈춤 방지.)
12-13: 남은 DOSBox 6 개가 격리 코어를 나눠 써 QEMU 숫자가 절반이 됐는데 판정은 OK 였다 — 기준값 비교가 그걸 잡는다.
"""
import argparse, glob, os, re, statistics as st, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bench_score import score, SCREEN_ONLY

def stop(msg):
    print("STOP: " + msg); sys.exit(1)

def rd(p):
    return open(p, encoding="utf-8", errors="replace").read()

def dos(a):
    t = rd(a.path)
    v = re.search(r"── 판정: (\S+)", t)
    if not v: stop(f"판정 줄 없음 ({a.path}) — 마지막 줄: {t.strip().splitlines()[-1][:120] if t.strip() else '(빈 파일)'}")
    if v.group(1) != "OK": stop(f"판정 {v.group(1)} ({a.path})")
    r = re.search(r"ratio=([\d.]+)", t)
    if r and not 0.97 <= float(r.group(1)) <= 1.03: stop(f"벽시계/게스트 {r.group(1)} (0.97–1.03 밖)")
    # 코어 묶기 (12-14): 대조 축 판의 pin.log — 격리 코어 위 스레드는 실행 스레드 하나뿐이어야 한다 (DOSBox 는 감시가 끝까지 돌았어야 한다)
    pin = a.path[:-4] + ".pin.log" if a.path.endswith(".out") else ""
    if pin and os.path.exists(pin):
        pt = rd(pin)
        iso = rd("/sys/devices/system/cpu/nohz_full").strip() if os.path.exists("/sys/devices/system/cpu/nohz_full") else ""
        iso = re.split(r"[,-]", iso)[0] if iso and iso != "(null)" else ""
        if iso:
            on = [ln for ln in pt.splitlines() if re.match(r"\[pin-emu\] tid ", ln) and ln.split()[-1] == iso]
            if len(on) != 1: stop(f"격리 코어 {iso} 위 스레드 {len(on)} 개 (1 이어야) — {pin}")
            if "[dosbox]" in t and "감시 끝" not in pt: stop(f"DOSBox 코어 감시가 끝까지 안 돌았다 — {pin}")
    s = score(a.app, t, a.path)
    if s is None and a.app not in SCREEN_ONLY: stop(f"점수를 못 읽음 ({a.app})")
    msg = f"OK {a.app} 점수 {s}" + (f" · 비율 {r.group(1)}" if r else "")
    if a.base and s is not None:
        vals = []
        for p in glob.glob(os.path.join(a.base, a.axis, f"{a.app}.*.out")):
            bt = rd(p)
            bv = re.search(r"── 판정: (\S+)", bt)
            if bv and bv.group(1) == "OK":
                x = score(a.app, bt, p)
                if x is not None: vals.append(x)
        if vals:
            m = st.median(vals); d = s / m - 1
            if abs(d) > a.tol: stop(f"{a.app} 점수 {s} — 기준 중앙값 {m:.1f} 에서 {d:+.0%} (허용 ±{a.tol:.0%} · 기준 {a.base}/{a.axis})")
            msg += f" · 기준 {m:.1f} 대비 {d:+.1%}"
    print(msg)

def steps(out_txt):
    d, seen = {}, {}
    for ln in rd(out_txt).replace("\r", "").splitlines():
        m = re.match(r"\d+\s+(\S+)\s+(.*)", ln)
        if not m or m.group(1) in ("log", "bg", "poweroff", "marker"): continue
        name = m.group(1); seen[name] = seen.get(name, 0) + 1
        for k, v in re.findall(r"(\w+)=(-?[\d.]+)", m.group(2)):
            if k in ("rc", "t") or float(v) < 0: continue
            d[(f"{name}#{seen[name]}", k)] = float(v)
    return d

def win(a):
    c = os.path.join(a.path, "clock.txt")
    if not os.path.exists(c): stop(f"clock.txt 없음 ({a.path}) — 판이 끝나지 않았다")
    t = rd(c)
    v = re.search(r"verdict=(\S+)", t)
    if not v or not v.group(1).startswith("OFF"): stop(f"판정 {v.group(1) if v else '?'} ({a.path})")
    r = re.search(r"ratio\(host/guest\)=([\d.]+)", t)
    g = re.search(r"clock guest=([\d.]+)s", t)
    # ★끝 표식이 없으면 (clock n/a) 시나리오가 끝까지 못 간 판이다 — 12-13 Win98 JIT r1: 복사 뒤 1 시간 멈춤 · 단계 32 까지만 · «OK» 로 통과됐었다
    if "clock n/a" in t or not r: stop(f"시계 검증 못 함 (끝 표식 없음 — 시나리오가 끝까지 안 갔다): {t.splitlines()[1][:120] if len(t.splitlines()) > 1 else t[:120]}")
    # 호스트 쪽 표식 감지가 ±0.7 s — 짧은 구간 (탐침 시나리오 · 수 초) 에선 비율이 뜻이 없다.  캠페인 시나리오는 94 s 이상 (12-09 · 12-13 실측).
    if r and g and float(g.group(1)) < 60: r = None
    if r and not 0.98 <= float(r.group(1)) <= 1.02: stop(f"벽시계/게스트 {r.group(1)} (0.98–1.02 밖)")
    o = os.path.join(a.path, "OUT.TXT")
    if not os.path.exists(o): stop("OUT.TXT 없음")
    cur = steps(o)
    if not cur: stop("OUT.TXT 에 단계 결과가 없음")
    msg = f"OK {v.group(1)} · 비율 {r.group(1) if r else '?'} · 단계 {len(cur)}"
    if a.base:
        runs = [steps(p) for p in glob.glob(os.path.join(a.base, a.axis, "r*", "OUT.TXT"))]
        bad, used = [], 0
        for key, x in cur.items():
            b = [rr[key] for rr in runs if key in rr]
            if len(b) < 2 or min(b) <= 0: continue
            m = st.median(b)
            if max(b) / min(b) > 1.2 or m < 50: continue
            used += 1; d = x / m - 1
            if abs(d) > a.tol: bad.append(f"{key[0]} {key[1]} {x:.0f} ↔ {m:.0f} ({d:+.0%})")
        if bad: stop(f"기준에서 ±{a.tol:.0%} 밖 {len(bad)}/{used} 단계: " + " · ".join(bad[:6]))
        msg += f" · 기준 대조 {used} 단계 통과"
    print(msg)

ap = argparse.ArgumentParser()
ap.add_argument("kind", choices=["dos", "win"]); ap.add_argument("path"); ap.add_argument("app", nargs="?")
ap.add_argument("--base"); ap.add_argument("--axis"); ap.add_argument("--tol", type=float, default=0.30)
a = ap.parse_args()
if a.base and not a.axis: ap.error("--base 에는 --axis 가 필요")
(dos if a.kind == "dos" else win)(a)
