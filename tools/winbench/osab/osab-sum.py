#!/usr/bin/env python3
"""osab-sum.py <결과 루트> — osab-run.sh 판들을 축별로 모아 표 (markdown) 를 낸다.

결과 루트/<축>/r<N>/ 꼴 (osab-run.sh 의 OUT).  판마다 OUT.TXT · CPU.CSV · 7ZB.TXT · qconsole.log · clock.txt.
  * 창 뜨기 (launch / folder): round1 = 부팅 뒤 처음 (찬 캐시) · round2·3 = 데운 상태 (둘의 중앙값).
  * 바쁜 시간 = typeperf «% Processor Time» 1 초 표본의 합 (÷100 → CPU 초) — 첫 표식부터 끝 표식까지 (게스트가 잰 바쁨).
  * 판 사이 값은 중앙값 · [최소–최대].
  * 시계 비율 (호스트/게스트) 이 0.97–1.03 밖인 판은 «시계 의심» 으로 표시하고 중앙값에서 뺀다.
"""
import os, statistics, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from osab_parse import parse_run

ROOT = sys.argv[1]
ORDER = ["ours-HV_ONLY", "ours-HYBRID", "ours-JIT_ONLY", "qkvm", "qkvm-rec", "qkvm-iot", "qtcg", "dbx"]


axes = {}
for ax in sorted(d for d in os.listdir(ROOT) if not d.startswith("_")):
    p = os.path.join(ROOT, ax)
    if not os.path.isdir(p):
        continue
    runs = []
    for rd in sorted(os.listdir(p)):
        r = parse_run(os.path.join(p, rd))
        if r:
            r["_name"] = rd
            runs.append(r)
    if runs:
        axes[ax] = runs
AX = [a for a in ORDER if a in axes] + [a for a in axes if a not in ORDER]


def good(r):
    q = r.get(("ratio",))
    return q is not None and 0.97 <= q <= 1.03


def cell(ax, key, fmt="{:.0f}"):
    vs = [r.get(key) for r in axes[ax] if good(r)]
    vs = [v for v in vs if v is not None]
    if not vs:
        return "—"
    s = fmt.format(statistics.median(vs))
    if len(vs) > 1:
        s += " [" + fmt.format(min(vs)) + "–" + fmt.format(max(vs)) + "]"
    return s


print(f"# {ROOT}\n")
print("판: " + " · ".join(f"{a} {sum(good(r) for r in axes[a])}/{len(axes[a])}" for a in AX) + " (시계 검증 통과 / 전체)\n")
for a in AX:
    for r in axes[a]:
        if not good(r):
            print(f"- ★시계 의심·미완 {a}/{r['_name']}: ratio={r.get(('ratio',))} verdict={r.get(('verdict',))}")
print()
print("| 항목 | " + " | ".join(AX) + " |")
print("|---|" + "---|" * len(AX))
print("| 부팅 → osab 첫 표식 (호스트 s · 시나리오 앞 sleep 포함) | " + " | ".join(cell(a, ("boot",), "{:.1f}") for a in AX) + " |")
print("| 바쁜 시간 합 (게스트 CPU s · typeperf 1 초 표본 · 표식 앞뒤 2 s 포함) | " + " | ".join(cell(a, ("busy",), "{:.1f}") for a in AX) + " |")
print("| 시나리오 길이 (게스트 s · 표식 사이) | " + " | ".join(
    cell(a, ("span",), "{:.1f}") for a in AX) + " |")
names = []
for a in AX:
    for r in axes[a]:
        for k in r:
            if isinstance(k, tuple) and k[0] == "win" and k[1] not in names:
                names.append(k[1])
for n in names:
    for t in ("cold", "warm"):
        print(f"| 창 {n} {'첫' if t == 'cold' else '데운'} (ms) | " + " | ".join(cell(a, ("win", n, t)) for a in AX) + " |")
for n, lab in (("copy", "복사 (ms · XP = Help 49.5 MB · 98 = HELP 9.5 MB)"), ("zip", "7-Zip 압축 -mx5 (ms)"), ("unzip", "7-Zip 풀기 (ms)"),
               ("delete", "지우기 (ms)"), ("7zb", "7-Zip b 전체 (ms)"), ("q2", "Quake 2 단계 전체 (ms)")):
    print(f"| {lab} | " + " | ".join(cell(a, ("run", n)) for a in AX) + " |")
for n in ("CPUmark16", "CPUmark32"):
    if any(("wb96", n) in r for a in AX for r in axes[a]):
        print(f"| WinBench 96 {n} (클수록 빠름) | " + " | ".join(cell(a, ("wb96", n)) for a in AX) + " |")
if any(("run", "wb96") in r for a in AX for r in axes[a]):
    print("| WinBench 96 Processor 단계 전체 (게스트 ms) | " + " | ".join(cell(a, ("run", "wb96")) for a in AX) + " |")
print("| 7-Zip b 평점 (MIPS · 클수록 빠름) | " + " | ".join(cell(a, ("7z",)) for a in AX) + " |")
print("| Quake 2 timedemo q2demo1 (fps) | " + " | ".join(cell(a, ("q2",), "{:.1f}") for a in AX) + " |")
print("| 시계 비율 호스트/게스트 | " + " | ".join(cell(a, ("ratio",), "{:.3f}") for a in AX) + " |")
