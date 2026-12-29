#!/bin/bash
# tools/perfcase-run.sh — 성능 케이스 커널(PERFR.COM)을 축마다 N 판 돌린다 (docs/cpu/DESIGN-PERF-CASES.md)
#
#   tools/perfcase-run.sh [-a "ours dosbox"] [-n 판수] [-m time|count] [-M real|v86|pm32] [-o 출력디렉터리] <시나리오...|*>
#
#   -M real   (기본) PERFR.COM, FreeDOS 메뉴 4 (HIMEMX 만 = 리얼 모드)
#   -M v86    PERFR.COM, FreeDOS 메뉴 2 (JEMMEX = V86).  ★DOSBox 엔 V86 호스트가 없다 — DOSBox 축은 같은 .COM 을
#             리얼 모드로 돈다.  그래서 이 모드의 비는 «EMM386 아래 DOS 프로그램: 우리 vs DOSBox» 다.
#   -M pm32   PERFP.EXE (같은 커널, wcc386 + DOS/4GW), 메뉴 4 — DOS/4GW 가 XMS 로 원시 진입 = 페이징 꺼짐.
#             DOSBox 는 EMS 를 끈다(ems=false) — 켜 두면 DOS/4GW 가 VCPI 로 들어가 페이징이 켜진다.
#   -M pm32pg PERFP.EXE, 메뉴 4 + `SET DOS4GVM=1` — DOS/4GW 의 가상 메모리 관리자가 페이징을 켠다 (두 축 같은 조건).
#             ★DOSBox 는 EMS 를 켜도 DOS/4GW 가 VCPI 가 아니라 XMS 로 들어가 페이징이 꺼진 채다 (실측 CR0=0x11) —
#             그래서 페이징은 확장기 쪽에서 켠다.
#   -M pm32vcpi PERFP.EXE, 메뉴 2 (JEMMEX) — VCPI 진입 = 페이징 켜짐 + IRQ 반사가 V86 (Doom2 벤치의 EMM386 조건).
#             우리 축만 (DOSBox 는 이 조건을 못 만든다 — 대조군은 pm32pg 의 DOSBox).
#   -M pm32nf · pm32pgnf · pm32vcpinf  위 셋과 같고 커널 시간 구간의 DS·ES·SS 가 비평탄 (PERFP `nf` — limit 256 MB).
#             DJGPP 앱(Quake)의 조건.  평탄 판과의 차 = 세그먼트 게이트 비용.
#   ★두 축의 CR0 은 PERFP 가 첫 줄 `[perf] cpu cs=.. cr0=..` 로 스스로 찍는다 — tools/perfcase-check.py 가 모드와 대조한다.
#   -s <대상> 시간 판에도 JIT_STATS 를 국면 경계에서 찍는다 (fam 제외 — fam 은 명령마다 브릿지를 굽는다).
#   -p        우리 축 판 동안 VMM 에 `perf stat -I 250 --per-thread` 를 붙인다 → <판>.perf.  사건 = PERF_EVENTS
#             (기본 사이클·명령·분기 예측 실패·L1i·iTLB).  PERF_RECORD=1 이면 stat 대신 `perf record` → <판>.data.
#             국면 구간 합은 tools/perfcase-wobble.py 가 .wall 도착 시각으로 자른다 — «같은 일을 하는데 더 오래» 인지
#             (명령 수 같고 IPC 가 다르다 = 호스트 쪽 배치) «일이 더 많은지» 를 가른다.
#             예: -s core,link,inval,term  (흔들림 조사: 느린 판과 빠른 판의 경로 사건 비교).  mem·dev 는 거절한다.
#
#   -m time   (기본) 시간 판 — 계측 없음.  우리 축은 프로덕션 빌드 그대로.
#   -m count  빈도 판 — 우리 축만.  JIT_STATS=fam,mem,link,term 을 무장하고(주기는 길게) 커널이 국면 경계에서
#             PERF_PHASE 로 델타를 찍게 한다.  시간은 버린다(브릿지 비용이 섞인다).
#
# 부팅 = FreeDOS 픽스처 build/fixtures/perfcase.img (FD14FLP 사본 · FDCONFIG 메뉴 4 = HIMEMX 만 ·
#   FDAUTO 머리에서 C:\PERF.BAT).  돌릴 시나리오는 PERF.BAT 한 줄이다 — 판마다 이 스크립트가 쓴다.
#   DOSBox 는 PERFR.COM 이 든 디렉터리를 C: 로 마운트하고 표준출력을 파일로 돌린다.
# 결과 = <출력>/<축>/<모드>.<판>.log  (ours: VMM 로그 사본 · dosbox: PERFR 표준출력), 벽시계 도착은 .wall
#
# ★성능 측정이다 — 호스트가 한가할 때.  축은 차례로 돈다.
set -u
set -f   # ★시나리오 «*» 가 셸 글롭으로 파일 이름이 되지 않게 (2026-09-28: 4 시간짜리 라운드가 warm 만 돌았다)
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT" || exit 2
AXES="ours dosbox"; N=3; MODE=time; OUT=""; CPU=real; TSTATS=""; PERFSTAT=""
while getopts "a:n:m:M:o:s:p" o; do case $o in a) AXES=$OPTARG;; n) N=$OPTARG;; m) MODE=$OPTARG;; M) CPU=$OPTARG;; o) OUT=$OPTARG;; s) TSTATS=$OPTARG;; p) PERFSTAT=1;; *) exit 2;; esac; done
# ★-s 는 «번역된 코드를 안 바꾸는» C 쪽 계수기만: fam(명령마다 브릿지) · mem(접근 계수 경로, 장치 직행을 끈다) · dev 는 시간을
#   바꾼다 — mem 을 붙인 판에서 sum32 가 4.0 → 11.6 s 가 됐다 (2026-09-28 실측).
# ★-s 는 «번역된 코드를 안 바꾸는» C 쪽 계수기만: fam(명령마다 브릿지) · mem(접근 계수 경로, 장치 직행을 끈다) · dev 는 시간을
#   바꾼다 — mem 을 붙인 판에서 sum32 가 4.0 → 11.6 s 가 됐다 (2026-09-28 실측).
case ",$TSTATS," in *,fam,*|*,mem,*|*,dev,*|*,all,*) echo "perfcase-run: -s 에 fam·mem·dev 는 안 된다 (번역 코드를 바꿔 시간을 흔든다) — -m count 로" >&2; exit 2;; esac
shift $((OPTIND - 1))
[ $# -ge 1 ] || { echo "usage: perfcase-run.sh [-a 축] [-n 판] [-m time|count] [-o 출력] <시나리오...|*>" >&2; exit 2; }
case "$MODE" in time|count) ;; *) echo "perfcase-run: -m time|count" >&2; exit 2;; esac
case "$CPU" in
    real) MENU=4; BIN=build/tests/perfr.com; EXE=PERFR.COM ;;
    v86)  MENU=2; BIN=build/tests/perfr.com; EXE=PERFR.COM ;;
    pm32) MENU=4; BIN=build/tests/perfp.exe; EXE=PERFP.EXE; DBEMS=false ;;
    pm32pg) MENU=4; BIN=build/tests/perfp.exe; EXE=PERFP.EXE; DBEMS=false; VM=1 ;;
    pm32vcpi) MENU=2; BIN=build/tests/perfp.exe; EXE=PERFP.EXE ;;
    pm32nf) MENU=4; BIN=build/tests/perfp.exe; EXE=PERFP.EXE; DBEMS=false; NF="nf " ;;
    pm32pgnf) MENU=4; BIN=build/tests/perfp.exe; EXE=PERFP.EXE; DBEMS=false; VM=1; NF="nf " ;;
    pm32vcpinf) MENU=2; BIN=build/tests/perfp.exe; EXE=PERFP.EXE; NF="nf " ;;
    *) echo "perfcase-run: -M real|v86|pm32|pm32pg|pm32vcpi|pm32nf|pm32pgnf|pm32vcpinf" >&2; exit 2 ;;
