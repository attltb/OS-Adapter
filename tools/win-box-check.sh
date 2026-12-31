#!/bin/bash
# tools/win-box-check.sh — 박스 러너 점검의 윈도우판 (Git Bash · tools/box-check.sh 의 짝 · 정본 docs/cpu/BOX-RUNNER-CHECK.md).
#
#   길 = tools/wbox.sh (Manager → Start · 사용자 길).  장면은 box-check.sh 와 같다 (DOS SCENE.BAT · tools/winbench/osab/scen/w98.txt).
#   결과 폴더의 꼴도 같다 (<L>-<시나리오>-<엔진>/ · *.TXT · OUT.TXT · DONE) → `sum` 은 box-check-sum.py 그대로.
#
#   win-box-check.sh run <결과폴더> <idle|busy> <시나리오:엔진> …   하나씩 차례로 · DONE 이 있는 판은 건너뜀
#   win-box-check.sh sum <결과폴더> [<폴더2> …]                    표 (box-check-sum.py)
#
#   시나리오 = cir · tri (DOS: PCPBench · Heretic · Quake demo1 · demo2 · Doom · Doom2 — HV 는 Doom 둘을 뺀다) ·
#              w98 (Cirrus) · w98v (std + vmdisp9x) · xp (i845) — 창 · 파일 · 7-Zip · Quake 2 (scen/w98.txt · scen/xp.txt)
#     cir · tri 는 그 머신의 박스 디스크 (build/win/box/disks/<이름>-C.IMG · 통째 사본 — 없으면 만든다) 를 그대로 쓴다 (wbox --keep · 장면만 바꿈) ·
#     윈도우 시나리오는 판마다 마스터의 새 사본 (wbox 가 ini 에서 다시 만든다 · 시나리오 디스크 = build/<…bench>/scen-run.img 를 다시 씀).
#     마스터는 데이터 디스크에 있다 — build/ 의 자리에 없으면 하드 링크로 붙인다 (WBC_MASTERS).  w95 는 아직 (그 마스터를 못 찾음).
#   엔진 = jit · hv · hybrid (CPU= 노브) · qwhpx = 대조군 QEMU (윈도우판 · -accel whpx · 12-21) — 같은 디스크 · 같은 장면을 QEMU 로
#     (리눅스 osab-run.sh qkvm · bench-app.sh qkvm 의 짝: i440fx · DOS = QEMU 동봉 SeaBIOS · Win98 = 우리 SeaBIOS (PnP BIOS) ·
#     카드 = Cirrus 는 cirrus · 그 밖 std (QEMU 에 Trio64 없음) · XP = virtio-blk 둘 + AC97 · 소리 = 호스트 스피커 (sdl — dsound 는 녹음 장치가 없는 호스트에서 QEMU 가 안 뜬다 · 12-21 새 PC)).
#     QEMU 의 WHPX 는 qemu-system-x86_64 에만 있다 (i386 은 tcg 만).  WBC_QEMU = exe 경로 (기본 C:\Program Files\qemu).
#     XP 는 이 호스트 CPU 를 미리 깐 마스터 (build/xpbench/xp-master-qwhpx.img · 리눅스 mk-qmaster.sh 와 같은 까닭) — `qprep` 이 만든다.
#   busy = 논리 CPU 마다 PowerShell 바쁜 루프 하나 · 그 CPU 에 고정 (box-check.sh 의 BOXCHK_PINLOAD=1) — 판이 시작한 뒤 켜고 끝나면 끈다.
#   WBC_ENV="\$env:NAME='값'; …" = VMM 환경에 더한다 (노브 대조 · 진단 — 폴더를 따로 쓴다) · WBC_APPS="pcpb quake …" = DOS 앱만 (짧은 진단 판) ·
#   WBC_SCN=<scen/ 아래 이름> = 윈도우 시나리오를 바꾼다 (진단 · 예 probe/w98-zip-loop) ·
#   WBC_LIMIT=<s> = 판 제한 (기본 DOS 900 · w98v 2400 — Cirrus HV 는 13h 창이 느려 1500 이 필요).
#   ★PRESENT_PERIOD 는 주지 않는다 — 화면 주기는 사용자 조건 그대로 (12-18: 1 초 주기로 잰 판을 버렸다).
#   기록: `python tools/bench-share.py add …` (DOS) · record (w98v: <폴더>/<축>/r1/{OUT.TXT,7ZB.TXT,clock.txt} 꼴로 옮겨) — docs/bench/README.md.
set -u
R=$(cd "$(dirname "$0")/.." && pwd); cd "$R" || exit 2
PY=$(tools/osa-tool.sh python) || exit 1
H=tools/winbench/osab/win; F="$PY -I $(cygpath -m $R/$H/fatw.py)"
BUSY="powershell -NoProfile -ExecutionPolicy Bypass -File $(cygpath -w $R/$H/busy.ps1)"
MEM="powershell -NoProfile -ExecutionPolicy Bypass -File $(cygpath -w $R/$H/mem.ps1)"   # 판마다 <결과>/mem.log (15 초마다 · 마스터 복사부터 끝까지)
BPID=$(cygpath -w "$R/build/win/wbox/busy.pids")
trap '$BUSY off "$BPID" >/dev/null 2>&1' EXIT
want() { [ -z "${WBC_APPS:-}" ] || [[ " $WBC_APPS " == *" $1 "* ]]; }
eng() { case $1 in jit) echo JIT_ONLY ;; hv) echo HV_ONLY ;; hybrid) echo HYBRID ;; qwhpx) echo QEMU ;; *) return 1 ;; esac; }

