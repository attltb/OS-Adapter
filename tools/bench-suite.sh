#!/bin/bash
# tools/bench-suite.sh — 벤치 앱 묶음을 여러 축에서 N 판씩 돌리고 비교표를 만든다.
#
#   tools/bench-suite.sh [-n 판수] [-a "축..."] [-o 출력디렉터리] [앱...]
#       기본: -n 2 · -a "ours 86box dosbox" · 앱 = dhry whet pcpb 3dbench doom2 quake (+ speedsys, 실 BIOS ini 일 때)
#       축 = ours · 86box · dosbox · qkvm · qtcg (tools/bench-app.sh) — «ours@모델» 은 CPU=모델 노브를 넘긴다
#            (ours@HV_ONLY · ours@JIT_ONLY · ours@HYBRID → 출력 디렉터리 ours-<모델>)
#   tools/bench-suite.sh --table <출력디렉터리>      # 이미 돈 결과로 표만 다시
#   ★안전장치 (12-14 · tools/bench-guard.sh): 시작 전 사전 점검 · 판마다 검사 (남은 에뮬레이터 · 판정 · 시계 비율 · 점수 ·
#     BENCH_BASELINE=<예전 결과 폴더> 이면 같은 축·앱 중앙값 ±BENCH_BASE_TOL (기본 0.30)) — 걸리면 멈추고 경보 · 종료 코드 3 · <출력>/STOPPED.txt.
#   ★이어 돌리기: 같은 출력 폴더로 다시 부르면 판정 OK 인 판은 건너뛴다 (멈춘 판부터 이어진다).
#   BENCH_INI=experiments/ini/msdoskr/trio64-real/bench.ini tools/bench-suite.sh ...   # 실 BIOS 축 (방 = msdoskr/<방>/bench.ini)
#
# 한 판 = tools/bench-app.sh 한 번(부팅부터).  결과는 <출력>/<축>/<앱>.<판>.out 과
# 화면 png, 표는 <출력>/table.md.  기본 출력 = bench-results/<날짜-시각>/ (프로젝트 루트,
# 사용자가 직접 열어 볼 수 있는 자리 — build/ 는 언제든 지워진다).
#
# ★성능 측정이다 — 돌리기 전에 호스트가 한가한지 확인한다.  축들은 판마다 번갈아 차례로 돈다(동시에
#   돌리면 서로의 수치를 흔든다).  86Box 는 게스트 시계라 호스트 부하에 덜 민감하지만
#   우리 축과 DOSBox 는 벽시계 축이다.
# ★수치는 앱 «자신이» 잰 값이다(Dhrystone/s · MIPS · fps).  3DBench·SpeedSys 는 점수가
#   화면에만 나오므로 표에는 결과 화면 경로가 들어간다.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT" || exit 2