esac
DOS4GW=tools/watcom/binw/dos4gw.exe
[ "$MODE" = count ] && AXES=ours
ARGS="$*"
# ★기대 국면 수 — 판마다 대조해 틀리면 멈춘다 (2026-09-28: `*` 가 글롭으로 펼쳐져 4 시간 동안 warm 만 돌았는데 아무도 몰랐다).
#   `*` = PERFR 커널 표의 항목 수 (tools/tests/perf/perfr.c 의 g_k), 나머지는 이름 하나에 하나.
NTAB=$(awk '/^static const kern_t g_k\[\]/{p=1;next} p&&/^};/{exit} p&&/^ *\{ "/{n++} END{print n+0}' tools/tests/perf/perfr.c)
EXPECT=0; for w in $ARGS; do if [ "$w" = "*" ]; then EXPECT=$((EXPECT + NTAB)); else EXPECT=$((EXPECT + 1)); fi; done
OUT=${OUT:-bench-results/$(date +%Y%m%d-%H%M)-perfcase}
mkdir -p "$OUT"
LIMIT=${PERF_LIMIT:-900}

make --no-print-directory -s "$BIN" >/dev/null || { echo "perfcase-run: $BIN 빌드 실패" >&2; exit 2; }
# ★판마다 픽스처·DOSBox 디렉터리에 «이» 사본을 넣는다 — 돌고 있는 동안 build/ 가 다시 빌드돼도 판이 섞이지 않게.
SNAP=$(mktemp -d); cp "$BIN" "$SNAP/$EXE"; trap 'rm -rf "$SNAP"' EXIT

