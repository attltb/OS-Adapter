#!/usr/bin/env python3
"""tools/perfcase-solve.py — 성능 케이스 풀이기 (docs/cpu/DESIGN-PERF-CASES.md §1·§5)

    tools/perfcase-solve.py --count <빈도 판 디렉터리> --time <시간 판 디렉터리> [--time ...]
                            [--group '정규식=묶음이름' ...] [--min-share 0.005] [--holdout 시나리오,...]

빈도 f[s,k] = 우리 축 계측 판(`-m count`)의 국면 델타 (fam 줄: 모드 · 족 · 형태 → 실행된 명령 수).
시간 T_axis(s) = 시간 판(`-m time`)의 PIT 단위 ÷ 1193182, 판 평균.
축마다 따로 T = F · c 를 비음수 최소제곱으로 푼다 — 비(ours/dosbox)로 세우면 선형이 아니다.  c_k = 케이스 하나의 ns.

출력(표준출력 · markdown): 케이스별 ns (축마다) 와 비 · 시나리오별 잔차 · 조건수 · 검증 예측(--holdout).
"""
import argparse, glob, math, os, re, sys
from collections import defaultdict
import numpy as np
from scipy.optimize import nnls

PIT_HZ = 1193182.0
RES = re.compile(rb"\[perf\] ([a-z0-9_]+) reps=(\d+) pit=([0-9a-f]+) sink=([0-9a-f]+)")
BEGIN = re.compile(rb"\[perf\] begin ([a-z0-9_]+)")
PHASE = b"[perf-phase] ---"
FAM = re.compile(rb"\[fam\] (real|v86|pm16|pm32) (.+) (\d+) \d+\.\d+%$")
# 경로 사건: 장치 접근 (mem-stat 의 «장치첫길 R W»).  장치 쓰기는 명령 케이스로는 RAM 저장과 같은 칸이다 —
# 이 변수가 그 위의 «장치 경로 추가 비용» 을 받는다.
DEV = re.compile(rb"\xec\x9e\xa5\xec\xb9\x98\xec\xb2\xab\xea\xb8\xb8 R(\d+) W(\d+)")


def read_times(d):
    """시간 판 디렉터리(축 하나) → {시나리오: [초...]}"""
    t = defaultdict(list)
    for f in sorted(glob.glob(os.path.join(d, "time.*.log"))):
        for line in open(f, "rb").read().split(b"\n"):
            m = RES.search(line)
            if m: t[m.group(1).decode()].append(int(m.group(3), 16) / PIT_HZ)
    return t


