#!/bin/bash
# tools/bench-app.sh — 벤치 앱 하나를 한 축에서 «끝까지 도는가» 확인하고 결과를 뽑는다.
#
#   tools/bench-app.sh list
#   tools/bench-app.sh [--axis ours|86box|dosbox|qkvm|qtcg] <앱> [VAR=val ...]
#                                   # 노브(VAR=val)는 ours 축에서 그대로 prun 에 넘어간다
#   묶음 실행·비교표 = tools/bench-suite.sh
#
# 축:
#   ours    prun + experiments/ini/msdoskr/trio64/bench.ini (장면 디스패처 마스터, S3 Trio64 — DOSBox svga_s3 와 같은 카드).
#           다른 방 = BENCH_INI=experiments/ini/msdoskr/<방>/bench.ini (카드 3 × BIOS 2).
#           0xE9 로그의 BMARK 줄에 게스트 TSC·BIOS 틱이 실려 오고, 그 순간의 호스트 시각을 VMM 이 [bmark-t] 로 찍는다 (게스트 시간 = TSC).
#           ★우리 축은 게스트 시간 = 벽시계여야 한다 — 둘이 어긋나면 그게 먼저다.
#   86box   같은 ini 를 86run 헤드리스로(ini 의 cpu_model — 기본 PII, BENCH86_MHZ 기본 300).  정본 오라클 —
#           ★게스트 시계로만 읽는다(호스트가 페이싱을 못 따라가면 벽시계가 늘어난다).
#           로그 채널이 없어서 끝 판정은 게스트 디스크의 C:\BOUT\END.TXT 다(verify-vga.sh
#           와 같은 방식).  키는 xdotool(86run key).
#   dosbox  DOSBox Staging, cycles=max · dynamic 코어 — 정확 에뮬이 아니라 «성능 고점»
#           참조.  마스터에서 뽑은 디렉터리를 C: 로 마운트하고 자기 Xvfb 안에서 돈다
#           (사용자 데스크톱을 건드리지 않는다).  끝 = DOSBox 프로세스 종료.
#   qkvm    QEMU (KVM) · qtcg = QEMU (TCG, 에뮬레이션) — 같은 마스터의 사본을 i440fx · PIIX IDE · 그 ini 의 카드 ·
#           소리 · RAM · CPU 로 띄운다 (config.py qemu-machine · QEMU 에 없는 것은 ini 의 [axis.qemu] 가 정한다 — 없으면 멈춘다).
#           BIOS = QEMU 의 SeaBIOS (우리 SeaBIOS 축과 같은 계열).  BMARK 줄은 0xE9 → -debugcon 파일 — 시작·끝 판정은 그 줄.
#           ★코어: vCPU 스레드만 격리 코어, 나머지는 하우스키핑 (tools/pin-emu.sh — 우리 VMM 과 같은 꼴).  DOSBox 도 같다.
#           오디오 = 호스트 스피커 (pa · 12-11 사용자: 대조군 소리도 듣는다 — 우리 축도 소리를 낸다).  BENCH_QAUDIO=none = 예전 (소리 없음).
#           ★pipewire 백엔드 아님 (12-13) — QEMU 11.1.4 의 pipewire 로는 SB16 을 쓰는 앱이 간헐로 멈춘다 (Trio64 heretic 8/15 · pa 0/10 ·
#           alsa 1/10 · none 0/12 · 멈춘 순간 PIC isr=01 irr=20 — IRQ0 처리 중 · SB16 IRQ5 대기 · bench-results/20261213-qkvm-hang).
#
# 판정:
#   OK      앱이 끝났다(ours: end 마커 · 86box: END.TXT · dosbox: 프로세스 종료).
#   HANG    제한 시간 안에 안 끝났다 — Quake GPF 류의 «막힘».
#   NOBOOT  begin 이 안 왔다 — 부팅·AUTOEXEC·장면 쪽 문제.
#   화면은 build/bench-app/<축>/<앱>.png(마지막) 에 남는다.
#
# 단계(앱 시작 뒤 차례로, ';' 구분) — 키를 기다리는 앱을 헤드리스로 넘긴다:
#   sleep N    N 초 (86box 축은 × BENCH86_SLOW, 기본 3 — 느린 오라클이 같은 지점에 오게)
#   shot       build/bench-app/<축>/<앱>-result.png — 점수가 화면에만 나오는 앱의 «결과»
#   key K      esc · enter (축마다 이름을 옮긴다)
#
# ★마스터는 공유 상태다(scene-set.sh 머리말) — 이 스크립트가 매번 자기 장면을 쓴다.
# ★결과 파일은 게스트가 살아 있는 동안 읽으면 flush 전일 수 있다 — 멈춘 뒤에 읽는다.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT" || exit 2
INI=${BENCH_INI:-experiments/ini/msdoskr/trio64/bench.ini}     # 방마다 msdoskr/<방>/bench.ini
MASTER=$(python3 tools/config.py c-image-source "$INI") || { echo "bench-app: $INI 의 C: 이미지를 못 읽었다" >&2; exit 2; }
tools/osad.py info "$MASTER" >/dev/null 2>&1 && { echo "$(basename "$0"): $MASTER is an .osad delta master (§master-delta) — this tool writes into the master; point it at a plain .img" >&2; exit 2; }
export SCENE_IMG=$MASTER     # scene-set.sh 가 같은 마스터에 쓰게
EXTRA=$(tools/assets.py dir bench-apps)
BOOT_SECS=180