# ── 픽스처 ───────────────────────────────────────────────────────────────────
BASE=experiments/masters/installed/FD14FLP-installed.img
FIX=build/fixtures/perfcase.img      # ★`%-rm.img` 이름은 Makefile 의 testcpu 픽스처 규칙에 걸려 prun 이 조용히 다시 굽는다
INI=${PERF_INI:-experiments/ini/perf/perfr-rm.ini}   # PERF_INI = 조건 스윕용 (게스트 메모리 크기 등)
mt() { MTOOLS_SKIP_CHECK=1 "$@"; }
OFF=$(( $(sfdisk -d "$BASE" 2>/dev/null | awk '/start=/{s=$4} END{gsub(",","",s); print s+0}') * 512 ))
[ "$OFF" -gt 0 ] || { echo "perfcase-run: C: 오프셋을 못 구함" >&2; exit 2; }
fixture() {
    if [ ! -f "$FIX" ]; then
        mkdir -p build/fixtures
        cp --reflink=auto "$BASE" "$FIX" || exit 2
        local c a; c=$(mktemp); a=$(mktemp)
        mt mtype -i "$FIX@@$OFF" ::/FDCONFIG.SYS > "$c"
        cp "$c" build/fixtures/perfcase-FDCONFIG.orig
        mt mtype -i "$FIX@@$OFF" ::/FDAUTO.BAT > "$a"
        python3 - "$a" <<'PY'
import sys; p = sys.argv[1]; d = open(p, 'rb').read()
nl = b'\r\n' if b'\r\n' in d else b'\n'; l = d.split(nl)
open(p, 'wb').write(nl.join(l[:1] + [b'CALL C:\\PERF.BAT'] + l[1:]))
PY
        mt mcopy -o -i "$FIX@@$OFF" "$a" ::/FDAUTO.BAT
        rm -f "$c" "$a"
    fi
    # 메뉴 = 모드 (판마다 다시 쓴다 — 픽스처는 모드 사이에 공유된다)
    local c; c=$(mktemp)
    python3 - build/fixtures/perfcase-FDCONFIG.orig "$c" "$MENU" <<'PY'
import sys, re; d = open(sys.argv[1], 'rb').read()
assert b'MENUDEFAULT=2,5' in d, "FDCONFIG 메뉴 기본값이 예상과 다르다"
open(sys.argv[2], 'wb').write(d.replace(b'MENUDEFAULT=2,5', b'MENUDEFAULT=' + sys.argv[3].encode() + b',1'))
PY
    mt mcopy -o -i "$FIX@@$OFF" "$c" ::/FDCONFIG.SYS || exit 2; rm -f "$c"
    mt mcopy -o -i "$FIX@@$OFF" "$SNAP/$EXE" "::/$EXE" || exit 2
    [ "${EXE}" = PERFP.EXE ] && { mt mcopy -o -i "$FIX@@$OFF" "$DOS4GW" ::/DOS4GW.EXE || exit 2; }
    local b; b=$(mktemp)
    { [ "${EXE}" = PERFP.EXE ] && printf 'SET DOS4G=QUIET\r\n'; [ -n "${VM:-}" ] && printf 'SET DOS4GVM=1\r\n'; printf 'C:\\%s %s%s\r\n' "$EXE" "${NF:-}" "$ARGS"; } > "$b"
    mt mcopy -o -i "$FIX@@$OFF" "$b" ::/PERF.BAT || exit 2
    mt mcopy -n -i "$FIX@@$OFF" ::/PERF.BAT "$b.back" && cmp -s "$b" "$b.back" || { echo "perfcase-run: PERF.BAT 되읽기 불일치" >&2; exit 2; }
    rm -f "$b" "$b.back"
}