table() {   # table <출력디렉터리>
python3 - "$1" <<'PY'
import os, re, sys, glob, json, subprocess, statistics as st
out = sys.argv[1]
ORDER = ["ours", "ours-HV_ONLY", "ours-JIT_ONLY", "ours-HYBRID", "86box", "dosbox", "qkvm", "qtcg"]
AX = [a for a in ORDER if os.path.isdir(f"{out}/{a}")] + sorted(d for d in os.listdir(out) if os.path.isdir(f"{out}/{d}") and d not in ORDER and not d.startswith("_"))
APPS = ["dhry", "dhryL", "dhryXL", "whet", "whetL", "pcpb", "3dbench", "doom2", "doom2d1", "doom2d2", "heretic", "quake", "quaked2", "quaked3",
        "topbench", "chrisb", "speedsys"]
UNIT = {"dhry": "Dhrystones/s", "dhryL": "Dhrystones/s (5천만 회)", "dhryXL": "Dhrystones/s (5억 회)", "whet": "MIPS", "whetL": "MIPS (10만 회)", "pcpb": "fps (VGA 320×200)", "3dbench": "fps (1.0c, 화면 해독)",
        "doom2": "fps (demo3)", "quake": "fps (demo1)", "speedsys": "(화면)",
        "doom2d1": "fps (demo1)", "doom2d2": "fps (demo2)", "heretic": "fps (demo1)",
        "quaked2": "fps (demo2)", "quaked3": "fps (demo3)", "topbench": "(화면)", "chrisb": "fps"}
sys.path.insert(0, os.path.join(os.getcwd(), "tools")); from bench_score import score   # 점수 읽기는 bench-run-check 와 같은 코드
rows, notes = [], []
# SpeedSys: 점수가 결과 화면에만 있다 — tools/speedsys-score.py 로 읽어 항목마다 한 줄.
SS_ROWS = [("cpu", "CPU 점수"), ("hdd", "HDD 점수"), ("vesa_kbs", "VESA 대역폭 KB/s"),
           ("seek_avg_ms", "평균 탐색 ms"), ("access_ms", "임의 접근 ms"), ("read_buf_kbs", "버퍼 읽기 KB/s"),
           ("read_lin_kbs", "선형 읽기 KB/s"), ("verify_kbs", "선형 검증 KB/s")]
def speedsys_rows():
    per = {}
    for a in AX:
        runs = sorted(glob.glob(f"{out}/{a}/speedsys.*.out"))
        vals, bad = {k: [] for k, _ in SS_ROWS}, []
        for r in runs:
            t = open(r, encoding="utf-8", errors="replace").read()
            v = re.search(r"── 판정: (\S+)", t)
            if not v or v.group(1) != "OK": bad.append(v.group(1) if v else "?"); continue
            png = r[:-4] + "-result.png"
            if not os.path.exists(png): continue
            p = subprocess.run(["tools/speedsys-score.py", png, "--json"], capture_output=True, text=True)
            try: d = json.loads(p.stdout)
            except ValueError: continue
            for k, _ in SS_ROWS:
                if d.get(k) is not None: vals[k].append(d[k])
        per[a] = (vals, bad, len(runs))
    for k, label in SS_ROWS:
        cells = []
        for a in AX:
            vals, bad, n = per[a]
            v = vals[k]
            if not n: cells.append("—"); continue
            c = (f"{st.median(v):,.2f}" + (f" ({min(v):,.2f}~{max(v):,.2f})" if len(v) > 1 else "")) if v else "—"
            if bad: c += f" ⚠{'/'.join(sorted(set(bad)))} {len(bad)}/{n}"
            cells.append(c)
        rows.append((f"speedsys", label, cells))
present = sorted({os.path.basename(f).split(".")[0] for a in AX for f in glob.glob(f"{out}/{a}/*.out")},
                 key=lambda a: APPS.index(a) if a in APPS else 99)
for app in present:
    if app == "speedsys":
        speedsys_rows(); continue
    cells, extra = [], []
    for a in AX:
        runs = sorted(glob.glob(f"{out}/{a}/{app}.*.out"))
        if not runs: cells.append("—"); continue
        vals, verd, ratios, gaps = [], [], [], []
        for r in runs:
            t = open(r, encoding="utf-8", errors="replace").read()
            v = re.search(r"── 판정: (\S+)", t); verd.append(v.group(1) if v else "?")
            gp = re.search(r"jit-gap=(\d+)", t)
            if gp and int(gp.group(1)): gaps.append(int(gp.group(1)))
            rt = re.search(r"ratio=([\d.]+)", t)
            if rt: ratios.append(float(rt.group(1)))
            s = score(app, t, r)                          # 3DBench 는 결과 화면 해독
            if s is not None: vals.append(s)
        bad = [v for v in verd if v != "OK"]
        if vals:
            c = f"{st.median(vals):,.1f}" + (f" ({min(vals):,.1f}~{max(vals):,.1f})" if len(vals) > 1 else "")
        else:
            shots = sorted(glob.glob(f"{out}/{a}/{app}.*-result.png"))
            c = f"[화면]({os.path.relpath(shots[-1], out)})" if shots and not bad else "—"
        if bad: c += f" ⚠{'/'.join(sorted(set(bad)))} {len(bad)}/{len(verd)}"
        if gaps: c += f" ⚠jit-gap {max(gaps)}"
        cells.append(c)
        if ratios: extra.append(f"{a} 벽시계/게스트 {min(ratios):.3f}~{max(ratios):.3f}")
    rows.append((app, UNIT.get(app, ""), cells))
    if extra: notes.append(f"- {app}: " + " · ".join(extra))
with open(f"{out}/table.md", "w") as f:
    f.write("| 앱 | 단위 | " + " | ".join(AX) + " |\n|---|---|" + "---|" * len(AX) + "\n")
    for app, u, cells in rows:
        f.write(f"| {app} | {u} | " + " | ".join(cells) + " |\n")
    if notes: f.write("\n" + "\n".join(notes) + "\n")
print(open(f"{out}/table.md").read())
PY
}

if [ "${1:-}" = --table ]; then table "${2:?출력디렉터리}"; exit; fi