# 앱 표: 이름|디렉터리|명령줄|결과 파일(C: 기준, 없으면 -)|제한 초|단계|플래그
#   플래그 notick = 앱이 INT 8 을 가로채고 BIOS 틱(0040:006C)을 안 올린다 — 게스트 구간이
#   무의미하므로 비율 검사를 하지 않는다(3DBench: 90 s 동안 95 틱, 2026-09-25 실측).
#   3DBench 는 1.0c(3DBENCH2) — 1.0 은 빠른 기계에서 33.3 fps 에 머문다(같은 날 실측).
#   Quake 는 timedemo 뒤 콘솔에 머물러 스스로 안 끝난다 — BQUIT.CFG 가 1250 프레임 뒤
#   quit 한다(앞의 startdemos 가 없으면 timedemo 결과가 안 찍히고, toggleconsole 이 없으면
#   quit 이 확인 메뉴에 걸린다 — 둘 다 DOSBox 에서 실측).  timedemo 는 969 프레임 고정.
#   quaked2·quaked3 = Quake 의 다른 데모 — 길이가 demo1 과 달라 BQUITL.CFG(대기 5000 프레임)로 끝낸다.
#   heretic·doom2d1·doom2d2 = Doom 엔진 timedemo (결과 줄은 doom2 와 같다).  topbench·chrisb = Phil 의 DOS 벤치 팩
#   (bench-apps:/dosbench/MARKS) — TOPBENCH 는 실제 프로그램에서 뗀 코드 조각을 섞어 잰다 (점수는 화면).
#   tscrate 는 벤치가 아니라 검증이다 — 게스트가 잰 TSC 속도(kHz).  모델 클럭이어야 한다
#   (docs/cpu/DESIGN-GUEST-TSC.md).
#   SpeedSys: 경고 화면(EMM386·SMARTDRV)에 Enter → CPU 벤치 → 드라이브 메뉴에 Enter → HDD 시험 →
#   결과 화면(shot = 점수, CPU 벤치·HDD 속도 모두 화면에만) → Esc 둘로 종료.  우리 축에서 드라이브 메뉴는
#   시작 ~77 s (메모리 시험이 길다 — 메뉴 전에 누른 Enter 는 버려진다, 2026-10-05 실측), HDD 시험은 ~60 s.
APPS='
dhry|\BENCH\DHRY|DHRY32 5000000 > C:\BOUT\DHRY.TXT|BOUT\DHRY.TXT|300||
whet|\BENCH\WHET|WHET32 10000 > C:\BOUT\WHET.TXT|BOUT\WHET.TXT|300||
dhryL|\BENCH\DHRY|DHRY32 50000000 > C:\BOUT\DHRY.TXT|BOUT\DHRY.TXT|300||
dhryXL|\BENCH\DHRY|DHRY32 500000000 > C:\BOUT\DHRY.TXT|BOUT\DHRY.TXT|900||
whetL|\BENCH\WHET|WHET32 100000 > C:\BOUT\WHET.TXT|BOUT\WHET.TXT|300||
pcpb|\BENCH\PCPBENCH|PCPBENCH /VGAMODE /ONCE > C:\BOUT\PCPB.TXT|BOUT\PCPB.TXT|300||
3dbench|\BENCH\3DBENCH2|3DBENCH2|-|300|sleep 30;shot;key esc|notick
doom2|\GAMES\DOOM2|DOOM2 -timedemo demo3 > C:\BOUT\DOOM2.TXT|BOUT\DOOM2.TXT|300||
quake|\BENCH\QUAKE|QUAKE -nocdaudio -condebug +timedemo demo1 +exec bquit.cfg|BENCH\QUAKE\ID1\QCONSOLE.LOG|400||
speedsys|\BENCH\SPEEDSYS|SPEEDSYS|-|400|sleep 15;key enter;sleep 90;key enter;sleep 90;shot;key esc;sleep 3;key esc|
tscrate|\BENCH|TSCRATE > C:\BOUT\TSCRATE.TXT|BOUT\TSCRATE.TXT|120||
exitrate|\BENCH|EXITRATE > C:\BOUT\EXITRATE.TXT|BOUT\EXITRATE.TXT|120||
benchcom|\BENCH|BENCH /D > C:\BOUT\BENCH.TXT|BOUT\BENCH.TXT|300||
heretic|\GAMES\HERETIC|HERETIC -timedemo demo1 > C:\BOUT\HERETIC.TXT|BOUT\HERETIC.TXT|300||
doom2d1|\GAMES\DOOM2|DOOM2 -timedemo demo1 > C:\BOUT\DOOM2D1.TXT|BOUT\DOOM2D1.TXT|300||
doom2d2|\GAMES\DOOM2|DOOM2 -timedemo demo2 > C:\BOUT\DOOM2D2.TXT|BOUT\DOOM2D2.TXT|300||
quaked2|\BENCH\QUAKE|QUAKE -nocdaudio -condebug +timedemo demo2 +exec bquitl.cfg|BENCH\QUAKE\ID1\QCONSOLE.LOG|500||
quaked3|\BENCH\QUAKE|QUAKE -nocdaudio -condebug +timedemo demo3 +exec bquitl.cfg|BENCH\QUAKE\ID1\QCONSOLE.LOG|500||
topbench|\BENCH\TOPBENCH|TOPBENCH -l /p|-|300|sleep 20;series 20 2;shot;key esc;sleep 3;key esc|
chrisb|\BENCH\CHRISB|CALL CBENCH|-|300|sleep 60;shot;key enter|
vidspeed|\BENCH\VIDSPEED|CALL VSPEED|BOUT\VIDSPEED.TXT|300||
doom1|\BENCH\DOOMS|DOOM -timedemo demo3 > C:\BOUT\DOOM1.TXT|BOUT\DOOM1.TXT|300||
vidspd4|\BENCH\VIDSPEED|VS4 * L S > C:\BOUT\VS4.TXT|BOUT\VS4.TXT|300||
'

