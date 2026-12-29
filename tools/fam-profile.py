#!/usr/bin/env python3
"""JIT_STATS=fam,dev 로그를 시나리오별 «실행 명령 프로파일» 과 «장치 접근 빈도» 로 묶는다.

    tools/fam-profile.py <vmm.log> [--top N] [--csv out.csv]

`[fam]`·`[dev]` 창(JIT_STATS=fam:<초>,dev:<초>)을 그 창이 찍히기 직전의 `[BMARK] begin <이름>` 에 붙인다 — BMARK 가
없으면 «boot».  창 경계가 BMARK 와 맞지 않으므로 앞뒤 창에 이웃 시나리오 몫이 조금 섞인다(창을 짧게: fam:2).
출력: 시나리오마다 총 명령 수, 모드 비율, (모드 · 족 · 형태) 상위 N 과 비율; 포트·MMIO 영역 상위 (초당).
미분류는 오피코드 키로 찍힌다 — `(미분류) 0F B6` · `(미분류) FF/2`(그룹 명령은 /modrm.reg).
"""
import re, sys, collections

args = sys.argv[1:]
top = 25
if "--top" in args: top = int(args[args.index("--top") + 1])
csv = args[args.index("--csv") + 1] if "--csv" in args else None
log = args[0]

scen = "boot"
prof = collections.OrderedDict()
io = collections.OrderedDict()               # 시나리오 → Counter[(포트, in/out)]
mm = collections.OrderedDict()               # 시나리오 → Counter[(영역, R/W)]
bulk = collections.OrderedDict()             # 시나리오 → [호출, 바이트]
ticks = []                                   # (시나리오, BIOS 틱) — 구간 길이 = 다음 BMARK 까지
pat = re.compile(r"^\[fam\] (real|v86|pm16|pm32) (.+?) (\d+) \d+\.\d%$")
pio = re.compile(r"^\[dev\] io ([0-9a-f]+) in (\d+) out (\d+)$")
pmm = re.compile(r"^\[dev\] mmio ([0-9a-f]+-[0-9a-f]+) R (\d+) W (\d+)$")
pbk = re.compile(r"^\[dev\] mmio R \d+ W \d+ · 벌크 (\d+) 회 (\d+) B$")
for raw in open(log, "rb"):
    line = raw.decode("utf-8", "replace").rstrip("\r\n")
    m = re.match(r"^\[BMARK\] (begin|end) (\S+)\s+tick=([0-9A-Fa-f]{8})", line)
    if m:
        scen = m.group(2) if m.group(1) == "begin" else "after-" + m.group(2)
        ticks.append((scen, int(m.group(3), 16)))
        continue
    m = pat.match(line)
    if m:
        prof.setdefault(scen, collections.Counter())[(m.group(1), m.group(2))] += int(m.group(3))
        continue
    m = pio.match(line)
    if m:
        c = io.setdefault(scen, collections.Counter())
        c[(m.group(1), "in")] += int(m.group(2)); c[(m.group(1), "out")] += int(m.group(3))
        continue
    m = pmm.match(line)
    if m:
        c = mm.setdefault(scen, collections.Counter())
        c[(m.group(1), "R")] += int(m.group(2)); c[(m.group(1), "W")] += int(m.group(3))
        continue
    m = pbk.match(line)
    if m:
        b = bulk.setdefault(scen, [0, 0]); b[0] += int(m.group(1)); b[1] += int(m.group(2))

dur = {}                                     # 게스트 초 (BIOS 틱 18.2 Hz — notick 앱이면 무의미)
for (a, t0), (_, t1) in zip(ticks, ticks[1:]):
    dur[a] = ((t1 - t0) % 0x1800B0) * 65536 / 1193182
rows = []
for s in list(dict.fromkeys(list(prof) + list(io) + list(mm))):
    c = prof.get(s, collections.Counter())
    tot = sum(c.values())
    d = dur.get(s, 0)
    rate = (lambda n: f" ({n / d:,.0f}/s)") if d > 0 else (lambda n: "")
    if d > 0 and tot:
        print(f"-- {s}: {d:.1f} s · {tot / d / 1e6:.1f} M 명령/s")
    if tot:
        modes = collections.Counter()
        for (md, _), n in c.items(): modes[md] += n
        print(f"== {s}: {tot:,} 명령  (" + " · ".join(f"{m} {n * 100 / tot:.1f}%" for m, n in modes.most_common()) + ")")
        for (md, k), n in c.most_common(top):
            print(f"   {n * 100 / tot:5.1f}%  {n:>14,}  {md:4} {k}")
            rows.append((s, md, k, n, n / tot))
    ci = io.get(s)
    if ci:
        ports = collections.Counter()
        for (p, _), n in ci.items(): ports[p] += n
        print(f"   [io] {sum(ports.values()):,}{rate(sum(ports.values()))}")
        for p, n in ports.most_common(min(top, 12)):
            print(f"      {p:>4}  in {ci[(p, 'in')]:>12,}  out {ci[(p, 'out')]:>12,}{rate(n)}")
    cm = mm.get(s)
    if cm:
        regs = collections.Counter()
        for (r, _), n in cm.items(): regs[r] += n
        b = bulk.get(s, [0, 0])
        print(f"   [mmio] {sum(regs.values()):,}{rate(sum(regs.values()))} · 벌크 {b[0]:,} 회 {b[1]:,} B")
        for r, n in regs.most_common(min(top, 8)):
            print(f"      {r:>17}  R {cm[(r, 'R')]:>12,}  W {cm[(r, 'W')]:>12,}{rate(n)}")
if csv:
    with open(csv, "w") as f:
        f.write("scenario,mode,case,count,share\n")
        for r in rows: f.write(f"{r[0]},{r[1]},\"{r[2]}\",{r[3]},{r[4]:.6f}\n")