dos_scene() {   # dos_scene <엔진> <표> — box-check.sh 와 같은 앱 · 같은 순서 · 끝 표식은 이 판의 표
    local e=$1 tag=$2 B='C:\BOUT' s='@ECHO OFF\nDEL C:\BOUT\*.TXT\nDEL C:\BENCH\QUAKE\ID1\QCONSOLE.LOG\n'
    want pcpb && s+="CD \\BENCH\\PCPBENCH\nPCPBENCH /VGAMODE /ONCE > $B\\PCPB.TXT\n"
    want heretic && s+="CD \\GAMES\\HERETIC\nHERETIC -timedemo demo1 >> $B\\HERETIC.TXT\n"
    want quake && s+="CD \\BENCH\\QUAKE\nQUAKE -nocdaudio -condebug +timedemo demo1 +exec bquit.cfg\nTYPE ID1\\QCONSOLE.LOG >> $B\\QUAKE.TXT\nDEL ID1\\QCONSOLE.LOG\n"
    want quaked2 && s+="CD \\BENCH\\QUAKE\nQUAKE -nocdaudio -condebug +timedemo demo2 +exec bquitl.cfg\nTYPE ID1\\QCONSOLE.LOG >> $B\\QUAKED2.TXT\nDEL ID1\\QCONSOLE.LOG\n"
    if ! { { [ "$e" = hv ] || [ "$e" = qwhpx ]; } && [ -z "${WBC_APPS:-}" ]; }; then   # qwhpx = 하드웨어 축 (평면 VGA 쓰기마다 exit) — hv 와 같게
        want doom1 && s+="CD \\BENCH\\DOOMS\nDOOM -timedemo demo3 > $B\\DOOM1.TXT\n"
        want doom2 && s+="CD \\GAMES\\DOOM2\nDOOM2 -timedemo demo3 > $B\\DOOM2.TXT\n"
    fi
    printf '%s' "${s}ECHO $tag > $B\\END.TXT\n"
}