AXIS=ours
[ "${1:-}" = --axis ] && { AXIS=${2:?--axis 값}; shift 2; }
case "$AXIS" in ours|86box|dosbox|qkvm|qtcg) ;; *) echo "bench-app: 모르는 축 '$AXIS'" >&2; exit 2 ;; esac
case "$AXIS" in     # 대조 도구의 자리 = tools/tools.conf · QEMU 는 최신 안정판 (배포판 8.2.2 는 낡았다 — 12-09)
qkvm|qtcg) QEMU_BIN=$(tools/osa-tool.sh qemu 11.1) || exit 2; QEMU_FW=(); for d in "${QEMU_BIN%/*}"/../qemu-*/pc-bios; do [ -d "$d" ] && QEMU_FW=(-L "$d"); done ;;
dosbox) DOSBOX=$(tools/osa-tool.sh dosbox) || exit 2 ;;
esac
if [ "${1:-}" = list ] || [ $# -lt 1 ]; then
    echo "앱: $(echo "$APPS" | cut -d'|' -f1 | xargs)"; [ $# -ge 1 ]; exit $?
fi
APP=$1; shift
ROW=$(echo "$APPS" | awk -F'|' -v a="$APP" '$1==a')
[ -n "$ROW" ] || { echo "bench-app: 모르는 앱 '$APP' — list 참조" >&2; exit 2; }
IFS='|' read -r _ DIR CMD RES LIMIT STEPS FLAGS <<<"$ROW"
# BENCH_LIMIT=<s> — 앱 표의 제한 대신 (짧은 판의 간헐 멈춤 반복 · SLOW · BENCH_Q_LIMIT 배수는 그대로 곱한다)
[ -n "${BENCH_LIMIT:-}" ] && LIMIT=$BENCH_LIMIT

mt() { MTOOLS_SKIP_CHECK=1 "$@"; }
c_off()   { echo $(( $(sfdisk -d "$1" 2>/dev/null | awk '/start=/{ s=$4; gsub(",","",s); print s; exit }') * 512 )); }   # C: image: first partition
mbr_off() { sfdisk -d "$1" 2>/dev/null | awk '/start=/{ s=$4; gsub(",","",s); if (s+0>m) m=s+0 } END{ print (m+0)*512 }'; }
MOFF=$(c_off "$MASTER")
RESP=${RES//\\//}

# ── ★공정 비교 환경 (2026-10-03): 마스터 CONFIG.SYS 메뉴 BENCH = HIMEM 만 (EMM386·한글·CD·SMARTDRV·MOUSE 없음) —
#   DOSBox 축(내장 XMS · EMS/UMB 끔 · 마우스 드라이버 끔)과 같은 환경.  EMM386 이 있으면 DOS/4GW 가 VCPI(V86 모니터 ·
#   페이징 · CR3 전환)로 돌아 Doom2 가 7.6 % 느렸다 (EMM386 812 → HIMEM 만 750 realtics).  메뉴 기본값은 실행 동안만
#   BENCH 로 바꾸고 끝나면(실패 포함) 되돌린다 — 마스터는 공유 상태다 (scene-set.sh 머리말).  86Box 축도 같은 마스터를
#   가져가므로 함께 맞는다.  BENCH_MENU=KDOS 면 한글 DOS 환경(EMM386 · TB35).
BENCH_MENU=${BENCH_MENU:-BENCH}
CFG_ORIG=$(mktemp); CFG_NEW=$(mktemp)
mt mcopy -n -i "$MASTER@@$MOFF" ::/CONFIG.SYS "$CFG_ORIG" || { echo "bench-app: CONFIG.SYS 를 못 읽었다" >&2; exit 2; }
grep -aq "^menuitem=$BENCH_MENU," "$CFG_ORIG" || { echo "bench-app: 마스터 CONFIG.SYS 에 메뉴 $BENCH_MENU 가 없다" >&2; exit 2; }
sed "s/^menudefault=[^,]*,/menudefault=$BENCH_MENU,/" "$CFG_ORIG" > "$CFG_NEW"
cfg_restore() { mt mcopy -o -i "$MASTER@@$MOFF" "$CFG_ORIG" ::/CONFIG.SYS 2>/dev/null; rm -f "$CFG_ORIG" "$CFG_NEW"; }
# 끝날 때: 띄운 축이 아직 살아 있으면 멈춘다 (도중 exit 가 에뮬레이터를 남기지 않게 · 12-13) · CONFIG.SYS 되돌림
axis_cleanup() { [ "${AXIS_UP:-0}" = 1 ] && stop_axis; }
trap 'axis_cleanup; cfg_restore' EXIT
mt mcopy -o -i "$MASTER@@$MOFF" "$CFG_NEW" ::/CONFIG.SYS || { echo "bench-app: CONFIG.SYS 를 못 썼다" >&2; exit 2; }

# ── 마스터 준비: BMARK.COM · 앱 사본 · 결과 폴더 (다를 때만 쓴다) ─────────────────
put() {   # put <로컬> <마스터 경로>
    local tmp; tmp=$(mktemp)
    if ! mt mcopy -n -i "$MASTER@@$MOFF" "::$2" "$tmp" 2>/dev/null || ! cmp -s "$tmp" "$1"; then
        mt mcopy -o -i "$MASTER@@$MOFF" "$1" "::$2" || { rm -f "$tmp"; exit 2; }
    fi
    rm -f "$tmp"
}
make --no-print-directory -s build/tests/bmark.com build/tests/tscrate.com build/tests/exitrate.com build/tests/bench.com >/dev/null || { echo "bench-app: BMARK/TSCRATE/BENCH.COM 빌드 실패" >&2; exit 2; }
put build/tests/bmark.com /BENCH/BMARK.COM
put build/tests/tscrate.com /BENCH/TSCRATE.COM
put build/tests/exitrate.com /BENCH/EXITRATE.COM   # 포트 읽기 한 번 = exit 왕복 한 번의 값 (BENCH-COMPARISON §exit-cost)
put build/tests/bench.com /BENCH/BENCH.COM
mt mmd -i "$MASTER@@$MOFF" ::/BOUT ::/BENCH/3DBENCH2 2>/dev/null
for f in "$EXTRA"/dosbench/MARKS/3DBENCH2/*; do put "$f" "/BENCH/3DBENCH2/$(basename "$f")"; done
put "$EXTRA/stage-extra/BQUIT.CFG" /BENCH/QUAKE/ID1/BQUIT.CFG
put "$EXTRA/stage-extra/BQUITL.CFG" /BENCH/QUAKE/ID1/BQUITL.CFG
for d in TOPBENCH CHRISB; do
    mt mmd -i "$MASTER@@$MOFF" ::/BENCH/$d 2>/dev/null
    for f in "$EXTRA"/dosbench/MARKS/$d/*; do put "$f" "/BENCH/$d/$(basename "$f")"; done
done
put "$EXTRA/stage-extra/CBENCH.BAT" /BENCH/CHRISB/CBENCH.BAT   # CHRISB 는 점수를 화면에만 쓰고 바로 끝난다 — PAUSE 로 붙잡아 찍는다
mt mmd -i "$MASTER@@$MOFF" ::/BENCH/VIDSPEED 2>/dev/null   # Video Speed 3.10 (Meschede 1996) — 8/16/32 비트 옮기기·쓰기·읽기 MB/s · OS/2 Museum 의 실기 GD5446 표와 같은 도구
put "$EXTRA/vidspeed/VIDSPEED.EXE" /BENCH/VIDSPEED/VIDSPEED.EXE
put "$EXTRA/stage-extra/VSPEED.BAT" /BENCH/VIDSPEED/VSPEED.BAT
mt mmd -i "$MASTER@@$MOFF" ::/BENCH/DOOMS 2>/dev/null   # Doom 1.9 셰어웨어 (dosbench) — 실기 표 (thandor P100 · OS/2 Museum K5-PR133) 가 이것의 demo3
for f in DOOM.EXE DOOM1.WAD DEFAULT.CFG; do put "$EXTRA/dosbench/MARKS/DOOMS/$f" "/BENCH/DOOMS/$f"; done
put "$EXTRA/vidspd40/VIDSPEED.EXE" /BENCH/VIDSPEED/VS4.EXE   # VIDSPEED 4.0 (John Bridges 1992) — thandor.net 의 실기 표 (P100 PCI: «L» = VGA 13h 16 비트 쓰기 B/ms)
for f in "$RESP" BOUT/BEGIN.TXT BOUT/END.TXT; do [ "$f" != - ] && mt mdel -i "$MASTER@@$MOFF" "::/$f" 2>/dev/null; done

# 이 축이 그 ini 를 돌 수 있나 · ini 와 무엇이 다른가 (결과 머리에 찍는다 — docs/oracle/DESIGN-EXPERIMENT-INI.md «축마다 다른 점»)
case "$AXIS" in qkvm|qtcg) INI_AXIS=qemu ;; ours) INI_AXIS="" ;; *) INI_AXIS=$AXIS ;; esac
DIFFERS=""; [ -n "$INI_AXIS" ] && { DIFFERS=$(python3 tools/config.py runs-on "$INI_AXIS" "$INI") || exit 2; }

SCENE=("C:\\BENCH\\BMARK begin $APP > C:\\BOUT\\BEGIN.TXT" "CD $DIR" "$CMD" "C:\\BENCH\\BMARK end $APP > C:\\BOUT\\END.TXT")
OUTDIR=build/bench-app/$AXIS; mkdir -p "$OUTDIR"
SHOT="$OUTDIR/$APP.png"; RSHOT="$OUTDIR/$APP-result.png"; rm -f "$SHOT" "$RSHOT" "$OUTDIR/$APP"-s[0-9][0-9].png
echo "bench-app[$AXIS]: $APP 시작 (앱 ≤${LIMIT}s${STEPS:+, 단계: $STEPS})"
[ -n "$DIFFERS" ] && echo "── ini 와 다른 점:" && sed 's/^/     /' <<<"$DIFFERS"

# ★키 누름은 xdotool 이 아니라 build/xkey (tools/xkey.c) — 새 xkb-data (Ubuntu 26.04) 에선 xdotool 3.2016 이 F 키에
#   Alt 를 끼워 넣는다 (F5 → Alt+F5 · Ctrl+F5 → Ctrl+Alt+F5 = 콘솔 전환 → 사라짐 · 12-12 xev 실측).  창 찾기·초점은 xdotool 그대로.
XKEY=build/xkey
xkey_ensure() {   # 키를 누를 때만 빌드한다 — XTest 헤더 (libxtst-dev) 가 없는 호스트에서도 우리 축 판은 돈다 (12-13 옛 컴퓨터)
    [ -x "$XKEY" ] && [ "$XKEY" -nt tools/xkey.c ] && return 0
    gcc -O2 -o "$XKEY" tools/xkey.c -lX11 -lXtst || { echo "bench-app: xkey 빌드 실패 (libxtst-dev 필요)" >&2; exit 2; }
}
# ★dosbox · 86box 축은 키 누름 · 화면 찍기 (DOSBox Ctrl+F5) 에 xkey 가 꼭 필요 — 축을 띄우기 «전에» 빌드해 본다.
#   (12-13 옛 컴퓨터: 판 도중 빌드 실패로 exit → DOSBox 가 격리 코어 3 에 묶인 채 남아 뒤 판 전부를 흔들었다)
case "$AXIS" in dosbox|86box) xkey_ensure ;; esac

# ── 축별 기동 ────────────────────────────────────────────────────────────────
case "$AXIS" in
ours)
    tools/scene-set.sh "${SCENE[@]}" >/dev/null || exit 2
    tools/prun.sh --clean >/dev/null 2>&1
    # ★화면 내보내기 1 초 주기 (BENCH_PRESENT_PERIOD) — 헤드리스 dummy 드라이버는 창 크기 조정·AA 를 CPU 로 60 Hz 해서
    #   공유 L3 를 다툰다 (12-09 XP 7-Zip 실측 −13 %).  실사용은 GL · QEMU 축은 -display none.  게스트가 보는 귀선·프레임과 무관.
    PRESENT_PERIOD=${BENCH_PRESENT_PERIOD:-1000000} tools/prun.sh start "$INI" "$@" >/dev/null 2>&1 || { echo "bench-app: prun start 실패"; exit 2; }
    ;;
86box)
    tools/scene-set.sh "${SCENE[@]}" >/dev/null || exit 2
    N86=bench86; SS86=build/86session/$N86/vm/screenshots
    tools/86run.sh stop --name $N86 >/dev/null 2>&1
    rm -f "$SS86"/*.png 2>/dev/null
    OSA86_CPU_SPEED=$(( ${BENCH86_MHZ:-300} * 1000000 )) \
        tools/86run.sh --config "$INI" --headless --name $N86 > "$OUTDIR/$APP.86run.log" 2>&1 \
        || { echo "bench-app: 86run 실패 — $OUTDIR/$APP.86run.log"; exit 2; }
    IMG86=build/86box-$(basename "${MASTER%.img}").img
    ;;
dosbox)
    DB=build/dosbox-c; DBX=build/dosbox-x; rm -rf "$DB" "$DBX"; mkdir -p "$DB/GAMES" "$DBX/capture"
    mt mcopy -s -n -i "$MASTER@@$MOFF" ::/BENCH ::/BOUT "$DB/" || exit 2
    [[ "$DIR" == \\GAMES\\* ]] && { mt mcopy -s -n -i "$MASTER@@$MOFF" "::/${DIR//\\//}" "$DB/GAMES/" || exit 2; }
    DBMACH=$(python3 tools/config.py dosbox-machine dosbox "$INI") || exit 2
    {   printf '[sdl]\nfullscreen = false\noutput = texture\n'
        # ★공정 비교 — 우리 축(ini RAM · BENCH 메뉴 = HIMEM 만 · 마우스 없음 · SB16 IRQ 5)과 같게
        printf '[dosbox]\n%s\n' "$DBMACH"
        printf '[cpu]\ncore = dynamic\ncputype = pentium_mmx\ncpu_cycles = max\ncpu_cycles_protected = max\n'
        printf '[dos]\nxms = true\nems = false\numb = false\n[mouse]\nbuiltin_dos_mouse_driver = false\n'
        printf '[sblaster]\nsbtype = sb16\nirq = 5\n[capture]\ncapture_dir = %s\n' "$ROOT/$DBX/capture"
        printf '[autoexec]\nmount c %s\nc:\n' "$ROOT/$DB"
        printf '%s\n' "${SCENE[@]}"; printf 'exit\n'; } > "$DBX/bench.conf"
    DBDISP=:$(( 200 + RANDOM % 50 ))     # 86run 의 Xvfb 풀(:99~160)과 겹치지 않게
    Xvfb "$DBDISP" -screen 0 1024x768x24 -nolisten tcp >/dev/null 2>&1 & XVFB=$!
    sleep 1
    # 소리 = 호스트 스피커 (12-11 · 우리 축과 같게) · BENCH_DBX_AUDIO=dummy = 예전 (소리 없음)
    DISPLAY=$DBDISP SDL_AUDIODRIVER=${BENCH_DBX_AUDIO:-pulseaudio} "$DOSBOX" --noprimaryconf --conf "$ROOT/$DBX/bench.conf" \
        > "$DBX/dosbox.log" 2>&1 & DBPID=$!
    # 메인 스레드 = 에뮬레이션 루프 · ★PIN_WATCH: 나중에 생기는 렌더·오디오 스레드가 메인의 격리 코어를 물려받지 않게 끝까지 감시 (12-14 · pin-emu.sh)
    sleep 1; PIN_WATCH=1 tools/pin-emu.sh "$DBPID" "$DBPID" > "$OUTDIR/$APP.pin.log" 2>&1 &
    ;;
qkvm|qtcg)
    tools/scene-set.sh "${SCENE[@]}" >/dev/null || exit 2
    QD=build/qemu-axis; mkdir -p "$QD"; rm -f "$QD"/c.img "$QD"/e9.log "$QD"/e9.sock "$QD"/qmp.sock
    cp --sparse=always "$MASTER" "$QD/c.img" || exit 2
    QMACH=$(python3 tools/config.py qemu-machine "$INI" "${BENCH_QAUDIO:-pa}") || exit 2; mapfile -t QMACH <<<"$QMACH"
    QCPU=$(python3 tools/config.py --axis qemu machine "$INI" cpu_model) || exit 2
    QACC="-accel tcg,thread=single"; [ "$AXIS" = qkvm ] && QACC="-accel kvm"
    echo "── QEMU: $("$QEMU_BIN" --version | head -1) · $QACC · -cpu $QCPU · ${QMACH[*]}"
    # shellcheck disable=SC2086
    "$QEMU_BIN" "${QEMU_FW[@]}" $QACC -machine pc,pcspk-audiodev=snd -cpu "$QCPU" -smp 1 \
        -drive file="$QD/c.img",format=raw,if=none,id=c,cache=writeback "${QMACH[@]}" \
        -chardev socket,id=e9,path="$QD/e9.sock",server=on,wait=off -device isa-debugcon,chardev=e9,iobase=0xe9 -rtc base=localtime \
        -display none -qmp unix:"$QD/qmp.sock",server=on,wait=off -name "bench-$AXIS" \
        > "$OUTDIR/$APP.qemu.log" 2>&1 & QPID=$!
    for _ in $(seq 1 40); do [ -S "$QD/qmp.sock" ] && break; sleep 0.1; done
    # 0xE9 줄 → e9.log · BMARK 줄 끝 호스트 시각 (우리 축 [bmark-t] 와 같은 방식 · 12-09)
    python3 tools/e9-stamp.py "$QD/e9.sock" "$QD/e9.log" 2>>"$OUTDIR/$APP.qemu.log" & E9PID=$!
    tools/pin-emu.sh "$QPID" $(tools/qmpc.py "$QD/qmp.sock" vcpu-tids) > "$OUTDIR/$APP.pin.log" 2>&1
    ;;
esac
AXIS_UP=1

# ── 축별 조작 ────────────────────────────────────────────────────────────────
shoot() {
    case "$AXIS" in
    ours)   tools/prun.sh shot "$1" >/dev/null 2>&1 ;;
    86box)  tools/86run.sh shot --name $N86 >/dev/null 2>&1 || return 1; sleep 2
            local l; l=$(ls -t "$SS86"/*.png 2>/dev/null | head -1); [ -n "$l" ] && cp "$l" "$1" ;;
    dosbox) local w; w=$(DISPLAY=$DBDISP xdotool search --class dosbox 2>/dev/null | head -1)
            [ -n "$w" ] || return 1
            DISPLAY=$DBDISP xdotool windowfocus "$w" 2>/dev/null; xkey_combo "$DBDISP" ctrl+F5; sleep 1
            local l; l=$(ls -t "$DBX"/capture/*.png 2>/dev/null | head -1); [ -n "$l" ] && cp "$l" "$1" ;;
    qkvm|qtcg) tools/qmpc.py "$QD/qmp.sock" shot "$1" >/dev/null 2>&1 ;;
    esac
}
# ★86box·dosbox 는 키를 0.3 s «누르고 있다가» 뗀다 — xdotool 기본 탭(12 ms)은 86Box 의
#   3DBench 가 못 받았다(키보드 포트를 직접 폴링하는 앱, 2026-09-25 실측).  prun key 는
#   VMM 이 이미 누름/뗌 사이를 둔다.
xkey_combo() {   # xkey_combo <DISPLAY> <ctrl+F5 꼴> — 수식키 이름을 keysym 으로
    local d=$1 c=$2 a=() p
    IFS=+ read -ra ps <<< "$c"
    for p in "${ps[@]}"; do case $p in ctrl) a+=(Control_L);; alt) a+=(Alt_L);; shift) a+=(Shift_L);; super) a+=(Super_L);; *) a+=("$p");; esac; done
    xkey_ensure; "$XKEY" "$d" 300 "${a[@]}"
}
hold() {   # hold <DISPLAY> <창 검색 인자...> -- <keysym 또는 ctrl+F5 꼴>
    local d=$1; shift; local k=${*: -1}; set -- "${@:1:$(($# - 2))}"
    local w; w=$(DISPLAY=$d xdotool search "$@" 2>/dev/null | head -1); [ -n "$w" ] || return 1
    DISPLAY=$d xdotool windowfocus "$w" 2>/dev/null
    xkey_combo "$d" "$k"
}
press() {
    local k=$1
    case $k in esc) k=Escape;; enter) k=Return;; esac
    case "$AXIS" in
    ours)   tools/prun.sh key "$1" >/dev/null 2>&1 ;;
    86box)  hold "$(cat build/86session/$N86/display)" --name 86Box -- "$k" ;;
    dosbox) hold "$DBDISP" --class dosbox -- "$k" ;;
    qkvm|qtcg) case $1 in esc) k=esc;; enter) k=ret;; *) k=$1;; esac
               tools/qmpc.py "$QD/qmp.sock" key "$k" >/dev/null 2>&1 ;;
    esac
}
readfile() {   # readfile <C: 기준 경로> — 게스트 디스크(또는 DOSBox 디렉터리)에서
    case "$AXIS" in
    ours)   local i; i=$(RUN_ROOT=${RUN_ROOT:-build/run-headless} make --no-print-directory print-c-img CONFIG="$INI")   # prun's run
            mt mtype -i "$i@@$(c_off "$i")" "::/$1" 2>/dev/null ;;
    86box)  mt mtype -i "$IMG86@@$(mbr_off "$IMG86")" "::/$1" 2>/dev/null ;;
    dosbox) local f; f=$(find "$DB" -ipath "$DB/$1" 2>/dev/null | head -1); [ -n "$f" ] && cat "$f" ;;
    qkvm|qtcg) mt mtype -i "$QD/c.img@@$(c_off "$QD/c.img")" "::/$1" 2>/dev/null ;;
    esac
}
alive() {
    case "$AXIS" in
    ours)   tools/prun.sh status 2>/dev/null | grep -q ALIVE ;;
    86box)  local p; p=$(cat build/86session/$N86/86box.pid 2>/dev/null); [ -n "$p" ] && kill -0 "$p" 2>/dev/null ;;
    dosbox) kill -0 "$DBPID" 2>/dev/null ;;
    qkvm|qtcg) kill -0 "$QPID" 2>/dev/null ;;
    esac
}
stop_axis() {
    case "$AXIS" in
    ours)   tools/prun.sh stop >/dev/null 2>&1 ;;
    86box)  tools/86run.sh stop --name $N86 >/dev/null 2>&1 ;;
    dosbox) kill "$DBPID" 2>/dev/null; sleep 0.5; kill -9 "$DBPID" 2>/dev/null; kill "$XVFB" 2>/dev/null ;;
    qkvm|qtcg) tools/qmpc.py "$QD/qmp.sock" quit >/dev/null 2>&1; sleep 0.5; kill -9 "$QPID" 2>/dev/null; kill "$E9PID" 2>/dev/null ;;
    esac
}
tick_of() { sed -n 's/.*\[BMARK\] \(begin\|end\) .* tick=\([0-9A-Fa-f]\{8\}\).*/\2/p' | head -1; }

# ── 진행 감시 ────────────────────────────────────────────────────────────────
now() { date +%s.%N; }
el() { echo "$(now) - $1" | bc; }
gt() { [ "$(echo "$1 > $2" | bc)" = 1 ]; }
LOG=/tmp/osa-run/default/log
T0=$(now); VERDICT=""; WB=""; WE=""; GB=""; GE=""
# 시작/끝 — ours: E9 줄(도착 벽시계를 여기서 잡는다) · 86box: END.TXT · dosbox: 프로세스 종료
started() {
    case "$AXIS" in
    ours)   local l; l=$(/bin/grep -a "\[BMARK\] begin $APP " "$LOG" 2>/dev/null | head -1)
            [ -n "$l" ] || return 1
            [ -z "$WB" ] && { WB=$(now); GB=$(tick_of <<<"$l"); }; return 0 ;;
    qkvm|qtcg) local l; l=$(/bin/grep -a "\[BMARK\] begin $APP " "$QD/e9.log" 2>/dev/null | head -1)
            [ -n "$l" ] || return 1
            [ -z "$WB" ] && { WB=$(now); GB=$(tick_of <<<"$l"); }; return 0 ;;
    *)      [ -z "$WB" ] && WB=$(now); return 0 ;;     # 다른 축은 앱 시작 시각을 모른다
    esac
}
finished() {
    case "$AXIS" in
    ours)   local l; l=$(/bin/grep -a "\[BMARK\] end $APP " "$LOG" 2>/dev/null | head -1)
            [ -n "$l" ] || return 1
            WE=$(now); GE=$(tick_of <<<"$l"); return 0 ;;
    86box)  readfile BOUT/END.TXT | grep -q "BMARK\] end $APP" ;;
    dosbox) ! kill -0 "$DBPID" 2>/dev/null ;;
    qkvm|qtcg) local l; l=$(/bin/grep -a "\[BMARK\] end $APP " "$QD/e9.log" 2>/dev/null | head -1)
            [ -n "$l" ] || return 1
            WE=$(now); GE=$(tick_of <<<"$l"); return 0 ;;
    esac
}
waitfor() {   # waitfor <초> — 그동안 끝나면 1 을 돌려 단계를 멈춘다
    local t; t=$(echo "$(now) + $1" | bc)
    while gt "$t" "$(now)"; do finished && return 1; sleep 0.5; done; return 0
}
SLOW=1; [ "$AXIS" = 86box ] && SLOW=${BENCH86_SLOW:-3}
# 앱 제한 시간 배수 — ★모든 축에 같게 (대조 공정성 · 12-09): 하드웨어 가상화 축 (우리 HV · QEMU-KVM) 은 VGA 평면 쓰기마다 exit 라
#   Doom2 demo3 이 300 s 를 넘긴다.  처음엔 QEMU 축에만 6 배를 줘서 우리 HV 만 300 s 에 HANG 이 났다.  86box 는 SLOW 로 따로.
QLIM=${BENCH_Q_LIMIT:-6}; [ "$AXIS" = 86box ] && QLIM=1
while ! started; do
    gt "$(el "$T0")" "$BOOT_SECS" && { VERDICT="NOBOOT"; break; }
    alive || { VERDICT="DIED (부팅 중)"; break; }
    sleep 0.5
