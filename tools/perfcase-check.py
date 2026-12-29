#!/usr/bin/env python3
"""tools/perfcase-check.py — 성능 케이스 라운드 한 모드의 «판이 유효한가» 검사 (docs/cpu/DESIGN-PERF-CASES.md §5)

    tools/perfcase-check.py <모드 디렉터리> [--mode real|v86|pm32|pm32pg]

<모드 디렉터리> 아래 time/<축>/time.*.log(+.wall) · count/ours/count.*.log 를 본다.  markdown 을 표준출력으로, 결함이
있으면 종료 코드 1.

검사:
  · 국면 수 — 판마다 같은가 (한 판이라도 모자라면 그 판은 부팅·실행 실패)
  · CPU 모드 — PERFP 첫 줄 `[perf] cpu cr0=` 의 PG 비트가 모드와 맞는가, 두 축이 같은가 (pm32 = 0, pm32pg·pm32vcpi = 1)
  · 게스트 시간 = 벽시계 (우리 축) — 국면마다 벽시계 도착 차 ÷ PIT 시간, 0.2 s 폴링이라 4 s 국면에서 ±5 % 가 해상도
  · 흔들림 — 같은 시나리오의 판이 중앙값에서 20 % 넘게 벗어나면 기록한다 (결함이 아니라 «조사할 현상» 목록)
  · 빈도 판 결정성 — 두 판의 케이스 수 차이 (IRQ0 몫 수백 명령 = 수십 ppm 은 정상, 1000 ppm 넘으면 표시)
"""
import argparse, glob, os, re, statistics as st, sys

RES = re.compile(rb"\[perf\] ([a-z0-9_]+) reps=\d+ pit=([0-9a-f]+)")
CPU = re.compile(rb"\[perf\] cpu cs=([0-9a-f]+) cr0=([0-9a-f]+)")
PIT = 1193182.0


def runs(d, pat):
    return sorted(f for f in glob.glob(os.path.join(d, pat)) if not f.endswith(".wall"))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--mode", default="")
    a = ap.parse_args()
    bad = []
    out = [f"### 검사 — `{a.dir}`\n"]

    # 국면 수 · CPU 모드 · 흔들림
    tdirs = sorted(d for d in glob.glob(os.path.join(a.dir, "time", "*")) if os.path.isdir(d))
    cr0s = {}
    for td in tdirs:
        ax = os.path.basename(td)
        per, nph = {}, []
        for f in runs(td, "time.*.log"):
            b = open(f, "rb").read()
            ph = RES.findall(b)
            nph.append(len(ph))
            for nm, pit in ph: per.setdefault(nm.decode(), []).append(int(pit, 16) / PIT)
            for cs, cr0 in CPU.findall(b): cr0s.setdefault(ax, set()).add(int(cr0, 16))
        if nph and min(nph) != max(nph):
            bad.append(f"{ax}: 판마다 국면 수가 다르다 {nph}")
        out.append(f"- {ax}: 판 {len(nph)} · 국면 {nph}")
        wob = []
        for nm, v in per.items():
            m = st.median(v)
            far = [x for x in v if abs(x - m) / m > 0.2]
            if far: wob.append(f"{nm} {'/'.join(f'{x:.2f}' for x in v)} s")
        if wob: out.append(f"  - ⚠ 흔들림 (중앙값 ±20 % 밖): " + " · ".join(wob))
        # 게스트 = 벽시계 (도착 시각이 있는 축만)
        ratios = []
        for f in runs(td, "time.*.log"):
            w = f + ".wall"
            if not os.path.exists(w): continue
            lines = open(w, encoding="utf-8", errors="replace").read().splitlines()
            if len(lines) < 3: continue           # DOSBox: 프로세스 전체 두 줄뿐
            beg = {}
            for l in lines:
                t, _, rest = l.partition(" ")
                m = re.match(r"\[perf\] begin (\S+)", rest)
                if m: beg[m.group(1)] = float(t); continue
                m = re.match(r"\[perf\] (\S+) reps=\d+ pit=([0-9a-f]+)", rest)
                if m and m.group(1) in beg:
                    g = int(m.group(2), 16) / PIT
                    if g > 1.0: ratios.append((float(t) - beg[m.group(1)]) / g)
        if ratios:
            lo, hi = min(ratios), max(ratios)
            out.append(f"  - 벽시계/게스트 {lo:.3f}~{hi:.3f} (국면 {len(ratios)})")
            if lo < 0.85 or hi > 1.15: bad.append(f"{ax}: 벽시계/게스트 {lo:.3f}~{hi:.3f} — 게스트 시간이 벽시계가 아니다")
    if cr0s:
        pg = {ax: sorted({(c >> 31) & 1 for c in v}) for ax, v in cr0s.items()}
        out.append(f"- CR0: " + " · ".join(f"{ax} {' '.join(hex(c) for c in sorted(v))} (PG={pg[ax]})" for ax, v in cr0s.items()))
        want = {"pm32": 0, "pm32pg": 1, "pm32vcpi": 1}.get(a.mode[:-2] if a.mode.endswith("nf") else a.mode)
        for ax, p in pg.items():
            if len(p) != 1: bad.append(f"{ax}: 판마다 PG 가 다르다 {p}")
            elif want is not None and p[0] != want: bad.append(f"{ax}: PG={p[0]} — {a.mode} 는 PG={want} 여야 한다")
        if len({tuple(p) for p in pg.values()}) > 1: bad.append(f"두 축의 페이징이 다르다 {pg}")

    # 빈도 판 결정성
    cf = runs(os.path.join(a.dir, "count", "ours"), "count.*.log")
    if len(cf) >= 2:
        fam = re.compile(rb"\[fam\] (\S+) (.+) (\d+) \d+\.\d+%$")
        def per_phase(f):
            res, cur, n = {}, None, 0
            for line in open(f, "rb").read().split(b"\n"):
                line = line[line.find(b"["):] if b"[" in line else line
                m = re.match(rb"\[perf\] begin (\S+)", line)
                if m: cur, n = m.group(1).decode(), 0; res[cur] = 0; continue
                if cur is None: continue
                if line.startswith(b"[perf-phase]"): n += 1; continue
                if RES.match(line): cur = None; continue
                m = fam.match(line.rstrip())
                if m and n == 2: res[cur] += int(m.group(3))
            return res
        A, B = per_phase(cf[0]), per_phase(cf[1])
        diffs = {s: abs(A[s] - B.get(s, 0)) / (A[s] or 1) * 1e6 for s in A}
        worst = sorted(diffs.items(), key=lambda x: -x[1])[:3]
        out.append(f"- 빈도 판 {len(cf)} · 두 판 총 명령 수 차이 최대: " + " · ".join(f"{s} {p:.0f} ppm" for s, p in worst))
        big = [s for s, p in diffs.items() if p > 1000]
        if big: out.append(f"  - ⚠ 1000 ppm 넘게 갈린 시나리오: {', '.join(big)} (워크로드 비결정 또는 IRQ 에 걸린 rep 재시작)")
    elif os.path.isdir(os.path.join(a.dir, "count")):
        bad.append("빈도 판이 두 판 미만")

    out.append("")
    out += [f"- ❌ {b}" for b in bad] or ["- ✅ 결함 없음"]
    print("\n".join(out))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