dos_disk() {   # dos_disk <ini> <머신> — 그 머신의 C: 가 통째 사본이게 (장면을 파일에 바로 쓴다).  없거나 `wbox <ini>` 가 만든 자리 표시
    local img="$R/build/win/box/disks/$2-C.IMG"      #   (§wbox-cow: 원본 + 덧씌우기 · .cowbase 가 옆에) 면 사본으로 다시 만든다
    [ -f "$img" ] && [ ! -f "$img.cowbase" ] && return 0
    wstop; WBOX_COW=0 tools/wbox.sh make "$2" "$1" > build/win/wbox/make.txt 2>&1
    [ -f "$img" ] && [ ! -f "$img.cowbase" ] || { echo "[win-box-check] ★$2 머신을 못 만듦 — build/win/wbox/make.txt"; return 1; }
}

run_dos() {   # run_dos <o> <L> <cir|tri> <엔진>
    local o=$1 L=$2 e=$4 ini name img tag t0 r=0 f
    case $3 in cir) ini=experiments/ini/msdoskr/cirrus/bench.ini ;; tri) ini=experiments/ini/msdoskr/trio64/bench.ini ;; esac
    name=$(echo "${ini#experiments/ini/}" | sed 's/\.ini$//; s#/#-#g'); img=$(cygpath -m "$R/build/win/box/disks/$name-C.IMG")
    dos_disk "$ini" "$name" || return 1
    tag=R$RANDOM$RANDOM
    $F "$img" put SCENE.BAT "$(dos_scene "$e" $tag)" >/dev/null || { echo "[win-box-check] ★SCENE.BAT 을 못 씀"; return 1; }
    $F "$img" get CONFIG.SYS | sed 's/\r$//; s/^menudefault=[^,]*,/menudefault=BENCH,/; s/$/\r/' > "$o/cfg.txt"
    $F "$img" putfile CONFIG.SYS "$(cygpath -m "$o/cfg.txt")" >/dev/null || return 1
    $F "$img" get SCENE.BAT > "$o/scene.txt"
    t0=$(date +%s); WBOX_COW=0 tools/wbox.sh --keep "$ini" > "$o/start.txt" 2>&1   # 디스크 파일을 직접 고친다 — 사본이어야 (§wbox-cow)
    [ "$L" = busy ] && $BUSY on "$BPID" > "$o/busy.txt"
    while :; do sleep 3
        $F "$img" get BOUT/END.TXT 2>/dev/null | grep -q $tag && break
        [ $(( $(date +%s) - t0 )) -gt "${WBC_LIMIT:-900}" ] && { r=1; tools/wbox.sh shot "$o/end.png" >/dev/null 2>&1; break; }
    done
    [ "$L" = busy ] && $BUSY off "$BPID" >/dev/null
    wstop; cp build/win/wbox/log "$o/vmm.log"; cp build/win/wbox/err "$o/vmm.err" 2>/dev/null
    for f in PCPB HERETIC QUAKE QUAKED2 DOOM1 DOOM2 END; do $F "$img" get BOUT/$f.TXT > "$o/$f.TXT" 2>/dev/null || rm -f "$o/$f.TXT"; done
    return $r
}

win_spec() {   # win_spec <w98|w98v|xp> → INI · M (마스터 · build/ 의 자리) · SCN · MN (머신 이름)
    case $1 in
    w98)  INI=experiments/ini/win98/xb-w98.ini;  M=build/w98bench/w98-master.img;  SCN=w98 ;;
    w98v) INI=experiments/ini/win98/xb-w98v.ini; M=build/w98bench/w98v-master.img; SCN=w98 ;;
    xp)   INI=experiments/ini/p4/xb-xp.ini;      M=build/xpbench/xp-master.img;    SCN=xp ;;
    *) return 1 ;; esac
    SCN=${WBC_SCN:-$SCN}   # 진단 판: scen/ 아래 다른 시나리오 (예 probe/w98-zip-loop · 폴더를 따로 쓴다)
    MN=$(echo "${INI#experiments/ini/}" | sed 's/\.ini$//; s#/#-#g')
}
# 마스터 — ini 는 build/ 의 자리를 가리킨다 (리눅스와 같은 이름).  없으면 데이터 디스크의 마스터를 하드 링크로 붙인다 (같은 볼륨 · 복사 없음 ·
#   wbox 는 읽기만 한다 — 머신 디스크는 사본).  WBC_MASTERS = 그 폴더 (기본 E:\OSA-enviroments\masters\bench-20261219 · <이름>.sha16 이 옆에 있다 · 12-19: XP = bochsvid WC · Win98 두 벌 = IDE DMA — 리눅스 마스터와 같은 설정).
ensure_master() {
    local src=${WBC_MASTERS:-/e/OSA-enviroments/masters/bench-20261219}/$(basename "$1")
    [ -f "$1" ] && return 0
    [ -f "$src" ] || { echo "[win-box-check] ★마스터 $1 이 없고 $src 도 없다 (WBC_MASTERS)"; return 1; }
    mkdir -p "$(dirname "$1")"; ln "$src" "$1" || cp --sparse=always "$src" "$1" || return 1
    echo "[win-box-check] $1 ← $src (하드 링크)"
}