done
if [ -z "$VERDICT" ]; then
    # 86box·dosbox 는 앱이 언제 시작했는지 모른다 — 단계 앞에 부팅 여유를 둔다
    [ "$AXIS" = 86box ] && waitfor $(( 40 * SLOW ))
    [ "$AXIS" = dosbox ] && waitfor 3
    CUR=""
    IFS=';' read -ra STEPV <<<"$STEPS"
    for s in "${STEPV[@]}"; do
        s=$(echo "$s" | xargs); [ -n "$s" ] || continue; CUR=$s; echo "  · $s"
        case "$s" in
            sleep\ *) waitfor "$(echo "${s#sleep } * $SLOW" | bc)" || break ;;
            shot)     shoot "$RSHOT" ;;
            series\ *) # series <장수> <간격 초> — 한 판 안의 시간열 (연속 점수 앱: 판 끝 한 장이 아니라 반복들의 중앙값 · tools/tb-series.py)
                      read -r _ SN SI <<<"$s"
                      for k in $(seq 1 "$SN"); do shoot "$OUTDIR/$APP-s$(printf %02d "$k").png"; waitfor "$SI" || break; done ;;
            key\ *)   press "${s#key }"; waitfor 1 || break ;;
        esac
    done
    LIM=$(( LIMIT * SLOW * QLIM ))
    while ! finished; do
        gt "$(el "$WB")" "$LIM" && { VERDICT="HANG ${LIM}s${CUR:+ (마지막 단계 '$CUR')}"; break; }
        # ★죽음 판정 전에 «끝» 을 한 번 더 — DOSBox 는 finished = 프로세스 없음 · alive = 있음 이라, 두 검사 사이에 정상 종료하면
        #   DIED 로 잘못 찍혔다 (12-14 dos-cirrus pcpb #3: 결과 289.1 fps 가 다 써진 판이 DIED).  다른 축도 끝 줄 직후 꺼지는 경우가 같다.
        alive || { finished && break; VERDICT="DIED"; break; }
        sleep 0.5
    done
    [ -z "$VERDICT" ] && VERDICT=OK
