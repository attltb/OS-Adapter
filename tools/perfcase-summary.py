#!/usr/bin/env python3
"""tools/perfcase-summary.py — 라운드의 모드별 케이스 추정치를 «케이스 × 모드» 한 표로 (docs/cpu/DESIGN-PERF-CASES.md)

    tools/perfcase-summary.py <라운드 디렉터리> [모드 ...]

<라운드>/<모드>/cases.json (perfcase-solve.py --json) 을 읽는다.  칸 = 우리÷DOSBox 시간 비 (1 보다 크면 우리가 느리다) ·
실행 한 번당 차이 ns · 확정도.  확정도:
  ✔  근거 시나리오 ≥ 2 이고 한 시나리오씩 뺀 재풀이 범위가 추정치의 ±25 % 안 (두 축 다)
  ◐  근거 시나리오 1 (그 시나리오 하나가 정한 값) 또는 범위가 ±25 % 를 넘는다
  ✗  DOSBox 추정치가 0 (NNLS 가 그 케이스 몫을 다른 케이스에 줬다 — 비를 말할 수 없다)
«칠 타깃» 순위 = 우리가 느린(비 > 1) 확정 케이스를 하나당 차이 ns 순으로.
"""
import json, os, re, sys


def norm(members):
    """모드 접두사를 떼 모드 사이에서 같은 케이스로 맞춘다."""
    return " + ".join(re.sub(r"^(real|v86|pm16|pm32) ", "", m) for m in members)


def conf(c, axes):
    ours, other = axes[0], axes[1]
    b = c["ns"][other]
    if b <= 0: return "✗"
    if c.get("n", 2) < 2: return "◐"
    for ax in axes:
        v, lo, hi = c["ns"][ax], c["lo"][ax], c["hi"][ax]
        if lo is None or hi is None or v <= 0: return "◐"
        if (hi - lo) / 2 > 0.25 * v: return "◐"
    return "✔"


def main():
    root = sys.argv[1]
    modes = sys.argv[2:] or [m for m in ("real", "v86", "pm32", "pm32pg", "pm32vcpi") if os.path.exists(f"{root}/{m}/cases.json")]
    table, order = {}, []
    for m in modes:
        C = json.load(open(f"{root}/{m}/cases.json"))
        axes = C["axes"]
        for c in C["cases"]:
            k = norm(c["members"])
            if k not in table: table[k] = {}; order.append(k)
            b = c["ns"][axes[1]]; a = c["ns"][axes[0]]
            table[k][m] = (a / b if b > 0 else None, a - b, conf(c, axes), a, b)
    print(f"# 케이스 × 모드 — 우리 ÷ DOSBox (라운드 `{root}`)\n")
    print("칸 = **시간 비** (1 보다 크면 우리가 느리다) · 하나당 차이 ns (+ = 우리가 잃는다) · 확정도 (✔ 확정 · ◐ 한 시나리오/범위 넓음 · ✗ 비 불가)\n")
    print("| 케이스 | " + " | ".join(modes) + " |\n|---|" + "---|" * len(modes))
    for k in order:
        cells = []
        for m in modes:
            v = table[k].get(m)
            if not v: cells.append(""); continue
            r, d, cf, a, b = v
            cells.append(f"{r:.2f}× · {d:+.1f} · {cf}" if r is not None else f"— · {d:+.1f} · {cf}")
        print(f"| {k} | " + " | ".join(cells) + " |")
    print("\n## 칠 타깃 — 우리가 느린 케이스 (비 > 1.1), 확정 ✔ 먼저, 하나당 차이 ns 큰 순\n")
    rows = [(cf != "✔", -d, k, m, r, d, cf, a, b) for k in order for m, (r, d, cf, a, b) in table[k].items() if r and r > 1.1]
    print("| 케이스 | 모드 | 비 | 우리 ns | DOSBox ns | 하나당 차이 ns | 확정도 |\n|---|---|---|---|---|---|---|")
    for _, _, k, m, r, d, cf, a, b in sorted(rows):
        print(f"| {k} | {m} | {r:.2f}× | {a:.2f} | {b:.2f} | {d:+.2f} | {cf} |")


if __name__ == "__main__":
    main()