N=2; AXES="ours 86box dosbox"; OUT=""
while getopts "n:a:o:" o; do case $o in n) N=$OPTARG;; a) AXES=$OPTARG;; o) OUT=$OPTARG;; *) exit 2;; esac; done
shift $((OPTIND - 1))
APPS=${*:-dhry whet pcpb 3dbench doom2 quake}
# SpeedSys 는 실 BIOS 축 전용이다(SeaBIOS 에서는 BIOS 식별 단계에서 멈춘다 — tools/bench-app.sh 앱 표).
# 기본 목록을 쓸 때, ini 가 실 BIOS 면 넣는다.
if [ $# -eq 0 ] && [ "$(python3 tools/config.py machine "${BENCH_INI:-experiments/ini/msdoskr/trio64/bench.ini}" system_bios 2>/dev/null)" = real ]; then
    APPS="$APPS speedsys"
fi
OUT=${OUT:-bench-results/$(date +%Y%m%d-%H%M)}
mkdir -p "$OUT"
{ echo "# bench-suite $(date '+%F %T')"; echo "HEAD $(git rev-parse --short HEAD)$(git diff --quiet HEAD -- src || echo ' (+src 변경)')"
  echo "축: $AXES · 판: $N · 앱: $APPS"; echo "ini: ${BENCH_INI:-experiments/ini/msdoskr/trio64/bench.ini}"; /bin/grep -E "^[[:space:]]*#define[[:space:]]+(DEBUG_|JIT_)" src/config.h 2>/dev/null | head -20; } >> "$OUT/meta.txt"   # 이어 돌리기면 뒤에 덧붙인다
tools/bench-share.py stamp "$OUT"
echo "bench-suite: → $OUT  (축 $AXES · ${N}판 · $APPS)"
. tools/bench-guard.sh; guard_init "$OUT"
# shellcheck disable=SC2086
guard_preflight dos $AXES

# ★축을 판마다 번갈아 돈다 (앱 → 판 → 축) — 축을 몰아 돌면 (우리 3 판 → QEMU 3 판) 호스트 시간대 흔들림이 축 차이로 섞인다
#   (12-13 PC Player: 몰아 돈 −1.2 % · 번갈아 −0.6 % · 같은 날 우리 판끼리 2 % · BENCH-COMPARISON §5).
for axspec in $AXES; do mkdir -p "$OUT/${axspec/@/-}"; done
for app in $APPS; do
    for i in $(seq 1 "$N"); do
        for axspec in $AXES; do
            ax=${axspec%%@*}; KNOB=(); [[ "$axspec" == *@* ]] && KNOB=("CPU=${axspec#*@}")
            od=${axspec/@/-}
            if grep -q '^── 판정: OK' "$OUT/$od/$app.$i.out" 2>/dev/null; then echo "  [$od] $app #$i — 이미 OK · 건너뜀"; continue; fi
            ok=0
            for try in $(seq 0 "${BENCH_RETRY:-2}"); do
                echo "  [$od] $app #$i ...$([ "$try" -gt 0 ] && echo " (다시 재기 $try)")"
                tools/bench-app.sh --axis "$ax" "$app" "${KNOB[@]}" > "$OUT/$od/$app.$i.out" 2>&1
                echo "     $(grep -m1 '── 판정' "$OUT/$od/$app.$i.out")"
                [ -f "build/bench-app/$ax/$app.vmm.log" ] && mv "build/bench-app/$ax/$app.vmm.log" "$OUT/$od/$app.$i.vmm.log"
                for x in pin.log qemu.log; do [ -f "build/bench-app/$ax/$app.$x" ] && mv "build/bench-app/$ax/$app.$x" "$OUT/$od/$app.$i.$x"; done
                for p in "build/bench-app/$ax/$app.png" "build/bench-app/$ax/$app-result.png" "build/bench-app/$ax/$app"-s[0-9][0-9].png; do
                    [ -f "$p" ] && cp "$p" "$OUT/$od/$(basename "${p%.png}" | sed "s/^$app/$app.$i/").png"
                done
                BASE=(); [ -n "${BENCH_BASELINE:-}" ] && BASE=(--base "$BENCH_BASELINE" --axis "$od" --tol "${BENCH_BASE_TOL:-0.30}")
                if guard_check "[$od] $app #$i" tools/bench-run-check.py dos "$OUT/$od/$app.$i.out" "$app" "${BASE[@]}"; then ok=1; break; fi
                guard_keep "$od $app.$i try$try" "$OUT/$od/$app.$i".*
            done
            [ $ok = 1 ] || guard_gave_up "[$od] $app #$i"
        done
    done
done
table "$OUT"
[ "${BENCH_SHARE:-1}" = 0 ] || tools/bench-share.py record "$OUT"   # 다른 PC 와 나눠 볼 기록 (docs/bench · 커밋은 따로)