# ── 한 판 ────────────────────────────────────────────────────────────────────
LOG=/tmp/osa-run/default/log
run_ours() {   # run_ours <결과 로그> <VAR=val...>
    local dst=$1; shift
    fixture
    tools/prun.sh --clean >/dev/null 2>&1
    tools/prun.sh start "$INI" "$@" >/dev/null 2>&1 || { echo "  prun start 실패"; return 1; }
    local ppid=""
    if [ -n "$PERFSTAT" ]; then
        local vpid; vpid=$(tools/prun.sh status 2>/dev/null | sed -n 's/.*pid=\([0-9]*\).*/\1/p')
        if [ -n "$vpid" ]; then
            date +%s.%N > "$dst.perf.t0"
            if [ -n "${PERF_RECORD:-}" ]; then     # 표본 판: 뜨거운 호스트 주소 (perf report --sort dso,sym)
                perf record -F 1999 -e cycles -p "$vpid" -o "$dst.data" >/dev/null 2>&1 & ppid=$!
            else
                perf stat -I 250 --per-thread -x, -e "${PERF_EVENTS:-cycles,instructions,branch-misses,L1-icache-load-misses,iTLB-load-misses}" \
                    -p "$vpid" -o "$dst.perf" >/dev/null 2>&1 & ppid=$!
            fi
        else echo "  perf: VMM pid 을 못 찾음"; fi
    fi
    # 벽시계 도착: [perf] 줄이 로그에 처음 보인 시각 (0.2 s 폴링) — 게스트 시간 = 벽시계 확인용
    python3 - "$LOG" "$dst.wall" "$LIMIT" <<'PY'
import sys, time, os
log, out, lim = sys.argv[1], sys.argv[2], float(sys.argv[3])
t0 = time.time(); seen = 0; w = open(out, 'w')
while time.time() - t0 < lim:
    try: lines = [l[l.index(b'[perf] '):] for l in open(log, 'rb').read().split(b'\n') if b'[perf] ' in l]
    except OSError: lines = []
    now = time.time()
    for l in lines[seen:]:
        w.write(f"{now:.3f} {l.decode('utf-8','replace')}\n"); w.flush()
    seen = len(lines)
    if any(l.startswith(b'[perf] end') for l in lines): sys.exit(0)
    time.sleep(0.2)
sys.exit(1)
PY
    local rc=$?
    [ -n "$ppid" ] && { kill -INT "$ppid" 2>/dev/null; wait "$ppid" 2>/dev/null; }
    tools/prun.sh stop >/dev/null 2>&1
    cp "$LOG" "$dst" 2>/dev/null
    tools/prun.sh --clean >/dev/null 2>&1
    [ $rc = 0 ] || echo "  HANG ${LIMIT}s"
    return $rc
}
run_dosbox() {   # run_dosbox <결과 로그>
    local dst=$1 DB=build/perf-dosbox/c DBX=build/perf-dosbox/x DOSBOX
    DOSBOX=$(tools/osa-tool.sh dosbox) || exit 2
    rm -rf build/perf-dosbox; mkdir -p "$DB" "$DBX"
    cp "$SNAP/$EXE" "$DB/$EXE"
    [ "${EXE}" = PERFP.EXE ] && cp "$DOS4GW" "$DB/DOS4GW.EXE"
    {   printf '[sdl]\nfullscreen = false\noutput = texture\n'
        printf '[dosbox]\nmachine = svga_s3\nmemsize = 64\n'
        printf '[cpu]\ncore = dynamic\ncputype = pentium_mmx\ncpu_cycles = max\ncpu_cycles_protected = max\n'
        printf '[dos]\nems = %s\n' "${DBEMS:-true}"
        printf '[autoexec]\nmount c %s\nc:\n' "$ROOT/$DB"
        [ "${EXE}" = PERFP.EXE ] && printf 'SET DOS4G=QUIET\n'
        [ -n "${VM:-}" ] && printf 'SET DOS4GVM=1\n'
        printf '%s %s%s > C:\\PERF.TXT\nexit\n' "${EXE%.*}" "${NF:-}" "$ARGS"; } > "$DBX/perf.conf"
    local disp=:$(( 200 + RANDOM % 50 ))
    Xvfb "$disp" -screen 0 1024x768x24 -nolisten tcp >/dev/null 2>&1 & local xv=$!
    sleep 1
    date +%s.%N > "$dst.wall"      # DOSBox 는 도착 시각 채널이 없다 — 프로세스 전체 벽시계만 (국면 합과 대조)
    DISPLAY=$disp SDL_AUDIODRIVER=dummy timeout "$LIMIT" "$DOSBOX" --noprimaryconf --conf "$ROOT/$DBX/perf.conf" \
        > "$DBX/dosbox.log" 2>&1
    local rc=$?
    date +%s.%N >> "$dst.wall"
    kill "$xv" 2>/dev/null
    local f; f=$(find "$DB" -iname perf.txt | head -1)
    [ -n "$f" ] && tr -d '\r' < "$f" > "$dst"
    grep -q '^\[perf\] end' "$dst" 2>/dev/null || { echo "  DOSBox: end 줄 없음 (rc=$rc)"; return 1; }
}

