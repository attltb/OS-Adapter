#!/bin/bash
# tools/bench-time.sh — BENCH.COM 의 국면 마커가 «호스트 시각으로» 언제 도착했나.
#
# bench.c 는 [BENCH] pN 마커만 찍고 경과 시간은 안 찍는다(게스트에 믿을 시계가 없다).
# 그래서 호스트가 로그를 폴링하며 도착 시각을 찍는다.  해상도 0.2 s, BENCH 합계가
# 20 초대이므로 국면당 1% 안쪽 — A/B 로 몇 % 를 가리기엔 충분하다.
#
#   tools/bench-time.sh [VAR=val ...]      # 노브는 그대로 prun 에 넘어간다
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT" || exit 2
tools/prun.sh --clean >/dev/null 2>&1
tools/prun.sh start experiments/ini/perf/bench.ini "$@" >/dev/null 2>&1 || { echo "start 실패"; exit 2; }
LOG=/tmp/osa-run/default/log
python3 - "$LOG" <<'PY'
import re, sys, time
log = sys.argv[1]
seen, t0 = {}, None
pat = re.compile(r"\[BENCH\] (begin|p\d \w+|p\d done|end)")
deadline = time.time() + 300
while time.time() < deadline:
    try:
        txt = open(log, "rb").read().decode("utf-8", "replace")
    except FileNotFoundError:
        time.sleep(0.2); continue
    for m in pat.finditer(txt):
        k = m.group(1)
        if k in seen: continue
        seen[k] = time.time()
        if k == "begin": t0 = seen[k]
    if "end" in seen: break
    time.sleep(0.2)
if t0 is None: print("BENCH 시작을 못 봤다"); sys.exit(1)
order = sorted(seen, key=lambda k: seen[k])
prev = None
for k in order:
    dt = seen[k] - t0
    span = "" if prev is None else f"  (+{seen[k]-seen[prev]:5.2f}s)"
    print(f"  {k:12s} t={dt:6.2f}s{span}")
    prev = k
print(f"  ── 합계 {seen['end']-t0:.2f}s" if "end" in seen else "  ── 미완")
PY
tools/prun.sh --clean >/dev/null 2>&1