fi
[ "$AXIS" = 86box ] && [ "$VERDICT" = OK ] && sleep 8      # SMARTDRV write-behind 가 결과를 흘려 쓰게
shoot "$SHOT"
# QEMU 축이 멈추면 그 순간 CPU 상태와 0xE9 로그를 남긴다 (어디서 멈췄나 · 12-13 Trio64 qkvm 간헐 HANG)
if [[ "$VERDICT" == HANG* ]] && [[ "$AXIS" == qkvm || "$AXIS" == qtcg ]]; then
    for k in 1 2 3; do tools/qmpc.py "$QD/qmp.sock" human-monitor-command '{"command-line":"info registers"}' 2>&1 | python3 -c 'import json,sys; r=json.load(sys.stdin); print(r if isinstance(r,str) else r.get("return",r))' >> "$OUTDIR/$APP.hang-regs.txt" 2>&1; echo ---- >> "$OUTDIR/$APP.hang-regs.txt"; sleep 0.3; done
    for hc in 'x/12i $eip-12' 'info pic' 'info irq' 'info lapic'; do echo "## $hc" >> "$OUTDIR/$APP.hang-regs.txt"
        tools/qmpc.py "$QD/qmp.sock" human-monitor-command "{\"command-line\":\"$hc\"}" 2>&1 | python3 -c 'import json,sys; r=json.load(sys.stdin); print(r if isinstance(r,str) else r.get("return",r))' >> "$OUTDIR/$APP.hang-regs.txt" 2>&1; done
    cp "$QD/e9.log" "$OUTDIR/$APP.hang-e9.log" 2>/dev/null