# 끄기 — 게스트가 꺼지면 VMM 이 Manager 로 다시 실행된다 (새 프로세스).  그 Manager 는 wbox 의 pid 파일에 없어 `wbox stop` 이 못 끄고,
#   다음 판이 모두 «이미 돈다» 로 건너뛰어졌다 (12-21 새 PC).  판 시작 때 없던 osa-vmm (= 이 판이 띄운 것) 을 PID 로 끈다.
vmm_pids() { tasklist //FO CSV //NH //FI "IMAGENAME eq osa-vmm.exe" 2>/dev/null | tr -d '"\r' | awk -F, '$1=="osa-vmm.exe"{print $2}'; }
ours() { local p; for p in $(vmm_pids); do [[ " ${VMM_PRE:-} " == *" $p "* ]] || echo $p; done; }   # 이 판이 띄운 osa-vmm
wstop() {
    local p i; tools/wbox.sh stop >/dev/null 2>&1
    for i in 1 2 3 4 5; do
        for p in $(ours); do taskkill //F //PID $p >/dev/null 2>&1; done
        sleep 1; [ -z "$(ours)" ] && return 0
    done; return 1
}

run_win() {   # run_win <o> <L> <w98|w98v|xp>
    local o=$1 L=$2 si ci t0 r=0 sd x tmp
    win_spec "$3"; ensure_master "$M" || return 1
    sd=$(dirname "$M")/scen-run.img; tmp=$(mktemp -d)
    # 시나리오 디스크 = scen/<SCN>.txt + scen/<SCN>-extra/* (box-check.sh 와 같음) · ★윈도우: Q2.CMD 는 끝에 qconsole.log 를 그 디스크로
    #   복사하는 줄을 더한 사본 (XP 의 C: 는 NTFS — 여기선 못 읽는다 · 공용 시나리오 파일은 그대로)
    local extra=()
    for x in tools/winbench/osab/scen/$SCN-extra/*; do
        [ -f "$x" ] || continue
        if [ "$(basename "$x")" = Q2.CMD ]; then
            { cat "$x"; printf 'copy /y baseq2\\qconsole.log %%~d0\\OSAB\\QCONSOLE.LOG >nul\r\n'; } > "$tmp/Q2.CMD"; extra+=("$(cygpath -m "$tmp/Q2.CMD")")
        else extra+=("$(cygpath -m "$R/$x")"); fi
    done
    $PY -I "$(cygpath -m $R/$H/osab_disk.py)" mk "$(cygpath -m "$R/$sd")" "$(cygpath -m "$R/tools/winbench/osab/scen/$SCN.txt")" "${extra[@]}" > "$o/scen.txt" || return 1
    rm -rf "$tmp"
    t0=$(date +%s); tools/wbox.sh "$INI" > "$o/start.txt" 2>&1
    [ "$L" = busy ] && $BUSY on "$BPID" > "$o/busy.txt"
    si=$(cygpath -m "$R/build/win/box/disks/$MN-S.IMG"); ci=$(cygpath -m "$R/build/win/box/disks/$MN-C.IMG")
    $PY -I "$(cygpath -m $R/$H/osab_watch.py)" "$si" "$(cygpath -m "$o")" "${WBC_LIMIT:-2400}" > "$o/watch.txt"
    [ "$L" = busy ] && $BUSY off "$BPID" >/dev/null
    # ★게스트가 스스로 꺼질 때까지 (장면 끝 = bgstop · poweroff) — 마지막 마커 뒤 3 s 에 끊었더니 XP 가 쓰기 캐시를 못 내려
    #   QCONSOLE.LOG 가 512 바이트로 잘렸다 (12-19 · idle 세 판 · busy JIT).  osab.c: «호스트는 게스트가 꺼진 뒤 디스크를 읽는다».
    #   박스 러너는 꺼진 뒤 Manager 로 돌아가므로 프로세스가 아니라 로그의 «Soft power off» 를 기다린다 (최대 120 s).
    local pw=0 x; for x in $(seq 120); do grep -aq "\[ACPI\] Soft power off" build/win/wbox/log && { pw=1; break; }; sleep 1; done
    echo "poweroff=$pw wait=${x}s" > "$o/poweroff.txt"
    wstop; cp build/win/wbox/log "$o/vmm.log"; cp build/win/wbox/err "$o/vmm.err" 2>/dev/null
    mkdir -p "$o/osab"; $PY -I "$(cygpath -m $R/$H/osab_disk.py)" get "$si" "$(cygpath -m "$o/osab")" >/dev/null 2>&1
    cp "$o/osab/7ZB.TXT" "$o/osab/PROC.TXT" "$o/osab/CPU.CSV" "$o/" 2>/dev/null
    if [ -f "$o/osab/QCONSOLE.LOG" ]; then cp "$o/osab/QCONSOLE.LOG" "$o/qconsole.log"
    else $F "$ci" get BENCH/Q2/baseq2/qconsole.log > "$o/qconsole.log" 2>/dev/null; fi
    grep -q "marker 00ffff" "$o/OUT.TXT" 2>/dev/null || { r=1; tools/wbox.sh shot "$o/end.png" >/dev/null 2>&1; }
    return $r
}

QEMU=${WBC_QEMU:-/c/Program Files/qemu/qemu-system-x86_64.exe}
qdev() {   # qdev <ini> → QDEV (RAM · 카드 · 디스크 자리 · 소리) · QCPU — QEMU 가 못 도는 ini 면 까닭을 말하고 실패
    local t; t=$($PY tools/config.py qemu-machine "$1" sdl) || return 1; mapfile -t QDEV <<<"${t//$'\r'/}"
    QCPU=$($PY tools/config.py --axis qemu machine "$1" cpu_model | tr -d '\r')
}
qemu_go() {   # qemu_go <o> <c.img> <s.img|-> <cpu> <장치…> — QEMU 를 띄워 QPID 를 둔다 (-display none · 판 로그 <o>/qemu.log)
    local o=$1 c=$2 s=$3 cpu=$4; shift 4
    local d=(-drive "file=$(cygpath -m "$c"),format=raw,if=none,id=c,cache=writeback")
    [ "$s" != - ] && d+=(-drive "file=$(cygpath -m "$s"),format=raw,if=none,id=s,cache=writeback")
    echo "$("$QEMU" --version | head -1) · -accel whpx · -machine pc · -cpu $cpu · ${*}" > "$o/qemu.txt"
    "$QEMU" -accel whpx -machine pc -cpu "$cpu" -smp 1 "${d[@]}" "$@" -rtc base=localtime -display none -name osab \
        > "$o/qemu.log" 2>&1 & QPID=$!
}
qemu_alive() { kill -0 "$QPID" 2>/dev/null; }
qemu_stop() { qemu_alive && { kill "$QPID" 2>/dev/null; sleep 1; kill -9 "$QPID" 2>/dev/null; }; wait "$QPID" 2>/dev/null; }

run_qdos() {   # run_qdos <o> <L> <cir|tri> — 박스 디스크의 사본 (장면은 run_dos 와 같게 쓴 뒤) 으로 QEMU
    local o=$1 L=$2 ini name img tag t0 r=0 f c
    case $3 in cir) ini=experiments/ini/msdoskr/cirrus/bench.ini ;; tri) ini=experiments/ini/msdoskr/trio64/bench.ini ;; esac
    qdev "$ini" || return 1
    name=$(echo "${ini#experiments/ini/}" | sed 's/\.ini$//; s#/#-#g'); img=$R/build/win/box/disks/$name-C.IMG
    dos_disk "$ini" "$name" || return 1
    mkdir -p build/win/qrun; c=build/win/qrun/dos-C.img; rm -f "$c"; cp --sparse=always "$img" "$c" || return 1
    tag=R$RANDOM$RANDOM; img=$(cygpath -m "$R/$c")
    for f in PCPB HERETIC QUAKE QUAKED2 DOOM1 DOOM2 END; do $F "$img" rm BOUT/$f.TXT >/dev/null 2>&1; done   # 박스 디스크에 남은 지난 결과
    $F "$img" put SCENE.BAT "$(dos_scene qwhpx $tag)" >/dev/null || { echo "[win-box-check] ★SCENE.BAT 을 못 씀"; return 1; }
    $F "$img" get CONFIG.SYS | sed 's/\r$//; s/^menudefault=[^,]*,/menudefault=BENCH,/; s/$/\r/' > "$o/cfg.txt"
    $F "$img" putfile CONFIG.SYS "$(cygpath -m "$o/cfg.txt")" >/dev/null || return 1
    $F "$img" get SCENE.BAT > "$o/scene.txt"
    t0=$(date +%s)
    qemu_go "$o" "$c" - "$QCPU" "${QDEV[@]}" -machine pcspk-audiodev=snd
    [ "$L" = busy ] && $BUSY on "$BPID" > "$o/busy.txt"
    while :; do sleep 3
        $F "$img" get BOUT/END.TXT 2>/dev/null | grep -q $tag && break
        qemu_alive || { r=1; echo "QEMU 가 먼저 끝남" >> "$o/qemu.log"; break; }
        [ $(( $(date +%s) - t0 )) -gt "${WBC_LIMIT:-900}" ] && { r=1; break; }
    done
    [ "$L" = busy ] && $BUSY off "$BPID" >/dev/null
    qemu_stop
    for f in PCPB HERETIC QUAKE QUAKED2 DOOM1 DOOM2 END; do $F "$img" get BOUT/$f.TXT > "$o/$f.TXT" 2>/dev/null || rm -f "$o/$f.TXT"; done
    return $r
}

qwin_dev() {   # qwin_dev <w98|w98v|xp> → QM (QEMU 축 C 마스터) · QDEV (ini 의 게스트 PC — tools/ini_axes.py)
    QM=$M; qdev "$INI" || return 1
    case $1 in
    w98|w98v) QDEV+=(-bios "$(cygpath -m "$R/third_party/seabios/out/bios.bin")") ;;
    xp)       QM=build/xpbench/xp-master-qwhpx.img ;;
    esac
}
run_qwin() {   # run_qwin <o> <L> <w98|w98v|xp> — 판마다 마스터의 새 사본 · 같은 시나리오 디스크 (run_win 과 같은 꼴의 결과)
    local o=$1 L=$2 sd x tmp c=build/win/qrun/c.img pw=0 t0 r=0 m2=
    win_spec "$3"; ensure_master "$M" || return 1; qwin_dev "$3" || return 1
    [ -f "$QM" ] || { echo "[win-box-check] ★QEMU 축 마스터 $QM 이 없다 — win-box-check.sh qprep 으로 만든다"; return 1; }
    sd=$(dirname "$M")/scen-qrun.img; tmp=$(mktemp -d)
    local extra=()
    for x in tools/winbench/osab/scen/$SCN-extra/*; do
        [ -f "$x" ] || continue
        if [ "$(basename "$x")" = Q2.CMD ]; then
            { cat "$x"; printf 'copy /y baseq2\\qconsole.log %%~d0\\OSAB\\QCONSOLE.LOG >nul\r\n'; } > "$tmp/Q2.CMD"; extra+=("$(cygpath -m "$tmp/Q2.CMD")")
        else extra+=("$(cygpath -m "$R/$x")"); fi
    done
    $PY -I "$(cygpath -m $R/$H/osab_disk.py)" mk "$(cygpath -m "$R/$sd")" "$(cygpath -m "$R/tools/winbench/osab/scen/$SCN.txt")" "${extra[@]}" > "$o/scen.txt" || return 1
    rm -rf "$tmp"
    mkdir -p build/win/qrun; rm -f "$c"; cp --sparse=always "$QM" "$c" && chmod u+w "$c" || return 1
    qemu_go "$o" "$c" "$sd" host "${QDEV[@]}"
    [ "$L" = busy ] && $BUSY on "$BPID" > "$o/busy.txt"
    $PY -I "$(cygpath -m $R/$H/osab_watch.py)" "$(cygpath -m "$R/$sd")" "$(cygpath -m "$o")" "${WBC_LIMIT:-2400}" > "$o/watch.txt"
    [ "$L" = busy ] && $BUSY off "$BPID" >/dev/null
    # 게스트가 스스로 꺼질 때까지 (최대 120 s) — Win98 은 QEMU 에서 종료 중 멈춘다 (리눅스 qkvm 도 · osab-run FORCE_AFTER_END) → 끝 표식 뒤 45 s
    local lim=120; [ "$SCN" = w98 ] && lim=45
    for x in $(seq $lim); do qemu_alive || { pw=1; break; }; sleep 1; done
    echo "poweroff=$pw wait=${x}s" > "$o/poweroff.txt"; qemu_stop
    mkdir -p "$o/osab"; $PY -I "$(cygpath -m $R/$H/osab_disk.py)" get "$(cygpath -m "$R/$sd")" "$(cygpath -m "$o/osab")" >/dev/null 2>&1
    cp "$o/osab/7ZB.TXT" "$o/osab/PROC.TXT" "$o/osab/CPU.CSV" "$o/" 2>/dev/null
    if [ -f "$o/osab/QCONSOLE.LOG" ]; then cp "$o/osab/QCONSOLE.LOG" "$o/qconsole.log"
    else $F "$(cygpath -m "$R/$c")" get BENCH/Q2/baseq2/qconsole.log > "$o/qconsole.log" 2>/dev/null; fi
    grep -q "marker 00ffff" "$o/OUT.TXT" 2>/dev/null || r=1
    return $r
}
qprep() {   # XP 의 QEMU 축 마스터 — 기본 마스터 사본을 QEMU 로 한 번 부팅 (로그온 · 새 CPU 설치 · 30 s · 끄기) → xp-master-qwhpx.img
    local o=build/win/qrun/prep sd c=build/win/qrun/c.img q=build/xpbench/xp-master-qwhpx.img x pw=0
    win_spec xp; ensure_master "$M" || return 1; qwin_dev xp || return 1
    rm -rf "$o"; mkdir -p "$o"; sd=build/xpbench/scen-qrun.img
    printf '# QEMU 축 마스터 준비: 로그온 (새 CPU 설치) 뒤 끄기\r\nlog logon\r\nsleep 30000\r\npoweroff\r\n' > "$o/scen.txt"
    $PY -I "$(cygpath -m $R/$H/osab_disk.py)" mk "$(cygpath -m "$R/$sd")" "$(cygpath -m "$R/$o/scen.txt")" > "$o/mk.txt" || return 1
    rm -f "$c"; cp --sparse=always "$M" "$c" && chmod u+w "$c" || return 1
    qemu_go "$o" "$c" "$sd" host "${QDEV[@]}"
    for x in $(seq 600); do qemu_alive || { pw=1; break; }; sleep 1; done
    qemu_stop
    [ $pw = 1 ] || { echo "[win-box-check] ★qprep: 600 s 안에 스스로 꺼지지 않음 ($o/qemu.log)"; return 1; }
    mv "$c" "$q.tmp" && mv "$q.tmp" "$q" || return 1
    { echo "base=$(cat build/xpbench/xp-master.sha16 2>/dev/null)"; echo "qemu=$("$QEMU" --version | head -1)"; echo "made=$(date -Is)"; } > "$q.stamp"
    echo "[win-box-check] $q 완료 (${x} s)"; cat "$q.stamp"
}

run_one() {   # run_one <결과폴더> <idle|busy> <시나리오> <엔진>
    local o=$1/$2-$3-$4 c t0 r
    [ -f "$o/DONE" ] && { echo "[win-box-check] $2 $3 $4 — 이미 있음"; return 0; }
    c=$(eng "$4") || { echo "[win-box-check] 모르는 엔진 $4"; return 1; }
    VMM_PRE=${WBC_IGNORE_PIDS:-}   # 못 끄는 찌꺼기 프로세스 (재부팅 전까지 · §r0-exit 전의 판) 는 셈하지 않는다
    [ -n "$(ours)" ] && { echo "[win-box-check] ★osa-vmm 이 이미 돈다 ($(ours | tr '\n' ' ')) — 그 판을 먼저 끝낸다"; return 1; }
    rm -rf "$o"; mkdir -p "$o"
    local we=${WBC_ENV:-}; we=${we%"${we##*[! ;]}"}   # 끝의 ; · 빈칸을 걷고 하나를 붙인다 — 끝 ; 가 없으면 wbox 의 PowerShell 줄이 깨져 Manager 가 안 뜬다
    export WBOX_ENV="\$env:CPU='$c';${we:+ $we;}"
    t0=$(date +%s)
    ( while [ ! -f "$o/.memstop" ]; do $MEM >> "$o/mem.log" 2>/dev/null; for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do [ -f "$o/.memstop" ] && break; sleep 1; done; done ) & local mp=$!
    if [ "$4" = qwhpx ]; then case $3 in cir|tri) run_qdos "$o" "$2" "$3" ;; w98|w98v|xp) run_qwin "$o" "$2" "$3" ;; *) false ;; esac
    else case $3 in cir|tri) run_dos "$o" "$2" "$3" "$4" ;; w98|w98v|xp) run_win "$o" "$2" "$3" ;; *) false ;; esac; fi; r=$?
    case $3 in cir|tri|w98|w98v|xp) ;; *) echo "[win-box-check] 모르는 시나리오 $3"; touch "$o/.memstop"; return 1 ;; esac
    touch "$o/.memstop"; wait $mp; rm -f "$o/.memstop"
    [ $r = 0 ] && echo "$WBOX_ENV" > "$o/DONE"
    echo "$(date +%T) $2 $3 $4 $(( $(date +%s) - t0 )) s$([ $r = 0 ] || echo ' ★끝까지 못 감')"
}

case "${1:-}" in
run) O=${2:?결과 폴더}; L=${3:?idle 또는 busy}; shift 3; [ $# -gt 0 ] || { echo "시나리오:엔진 을 적는다"; exit 1; }
     [ "$L" = idle ] || [ "$L" = busy ] || { echo "idle 또는 busy"; exit 1; }
     mkdir -p "$O"; echo "$(git log -1 --format=%h) $(sha256sum build/win/osa-vmm.exe | cut -c1-16) ${WBC_ENV:-}" >> "$O/cond.txt"
     for x in "$@"; do run_one "$O" "$L" "${x%%:*}" "${x##*:}"; done ;;
qprep) qprep ;;
sum) shift; $PY tools/box-check-sum.py $(for d in "${@:?결과 폴더}"; do cygpath -m "$d"; done) ;;
*) sed -n 2,22p "$0" ;;
esac