{ echo "# perfcase-run $(date '+%F %T')"; echo "HEAD $(git rev-parse --short HEAD)$(git diff --quiet HEAD -- src || echo ' (+src 변경)')"
  echo "축: $AXES · 판: $N · 모드: $MODE · CPU 모드: $CPU (메뉴 $MENU, $EXE${DBEMS:+, DOSBox ems=$DBEMS}) · 시나리오: $ARGS${TSTATS:+ · 시간 판 계수기: $TSTATS}"
  [ "$CPU" = v86 ] && echo "★DOSBox 축은 V86 이 아니라 리얼 모드다 (V86 호스트 없음)"; } > "$OUT/meta.txt"
echo "perfcase-run: → $OUT  (축 $AXES · ${N}판 · $MODE · $CPU · $ARGS)"
STATS="JIT_STATS=fam:99999,mem:99999,link:99999,term:99999"
for ax in $AXES; do
    mkdir -p "$OUT/$ax"
    for i in $(seq 1 "$N"); do
        echo "  [$ax] $MODE #$i ..."
        case "$ax:$MODE" in
            ours:time)   if [ -n "$TSTATS" ]; then
                             run_ours "$OUT/$ax/time.$i.log" "JIT_STATS=$(echo "$TSTATS" | sed 's/\([a-z]*\)/\1:99999/g')" ${PERF_VMM_ENV:-}
                         else run_ours "$OUT/$ax/time.$i.log" ${PERF_VMM_ENV:-}; fi ;;
            ours:count)  run_ours "$OUT/$ax/count.$i.log" "$STATS" ;;
            dosbox:time) run_dosbox "$OUT/$ax/time.$i.log" ;;
            *) echo "perfcase-run: 축 '$ax' 모름" >&2; exit 2 ;;
        esac
        L="$OUT/$ax/$MODE.$i.log"
        NPH=$(/bin/grep -a -c '\[perf\] [a-z0-9]* reps=' "$L" 2>/dev/null); NPH=${NPH:-0}
        echo "     국면 $NPH / 기대 $EXPECT"
        BAD=""
        [ "$NPH" = "$EXPECT" ] || BAD="국면 수 $NPH ≠ 기대 $EXPECT"
        /bin/grep -aq '\[perf\] unknown' "$L" 2>/dev/null && BAD="$BAD · 모르는 시나리오: $(/bin/grep -a -o '\[perf\] unknown [^ ]*' "$L" | head -3 | tr '\n' ' ')"
        /bin/grep -aq '\[perf\] end' "$L" 2>/dev/null || BAD="$BAD · end 줄 없음"
        if [ -n "$BAD" ]; then
            echo "perfcase-run: ✗ $ax $MODE #$i 무효 — $BAD" | tee -a "$OUT/FAILED"
            exit 3
        fi
    done
done