fi
stop_axis; AXIS_UP=0
sleep 1

# ── 시간: ours 는 벽시계·게스트 둘 다, 86box 는 BEGIN/END.TXT 의 게스트 틱 ──────────
tsc_of() { sed -n 's/.*\[BMARK\] \(begin\|end\) .* tsc=\([0-9A-Fa-f]\{16\}\).*/\2/p' | head -1; }
TB=""; TE=""; TKHZ=""
if [ "$AXIS" = 86box ] && [ "$VERDICT" = OK ]; then
    BL=$(readfile BOUT/BEGIN.TXT | tr -d '\r'); EL=$(readfile BOUT/END.TXT | tr -d '\r')
    GB=$(tick_of <<<"$BL"); GE=$(tick_of <<<"$EL"); TB=$(tsc_of <<<"$BL"); TE=$(tsc_of <<<"$EL")
    TKHZ=$(( ${BENCH86_MHZ:-300} * 1000 ))          # 86Box 의 TSC = 에뮬 CPU 클럭 (TSCRATE 실측 299984 kHz · 11-30)
fi
# ★QEMU 축 게스트 시간도 게스트 TSC (12-09) — KVM · TCG 둘 다 게스트 TSC = 호스트 TSC 속도 (TSC 배율 안 씀 · TCG 는
#   cpu_get_host_ticks).  예전엔 BIOS 틱이라 INT 8 을 가로채는 앱 (TopBench) 에서 비율이 0.92 로 틀어졌다.
if { [ "$AXIS" = qkvm ] || [ "$AXIS" = qtcg ]; } && [ "$VERDICT" = OK ]; then
    TB=$(/bin/grep -a -m1 "\[BMARK\] begin $APP " "$QD/e9.log" | tsc_of); TE=$(/bin/grep -a -m1 "\[BMARK\] end $APP " "$QD/e9.log" | tsc_of)
    TKHZ=$(journalctl -k -b 2>/dev/null | sed -n 's/.*Refined TSC clocksource calibration: \([0-9]*\)\.\([0-9]*\) MHz.*/\1\2/p' | head -1)
    hb=$(/bin/grep -a -A1 "\[BMARK\] begin $APP " "$QD/e9.log" | sed -n 's/^\[bmark-t\] host \([0-9]*\) us.*/\1/p' | head -1)
    he=$(/bin/grep -a -A1 "\[BMARK\] end $APP " "$QD/e9.log" | sed -n 's/^\[bmark-t\] host \([0-9]*\) us.*/\1/p' | head -1)
    if [ -n "$hb" ] && [ -n "$he" ]; then WB=$(echo "scale=6; $hb / 1000000" | bc); WE=$(echo "scale=6; $he / 1000000" | bc); fi
