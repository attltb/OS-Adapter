#!/usr/bin/env python3
"""tools/perfcase-app.py — P5 앱 해석: 앱의 빈도 벡터 × 풀린 케이스 비용 = 예측 시간 (docs/cpu/DESIGN-PERF-CASES.md §7)

    tools/perfcase-app.py <cases.json> <앱 VMM 로그> [--measured-ours 초] [--measured-dosbox 초]

<앱 VMM 로그> = `tools/bench-app.sh <앱> JIT_STATS=fam:1,mem:1` 로 돈 우리 축 로그 (벤치 러너가 <축>/<앱>.<판>.vmm.log 로 남긴다).
BMARK begin ~ end 사이의 주기 보고(fam 칸 · mem-stat 장치첫길)를 합쳐 앱의 빈도 벡터를 만들고, <cases.json>(perfcase-solve.py
--json) 의 케이스 비용을 곱한다.

★읽는 법 — 이것은 «답» 이 아니라 «모델이 무엇을 설명하고 무엇을 못 하는가» 다:
  · 모델 안 몫: 풀린 케이스로 덮인 명령의 예측 시간 (축마다).  두 축의 차이 = 그 케이스들 때문에 잃는/버는 시간, 케이스별 순위.
  · 모델 밖 몫: 앱에 있는데 커널 라운드에 없던 케이스 (명령 수 비중) — 그 몫의 시간은 설명되지 않는다.
  · 실측과 예측의 차 = 모델 밖 케이스 + 장치·그래픽 등 명령 밖 비용 + 상호작용.  ★계측 판(fam) 의 시간은 쓰지 않는다.
"""
import argparse, json, re, sys
from collections import defaultdict

FAM = re.compile(r"\[fam\] (real|v86|pm16|pm32) (.+) (\d+) \d+\.\d+%$")
DEV = re.compile(r"장치첫길 R(\d+) W(\d+)")


def app_vector(log):
    vec = defaultdict(int); inside = False; tail = 0
    for raw in open(log, "rb").read().split(b"\n"):
        line = raw.decode("utf-8", "replace")
        line = line[line.find("["):] if "[" in line else line
        if "[BMARK] begin" in line: inside, tail = True, 0; continue
        if "[BMARK] end" in line: inside, tail = False, 1; continue   # 끝 뒤 첫 보고 한 벌까지 (그 창의 꼬리)
        if not inside and not tail: continue
        if not inside and line.startswith("[fam] Δ"):
            if tail == 2: tail = 0; continue
            tail = 2
        m = FAM.match(line.rstrip())
        if m: vec[f"{m.group(1)} {m.group(2).strip()}"] += int(m.group(3)); continue
        m = DEV.search(line)
        if m: vec["장치 읽기 (경로)"] += int(m.group(1)); vec["장치 쓰기 (경로)"] += int(m.group(2))
    return vec


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cases"); ap.add_argument("log")
    ap.add_argument("--measured-ours", type=float); ap.add_argument("--measured-dosbox", type=float)
    ap.add_argument("--dosbox-cases", help="DOSBox 축은 다른 모드의 cases.json 에서 (앱이 두 축에서 다른 모드로 돈다: Doom2 = 우리 pm32vcpi · DOSBox pm32)")
    a = ap.parse_args()
    C = json.load(open(a.cases)); axes = C["axes"]
    if a.dosbox_cases and len(axes) == 2:
        # 케이스 이름의 모드 접두사를 떼어 맞춘다 — DOSBox 비용을 그 모드의 같은 케이스에서 가져온다
        D = json.load(open(a.dosbox_cases)); strip = lambda m: re.sub(r"^(real|v86|pm16|pm32) ", "", m)
        dmap = {strip(m): c["ns"][D["axes"][1]] for c in D["cases"] for m in c["members"]}
        for c in C["cases"]:
            vals = [dmap.get(strip(m)) for m in c["members"]]
            c["ns"][axes[1]] = next((v for v in vals if v is not None), float("nan"))
    vec = app_vector(a.log)
    if not vec: sys.exit("perfcase-app: BMARK 창 안에 fam 보고가 없다 — JIT_STATS=fam:1,mem:1 로 돌렸나?")
    # ★문자열(rep) 케이스는 «명령 1 회» 로 센다 — 비용은 원소 수에 비례하는데 커널은 rep 1 회 = 8192 원소, 앱은 제각각이다.
    #   명령당 ns 를 앱에 곱하면 헛값이다 (Doom2 에서 DOSBox −40 s).  원소 수를 세기 전까지는 모델 밖으로 둔다.
    member = {m: c for c in C["cases"] for m in c["members"] if not re.search(r" string ", m)}
    tot_ins = sum(v for k, v in vec.items() if not k.startswith("장치"))
    pred = {ax: 0.0 for ax in axes}; rows = []; out_ins = 0; outside = []
    grp = defaultdict(int)
    for k, v in vec.items():
        c = member.get(k)
        if c is None:
            if not k.startswith("장치"): out_ins += v; outside.append((v, k))
            continue
        grp[" + ".join(c["members"])] += v
    for g, v in grp.items():
        c = next(c for c in C["cases"] if " + ".join(c["members"]) == g)
        t = {ax: v * c["ns"][ax] * 1e-9 for ax in axes}
        for ax in axes: pred[ax] += t[ax]
        rows.append((t[axes[0]] - (t[axes[1]] if len(axes) > 1 else 0), g, v, t))
    print(f"# perfcase-app — `{a.log}`\n\n케이스 비용 `{a.cases}` · 앱 명령 {tot_ins:,} · 모델 밖 명령 {out_ins / (tot_ins or 1) * 100:.1f} %\n")
    print("| 축 | 모델 안 예측 s | 실측 s | 설명 안 된 몫 s |\n|---|---|---|---|")
    for ax in axes:
        meas = a.measured_ours if ax == "ours" else a.measured_dosbox
        print(f"| {ax} | {pred[ax]:.2f} | {meas if meas is not None else '—'} | {(meas - pred[ax]) if meas is not None else 0:.2f} |")
    if len(axes) == 2:
        print(f"\n## 케이스별 — 두 축 시간 차 ({axes[0]} − {axes[1]}), 큰 순\n")
        print(f"| 케이스 | 앱 실행 수 | {axes[0]} s | {axes[1]} s | 차 s |\n|---|---|---|---|---|")
        for d, g, v, t in sorted(rows, key=lambda r: -abs(r[0]))[:20]:
            print(f"| {g} | {v:,} | {t[axes[0]]:.2f} | {t[axes[1]]:.2f} | {d:+.2f} |")
    if outside:
        print("\n## 모델 밖 케이스 (커널 라운드에 없던 것 — 명령 수 큰 순)\n")
        for v, k in sorted(outside, reverse=True)[:15]:
            print(f"- {k}: {v:,} ({v / (tot_ins or 1) * 100:.2f} %)")


if __name__ == "__main__":
    main()