def read_counts(d):
    """빈도 판 디렉터리 → {시나리오: {케이스: 수}}, 판끼리 같은지도 본다."""
    runs = []
    for f in sorted(glob.glob(os.path.join(d, "count.*.log"))):
        cur, nphase, per = None, 0, {}
        for raw in open(f, "rb").read().split(b"\n"):
            line = raw[raw.find(b"["):] if b"[" in raw else raw
            m = BEGIN.search(line)
            if m: cur, nphase = m.group(1).decode(), 0; per[cur] = defaultdict(int); continue
            if cur is None: continue
            if line.startswith(PHASE): nphase += 1; continue
            m = RES.search(line)
            if m: cur = None; continue
            if nphase == 2:
                m = FAM.match(line.rstrip())
                if m: per[cur][f"{m.group(1).decode()} {m.group(2).decode(errors='replace').strip()}"] += int(m.group(3))
                m = DEV.search(line)
                if m:
                    per[cur]["장치 읽기 (경로)"] += int(m.group(1)); per[cur]["장치 쓰기 (경로)"] += int(m.group(2))
        runs.append(per)
    if not runs: sys.exit(f"perfcase-solve: {d} 에 count.*.log 가 없다")
    base = runs[0]
    # 판끼리 차이: IRQ0(18.2 Hz) 핸들러 몇 번분은 국면 길이에 따라 흔들린다(국면당 수백 명령 = 0.1 ppm).
    # 그보다 크면 워크로드가 비결정적이다 — 시나리오 결함.
    for i, r in enumerate(runs[1:], 2):
        for s in base:
            ks = set(base[s]) | set(r.get(s, {}))
            diff = sum(abs(base[s].get(k, 0) - r.get(s, {}).get(k, 0)) for k in ks)
            tot = sum(base[s].values()) or 1
            if diff / tot > 1e-5:
                print(f"> ⚠ 빈도 판 1 과 {i} 가 `{s}` 에서 {diff / tot * 1e6:.0f} ppm 다르다 — 워크로드가 비결정적이다\n")
    return base


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--count", required=True, action="append", help="빈도 판 디렉터리 (여러 번 = 합친다: 새 커널만 더 뜬 판을 앞 라운드에 붙일 때)")
    ap.add_argument("--time", required=True, action="append", help="시간 판 출력 디렉터리 (그 아래 <축>/time.*.log, 여러 번 = 합친다)")
    ap.add_argument("--group", action="append", default=[], help="'정규식=이름' — 맞는 케이스를 한 변수로 묶는다")
    ap.add_argument("--min-share", type=float, default=0.002, help="모든 시나리오에서 이 비중 미만인 케이스는 '기타' 로")
    ap.add_argument("--holdout", default="", help="풀이에서 빼고 예측만 할 시나리오 (쉼표)")
    ap.add_argument("--drop", action="append", default=[],
                    help="정규식 — 맞는 케이스를 변수에서 뺀다.  그 시간은 늘 함께 나오는 케이스가 떠안는다 (예: rep 앞의 cld)")
    ap.add_argument("--json", default="", help="케이스별 비용을 이 파일에 JSON 으로 (tools/perfcase-app.py 가 읽는다)")
    ap.add_argument("--base", default="", help="단계 1 (기본 케이스 확정) 에 쓸 시나리오 (쉼표).  비우면 한꺼번에 푼다")
    a = ap.parse_args()

    cnt = {}
    for d in a.count: cnt.update(read_counts(d))
    groups = [(re.compile(g.split("=", 1)[0]), g.split("=", 1)[1]) for g in a.group]
    def key(k):
        for rx, nm in groups:
            if rx.search(k): return nm
        return k
    drops = [re.compile(d) for d in a.drop]
    F0 = {s: defaultdict(int) for s in cnt}
    for s, per in cnt.items():
        for k, v in per.items():
            if any(d.search(k) for d in drops): continue
            F0[s][key(k)] += v
    share = defaultdict(float)
    for s, per in F0.items():
        tot = sum(per.values()) or 1
        for k, v in per.items(): share[k] = max(share[k], v / tot)
    # ★(기타) = 어느 시나리오에서도 비중이 min-share 미만인 케이스.  풀이 변수로 두면 적은 수로 잡음을 흡수해 헛값이
    #   나온다(84616 ns 를 봤다) — 변수에서 빼고 비중만 보고한다.
    active = sorted(k for k in share if share[k] >= a.min_share)
    other_max = max((sum(v for k, v in F0[s].items() if share[k] < a.min_share) / (sum(F0[s].values()) or 1)) for s in F0)

    axes = sorted({os.path.basename(p) for td in a.time for p in glob.glob(os.path.join(td, "*")) if glob.glob(os.path.join(p, "time.*.log"))},
                  key=lambda x: (x != "ours", x))      # 우리 축이 늘 첫 열
    T = {ax: {} for ax in axes}
    for td in a.time:
        for ax in axes:
            if os.path.isdir(os.path.join(td, ax)):
                for k, v in read_times(os.path.join(td, ax)).items(): T[ax].setdefault(k, []).extend(v)
    hold = [h for h in a.holdout.split(",") if h]
    base = [b for b in a.base.split(",") if b]
    scen = [s for s in cnt if all(s in T[ax] for ax in axes) and s != "warm"]
    tmed = {ax: {s: float(np.median(T[ax][s])) for s in scen} for ax in axes}

    def merge(cs, sl):
        """시나리오 sl 위에서 열 벡터가 비례하는 케이스를 묶는다 — 어떤 풀이도 못 가른다."""
        vec = {k: np.array([F0[s].get(k, 0) for s in sl], dtype=float) for k in cs}
        out, used = [], set()
        for k in cs:
            if k in used: continue
            grp = [k]; used.add(k)
            vk = vec[k] / (np.linalg.norm(vec[k]) or 1)
            for k2 in cs:
                if k2 in used: continue
                v2 = vec[k2] / (np.linalg.norm(vec[k2]) or 1)
                if float(np.dot(vk, v2)) > 0.999: grp.append(k2); used.add(k2)      # 0.9999 는 IRQ 핸들러 잔챙이에 걸렸다 (push·pop)
            out.append(grp)
        return out
    def rows(sl, gs):
        return np.array([[sum(F0[s].get(k, 0) for k in g) for g in gs] for s in sl], dtype=float)
    def cond(F):
        if not F.size: return 0.0
        sv = np.linalg.svd(F / np.maximum(F.max(axis=0), 1), compute_uv=False)
        return sv[0] / sv[-1] if sv[-1] > 0 else math.inf
    def fit(sl, gs, t_of):
        """축마다 NNLS + 한 시나리오씩 뺀 재풀이(범위).  t_of(ax, s) = 그 단계에서 설명할 시간."""
        F = rows(sl, gs); res = {}
        for ax in axes:
            t = np.array([t_of(ax, s) for s in sl])
            c, _ = nnls(F, t)
            lo, hi = c.copy(), c.copy()
            for i in range(len(sl)):
                keep = [j for j in range(len(sl)) if j != i]
                Fi = F[keep]
                ci, _ = nnls(Fi, t[keep])
                for j in range(len(gs)):
                    if Fi[:, j].any(): lo[j] = min(lo[j], ci[j]); hi[j] = max(hi[j], ci[j])
                    else: lo[j], hi[j] = math.nan, math.nan      # 그 한 시나리오에만 있다 — 빼면 못 푼다
            res[ax] = (c, lo, hi)
        return res

    # ★단계 풀이 (사용자 방향 09-28): 기본 커널만으로 기본 케이스를 먼저 확정하고, 나머지 시나리오에서는 그 몫을 빼고
    #   새 케이스만 푼다.  한꺼번에 풀면 새 커널이 끌고 온 «함께만 나오는» 케이스들이 기본 케이스 값을 흔든다.
    stages = []                                  # (이름, 시나리오, 묶음, 풀이)
    known = {}                                   # 케이스 → (축 → ns)
    if base:
        s1 = [s for s in scen if s in base]
        c1 = [k for k in active if any(F0[s].get(k, 0) for s in s1)
              and max(F0[s].get(k, 0) / (sum(F0[s].values()) or 1) for s in s1) >= a.min_share]
        g1 = merge(c1, s1); f1 = [s for s in s1 if s not in hold]
        r1 = fit(f1, g1, lambda ax, s: tmed[ax][s])
        stages.append(("1 기본", s1, f1, g1, r1))
        s2 = [s for s in scen if s not in base]
        c2 = [k for k in active if k not in set(sum(g1, []))]
        g2 = merge(c2, s2); f2 = [s for s in s2 if s not in hold]
        def resid(ax, s):
            return tmed[ax][s] - float(np.dot(rows([s], g1)[0], r1[ax][0]))
        r2 = fit(f2, g2, resid) if g2 else {ax: (np.zeros(0),) * 3 for ax in axes}
        stages.append(("2 새", s2, f2, g2, r2))
    else:
        g = merge(active, scen); f = [s for s in scen if s not in hold]
        stages.append(("단일", scen, f, g, fit(f, g, lambda ax, s: tmed[ax][s])))

    print(f"# perfcase-solve\n\n빈도 `{', '.join(a.count)}` · 시간 `{', '.join(a.time)}` · 축 {', '.join(axes)} · 시나리오 {len(scen)} (검증 {len(hold)})"
          f" · 변수에서 뺀 (기타) 비중 ≤ {other_max * 100:.2f} %\n")
    for nm, sl, fl, gs, _ in stages:
        Fs = rows(fl, gs); cn = cond(Fs)
        print(f"- 단계 {nm}: 시나리오 {len(fl)} · 케이스 {len(gs)} · 조건수(열 정규화) {cn:.1f}"
              + ("  ⚠ 시나리오 < 케이스" if len(fl) < len(gs) else ""))
        if cn > 1000 and Fs.size:     # 어느 케이스들이 서로 안 갈리나 — 가장 작은 특이벡터의 큰 성분
            _, _, vt = np.linalg.svd(Fs / np.maximum(Fs.max(axis=0), 1), full_matrices=False)
            v = vt[-1]; top = [j for j in np.argsort(-abs(v)) if abs(v[j]) > 0.1][:5]
            print("  - ⚠ 안 갈리는 조합: " + " · ".join(f"{v[j]:+.2f} {' + '.join(gs[j])}" for j in top))
    print("\n시간 = 판 **중앙값**.  ⚠ = 그 판이 중앙값에서 20 % 넘게 벗어났다.  범위 = 시나리오를 하나씩 뺀 재풀이의 최소~최대 "
          "(— = 한 시나리오에만 있어 빼면 못 푼다: **그 값은 그 시나리오 하나가 정한다**).\n")

    two = len(axes) == 2
    print("## 케이스별 비용 (ns / 실행)\n")
    print("| 단계 | 케이스 | 근거 시나리오 | " + " | ".join(f"{ax} ns (범위)" for ax in axes)
          + (f" | {axes[0]}÷{axes[1]} | 하나당 차이 ns ({axes[0]} − {axes[1]})" if two else "") + " |")
    print("|---|---|---|" + "---|" * (len(axes) + (2 if two else 0)))
    def rng(lo, hi):
        return "—" if math.isnan(lo) else f"{lo * 1e9:.2f}~{hi * 1e9:.2f}"
    for nm, sl, fl, gs, r in stages:
        F = rows(fl, gs)
        tot = np.array([sum(F0[s].values()) or 1 for s in fl], dtype=float)
        for j, g in enumerate(gs):
            n = int((F[:, j] / tot >= a.min_share).sum())      # 그 케이스가 비중 min-share 이상인 시나리오 수 (IRQ 핸들러 잔챙이는 안 센다)
            cells = [f"{r[ax][0][j] * 1e9:.2f} ({rng(r[ax][1][j], r[ax][2][j])})" for ax in axes]
            if two:
                b = r[axes[1]][0][j]
                cells.append(f"{r[axes[0]][0][j] / b:.2f}" if b > 0 else "—")
                cells.append(f"{(r[axes[0]][0][j] - b) * 1e9:+.2f}")
            print(f"| {nm} | {' + '.join(g)} | {n} | " + " | ".join(cells) + " |")

    if a.json:
        import json
        dump = {"count": a.count, "time": a.time, "axes": axes, "cases": []}   # (목록)
        for nm, sl, fl, gs, r in stages:
            Fj = rows(fl, gs); totj = np.array([sum(F0[s].values()) or 1 for s in fl], dtype=float)
            for j, g in enumerate(gs):
                dump["cases"].append({"stage": nm, "members": g, "n": int((Fj[:, j] / totj >= a.min_share).sum()) if len(fl) else 0,
                                      "ns": {ax: float(r[ax][0][j]) * 1e9 for ax in axes},
                                      "lo": {ax: (None if math.isnan(r[ax][1][j]) else float(r[ax][1][j]) * 1e9) for ax in axes},
                                      "hi": {ax: (None if math.isnan(r[ax][2][j]) else float(r[ax][2][j]) * 1e9) for ax in axes}})
        json.dump(dump, open(a.json, "w"), ensure_ascii=False, indent=1)
    allg = sum((st[3] for st in stages), [])
    def pred(ax, s):
        return sum(float(np.dot(rows([s], st[3])[0], st[4][ax][0])) for st in stages if len(st[3]))
    print("\n## 시나리오 — 실측 · 예측 · 잔차\n")
    print("| 시나리오 | " + " | ".join(f"{ax} 실측 s (범위) | 예측 | 잔차" for ax in axes) + " |")
    print("|---|" + "---|---|---|" * len(axes))
    for s in scen:
        cells = []
        for ax in axes:
            v = T[ax][s]; m = tmed[ax][s]; p = pred(ax, s)
            out = [x for x in v if abs(x - m) / m > 0.2]
            cells += [f"{m:.3f} ({min(v):.3f}~{max(v):.3f})" + (f" ⚠{len(out)}" if out else ""), f"{p:.3f}", f"{(p - m) / m * 100:+.1f}%"]
        tag = " *검증*" if s in hold else (" (기본)" if s in base else "")
        print(f"| {s}{tag} | " + " | ".join(cells) + " |")

if __name__ == "__main__":
    main()