fi
if [ "$AXIS" = ours ] && [ "$VERDICT" = OK ]; then
    TB=$(/bin/grep -a -m1 "\[BMARK\] begin $APP " "$LOG" | tsc_of); TE=$(/bin/grep -a -m1 "\[BMARK\] end $APP " "$LOG" | tsc_of)
    TKHZ=$(/bin/grep -a -m1 '^\[gtsc\] guest TSC' "$LOG" | sed -n 's/.*guest TSC \([0-9]*\) kHz.*/\1/p')
fi
TIME=""
# ★(2026-11-30) ours 축의 벽시계 = VMM 이 BMARK 줄 끝에서 찍은 호스트 시각 ([bmark-t] · guest_debug_port.c §bmark-t).
#   위의 «도착 벽시계» 는 로그를 0.5 s 마다 훑어 잡아 짧은 판 (Dhrystone 0.4–0.8 s · Heretic 2–3 s) 에서 수백 ms 어긋났다 —
#   ratio 0.67–1.6 의 «시계 불일치» 가 그것이었다 (VMM 안에서는 벽시계 · 게스트 TSC · IRQ0 수가 맞았다).  없으면 (옛 빌드) 도착 시각.
if [ "$AXIS" = ours ] && [ "$VERDICT" = OK ]; then
    hb=$(/bin/grep -a -A1 "\[BMARK\] begin $APP " "$LOG" | sed -n 's/^\[bmark-t\] host \([0-9]*\) us.*/\1/p' | head -1)
    he=$(/bin/grep -a -A1 "\[BMARK\] end $APP " "$LOG" | sed -n 's/^\[bmark-t\] host \([0-9]*\) us.*/\1/p' | head -1)
    if [ -n "$hb" ] && [ -n "$he" ]; then WB=$(echo "scale=6; $hb / 1000000" | bc); WE=$(echo "scale=6; $he / 1000000" | bc); fi
