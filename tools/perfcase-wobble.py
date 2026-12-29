#!/usr/bin/env python3
"""tools/perfcase-wobble.py — 판마다 시간이 여러 배 갈리는 시나리오의 «느린 판 vs 빠른 판» 경로 사건 비교

    tools/perfcase-wobble.py <시간 판 디렉터리(축)> [시나리오 ...]

`tools/perfcase-run.sh -s core,link,inval,term` 로 뜬 시간 판 (mem 은 번역 코드를 바꿔 시간을 흔든다 — 안 된다)(국면 경계에서 C 계수기를 찍은 판)을 읽는다.
시나리오마다 판을 시간 순으로 늘어놓고 가설별 계수기를 나란히 본다:
  · 반복 재번역 / 캐시 슬롯 충돌 — core: built · 충돌 · conflict · smc
  · 느린 길로 떨어짐           — link: C 진입(드라이버) · mem: slow %
  · 둘 다 같다                 — 호스트 쪽 배치(번역된 코드·데이터 주소) — JIT_PROF 로 블록 모양을 따로 본다
"""
import glob, os, re, statistics as st, sys

PIT = 1193182.0
RES = re.compile(rb"\[perf\] ([a-z0-9_]+) reps=\d+ pit=([0-9a-f]+)")
BEGIN = re.compile(rb"\[perf\] begin ([a-z0-9_]+)")
KEYS = [
    ("번역", re.compile(r"built=(\d+)")),
    ("C진입(core)", re.compile(r"built=\d+ C진입=(\d+)")),
    ("충돌", re.compile(r"충돌 (\d+) 건")),
    ("conflict", re.compile(r"conflict=(\d+)")),
    ("smc", re.compile(r" smc=(\d+)")),
    ("드라이버 진입", re.compile(r"§link: C 진입 (\d+)")),
    ("블록 종결", re.compile(r"블록 종결 (\d+) 건")),
    ("mem slow%", re.compile(r"\[mem\] .*? slow ([\d.]+)%")),
    ("TLB 비우기 전체", re.compile(r"TLB 비우기: 전체 (\d+)")),
]


def phases(f):
    """판 하나 → {시나리오: (초, [국면 뒤 보고 줄])}"""
    out, cur, n, buf = {}, None, 0, []
    for raw in open(f, "rb").read().split(b"\n"):
        line = raw[raw.find(b"["):] if b"[" in raw else raw
        m = BEGIN.search(line)
        if m: cur, n, buf = m.group(1).decode(), 0, []; continue
        if cur is None: continue
        if line.startswith(b"[perf-phase]"): n += 1; continue
        m = RES.search(line)
        if m: out[cur] = (int(m.group(2), 16) / PIT, buf); cur = None; continue
        if n == 2: buf.append(line.decode("utf-8", "replace"))
    return out


def perf_phase(f):
    """<판>.perf (perf stat -I 250 -x,) + .perf.t0 + .wall → {시나리오: {사건: 초당 수}} — 국면 구간 가운데만 (양끝 0.5 s 버림)."""
    pf, t0f, wf = f + ".perf", f + ".perf.t0", f + ".wall"
    if not (os.path.exists(pf) and os.path.exists(t0f) and os.path.exists(wf)): return {}
    t0 = float(open(t0f).read().strip())
    iv = []                                            # (끝 시각 절대, 사건, 수)
    for l in open(pf, encoding="utf-8", errors="replace"):
        p = l.strip().split(",")
        if len(p) < 4 or not p[0][:1].isdigit(): continue
        try:
            if p[1][:1].isdigit() or p[1].startswith("<"):   # 합친 판: 시각,수,단위,사건
                iv.append((t0 + float(p[0]), p[3], float(p[1])))
            else:                                            # --per-thread: 시각,comm-tid,수,단위,사건
                if p[2].startswith("<"): continue
                iv.append((t0 + float(p[0]), p[1] + "|" + p[4], float(p[2])))
        except ValueError: pass
    beg, out = {}, {}
    for l in open(wf, encoding="utf-8", errors="replace"):
        t, _, rest = l.partition(" ")
        m = re.match(r"\[perf\] begin (\S+)", rest)
        if m: beg[m.group(1)] = float(t); continue
        m = re.match(r"\[perf\] (\S+) reps=", rest)
        if m and m.group(1) in beg:
            b, e = beg[m.group(1)] + 0.5, float(t) - 0.5
            if e - b < 0.5: continue
            acc = {}
            for te, ev, n in iv:
                if b < te <= e: acc[ev] = acc.get(ev, 0.0) + n
            out[m.group(1)] = {k: v / (e - b) for k, v in acc.items()}
    return out