fi
# ★(2026-11-30 사용자) 게스트 시간 = 게스트 TSC (BMARK 의 tsc= ÷ 그 축의 TSC 속도).  BIOS 틱 (0040:006C) 은 INT 8 을 가로채는 앱이
#   제 체인 빈도로 올린다 — Heretic 은 86Box 에서도 TSC 대비 0.92 · 우리 HV 1.23 (게임의 DMX 타이머 · 기계 시계는 맞음).  틱 값은 참고로
#   tick= 에 남긴다.  TSC 가 없으면 (486 축 · 옛 BMARK) 예전처럼 틱.
if [ "$VERDICT" = OK ]; then
    [ -n "$WE" ] && TIME="wall=$(printf %.2f "$(echo "$WE - $WB" | bc)")s"
    TK=""
    if [ -n "$GB" ] && [ -n "$GE" ] && [[ "$FLAGS" != *notick* ]]; then TK=$(python3 -c "print(f'{((0x$GE-0x$GB)%0x1800B0)*65536/1193182:.2f}')"); fi
    if [ -n "$TB" ] && [ -n "$TE" ] && [ -n "$TKHZ" ] && [ "$TKHZ" -gt 0 ]; then
        G=$(python3 -c "print(f'{(0x$TE-0x$TB)/($TKHZ*1000.0):.2f}')")
        TIME="$TIME guest=${G}s(tsc)${TK:+ tick=${TK}s}"
        [ -n "$WE" ] && TIME="$TIME ratio=$(python3 -c "print(f'{($WE-$WB)/$G:.3f}' if $G else 'n/a')")"
    elif [[ "$FLAGS" == *notick* ]]; then TIME="$TIME guest=n/a(notick)"
    elif [ -n "$GB" ] && [ -n "$GE" ]; then
        G=$(python3 -c "print(f'{((0x$GE-0x$GB)%0x1800B0)*65536/1193182:.2f}')")
        TIME="$TIME guest=${G}s"
        [ -n "$WE" ] && TIME="$TIME ratio=$(python3 -c "print(f'{($WE-$WB)/$G:.3f}' if $G else 'n/a')")"
    fi
fi
OUT=""; [ "$RES" != - ] && OUT=$(readfile "$RESP" | tr -d '\r')
# ★모델 확인 — `[exec-mode] guest runs on: <CPU 모델> (<출처>)` 는 모델이 정해진 «뒤» 에 찍힌다 (CPU= 노브 포함).
if [ "$AXIS" = ours ]; then
    echo "── $(/bin/grep -a -m1 'exec-mode' "$LOG" 2>/dev/null)"
    echo "── VMM: ${OSA_VMM:-build/kvm-vmm (이 판에서 빌드)}"
fi
# ★[jit-gap] — JIT 이 번역 못 한 명령을 만날 때마다 찍힌다(명령 하나 = HV 폴백 = VM exit 하나).
#   벤치 수치가 번역 누락의 비용을 재고 있지 않은지 판마다 센다: 사건 줄 + 반복을 접은 «x N more».
#   로그는 --clean 이 지우므로 사본을 남긴다(<축>/<앱>.vmm.log).
if [ "$AXIS" = ours ]; then
    GAPS=$(/bin/grep -a -E '^\[jit-gap\] [^ ]|^\[jit-gap\]   \.\.\. x[0-9]+ more' "$LOG" 2>/dev/null |
           awk '/ more / { n += substr($3, 2) + 0; next } { n++ } END { print n + 0 }')
    TIME="${TIME:+$TIME }jit-gap=$GAPS"
    cp "$LOG" "$OUTDIR/$APP.vmm.log" 2>/dev/null
fi
[ "$AXIS" = ours ] && tools/prun.sh --clean >/dev/null 2>&1

echo "── 판정: $VERDICT${TIME:+ $TIME}"
echo "── 화면: $SHOT$( [ -f "$RSHOT" ] && echo "  · 결과 화면: $RSHOT")"
if [ "$RES" != - ]; then
    echo "── 결과 C:\\$RES:"
    if [ -n "$OUT" ]; then echo "$OUT" | sed 's/^/   /'; else echo "   (없음)"; fi
fi
[ "$VERDICT" = OK ]