def main():
    d = sys.argv[1]
    want = sys.argv[2:]
    runs = sorted(f for f in glob.glob(os.path.join(d, "time.*.log")) if not f.endswith(".wall"))
    per = {}
    for f in runs:
        for s, (t, lines) in phases(f).items():
            per.setdefault(s, []).append((t, os.path.basename(f), lines))
    for s in (want or sorted(per)):
        v = sorted(per.get(s, []))
        if not v: continue
        ts = [x[0] for x in v]; m = st.median(ts)
        print(f"## {s} — {len(v)} 판 · 중앙값 {m:.2f} s · 최소 {min(ts):.2f} · 최대 {max(ts):.2f}"
              + (" · ⚠ 흔들림" if max(ts) / min(ts) > 1.2 else ""))
        print("| 판 | 초 | " + " | ".join(k for k, _ in KEYS) + " |")
        print("|---|---|" + "---|" * len(KEYS))
        for t, name, lines in v:
            txt = "\n".join(lines)
            cells = []
            for _, rx in KEYS:
                mm = rx.search(txt)
                cells.append(mm.group(1) if mm else "")
            print(f"| {name} | {t:.2f} | " + " | ".join(cells) + " |")
        hw = [(t, name, perf_phase(os.path.join(d, name)).get(s)) for t, name, _ in v]
        if any(h for _, _, h in hw):
            print("\n호스트 계수 (국면 가운데, perf stat -I) — 명령 수가 같고 IPC 가 다르면 «같은 일을 더 오래» = 호스트 쪽 배치:")
            print("| 판 | 초 | 사이클/s (G) | 명령/s (G) | IPC | 분기 실패 /1k 명령 | L1i 미스 /1k 명령 | iTLB 미스 /1k 명령 |")
            print("|---|---|---|---|---|---|---|---|")
            for t, name, h in hw:
                if not h: continue
                if any("|" in k for k in h):                  # 스레드별 — 합계 줄 + 스레드 줄 (사이클 상위 3)
                    tot = {}
                    for k, cnt in h.items(): tot[k.split("|")[1]] = tot.get(k.split("|")[1], 0) + cnt
                    thr = sorted({k.split("|")[0] for k in h}, key=lambda th: -h.get(th + "|cycles", 0))[:3]
                    rows = [("합계", tot)] + [(th, {k.split("|")[1]: cnt for k, cnt in h.items() if k.startswith(th + "|")}) for th in thr]
                else:
                    rows = [("", h)]
                for lab, hh in rows:
                    cy, ins = hh.get("cycles", 0), hh.get("instructions", 0) or 1
                    print(f"| {name} {lab} | {t:.2f} | {cy/1e9:.2f} | {ins/1e9:.2f} | {ins/cy if cy else 0:.2f} | "
                          f"{hh.get('branch-misses',0)/ins*1e3:.2f} | {hh.get('L1-icache-load-misses',0)/ins*1e3:.2f} | {hh.get('iTLB-load-misses',0)/ins*1e3:.3f} |")
                continue
                cy, ins = h.get("cycles", 0), h.get("instructions", 0) or 1
                print(f"| {name} | {t:.2f} | {cy/1e9:.2f} | {ins/1e9:.2f} | {ins/cy if cy else 0:.2f} | "
                      f"{h.get('branch-misses',0)/ins*1e3:.2f} | {h.get('L1-icache-load-misses',0)/ins*1e3:.2f} | {h.get('iTLB-load-misses',0)/ins*1e3:.3f} |")
        # 가장 바쁜 스레드(= vCPU)의 모든 사건을 명령 1k 당으로 — PERF_EVENTS 로 바꾼 사건도 여기 나온다
        evs = sorted({k.split("|")[1] for _, _, h in hw if h for k in h if "|" in k} - {"cycles", "instructions"})
        if evs:
            print("\nvCPU 스레드(사이클 최다) — 사건 / 명령 1k:")
            print("| 판 | 초 | IPC | " + " | ".join(evs) + " |")
            print("|---|---|---|" + "---|" * len(evs))
            for t, name, h in hw:
                if not h or not any("|" in k for k in h): continue
                th = max({k.split("|")[0] for k in h}, key=lambda x: h.get(x + "|cycles", 0))
                ins = h.get(th + "|instructions", 0) or 1; cy = h.get(th + "|cycles", 0) or 1
                print(f"| {name} | {t:.2f} | {ins/cy:.2f} | " + " | ".join(f"{h.get(th + '|' + e, 0)/ins*1e3:.3f}" for e in evs) + " |")
        slots = [l for t, name, lines in v[-1:] for l in lines if "슬롯" in l]
        if slots: print("\n가장 느린 판의 충돌 슬롯:\n" + "\n".join("    " + l for l in slots[:6]))
        print()


if __name__ == "__main__":
    main()
