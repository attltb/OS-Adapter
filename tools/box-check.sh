#!/bin/bash
# tools/box-check.sh — 박스 러너 점검 (리눅스): 사용자와 같은 길로 켠 머신에서 HYBRID 의 엔진 판정이 맞는지 본다.
#
#   사용자와 같은 길 = OS Adapter Manager 를 데스크톱 프로그램으로 (tools/pkg/os-adapter-manager 와 같은 환경) → 머신 시작 → 창.
#   prun · bench-app 과 다른 것: 코어 격리 · performance 조절기 · perf 허용을 «요구하지 않는다» — 실제 사용자에게 없는 조건이다.
#   그 셋이 켜져 있으면 점검이 되지 않으므로 거절한다 (BOXCHK_FORCE=1 = 그래도).
#
#   box-check.sh cond                                   호스트 조건만 본다
#   box-check.sh run <결과폴더> <idle|busy> <시나리오:엔진> …   하나씩 차례로 · 이미 끝난 판은 건너뜀 (이어 돌리기)
#   box-check.sh sum <결과폴더> [<결과폴더2> …]           표 · HYBRID 가 더 나은 엔진의 80 % 아래면 ★ · 폴더가 여럿이면 HYBRID 끼리 나란히
#
#   시나리오 = tri · cir (DOS: PCPBench · Heretic · Quake 둘 · Doom · Doom2 — HV 는 Doom 둘을 뺀다: 10 fps 라 몇 분)
#              w98 (Cirrus) · w98v (std + vmdisp9x) · xp (창 · 파일 · 7-Zip · Quake 2) · w95 (WinBench 96 — 길다)
#   엔진 = jit · hybrid · hv.   busy = 논리 CPU 마다 바쁜 루프 하나 (보통 우선순위).
#   BOXCHK_ENV="NAME=값 …" = VMM 환경에 더한다 (노브 대조 · 진단) — 폴더를 따로 쓴다.  BOXCHK_VMM=<바이너리>.
#   BOXCHK_APPS="doom2 …" = DOS 시나리오에서 그 앱만 (pcpb heretic quake quaked2 doom1 doom2) — 짧은 진단 판 · 폴더를 따로 쓴다.
#   BOXCHK_REP=<n> = Heretic · Quake 를 잇달아 n 번 (데모가 1–2 초라 busy 한 번은 두 배씩 흔들린다 — 결과 파일에 줄이 n 개 · sum 은 하나만 보여 준다).
#   BOXCHK_PINLOAD=1 = busy 의 루프를 논리 CPU 마다 하나씩 고정 (안 하면 호스트가 옮겨 vCPU 코어의 몫이 판마다 다르다 — 엔진끼리 견줄 때).
#   BOXCHK_SCEN=<scen 이름> = 윈도우 시나리오 글을 바꾼다 (w98-wins = 창만 · 2 분).
set -u
R=$(cd "$(dirname "$0")/.." && pwd); cd "$R" || exit 2
I=${BOXCHK_INSTALL:-$R/build/box-check}; VMM=${BOXCHK_VMM:-$R/build/kvm-vmm}
spec() {   # 시나리오 → ini · 마스터 · 시나리오 글 · 덤 폴더
    case $1 in
    tri)  INI=msdoskr/trio64/bench.ini ;;
    cir)  INI=msdoskr/cirrus/bench.ini ;;
    w98)  INI=win98/xb-w98.ini;  SC=w98 ;;
    w98v) INI=win98/xb-w98v.ini; SC=w98 ;;
    xp)   INI=p4/xb-xp.ini;      SC=xp ;;
    w95)  INI=win95/xb-w95.ini;  SC=w95-wb96 ;;
    *) echo "[box-check] 모르는 시나리오 $1"; return 1 ;; esac; INI=experiments/ini/$INI
    SC=${BOXCHK_SCEN:-${SC:-}}
    python3 tools/config.py runs-on box "$INI" && M=$(python3 tools/config.py c-image-source "$INI") || return 1; [ -f "$M" ] || { echo "[box-check] ★$1: 마스터 $M 이 없다"; return 1; }; }
export MTOOLS_SKIP_CHECK=1
off() { echo $(( $(sfdisk -d "$1" 2>/dev/null | grep -oP 'start= *\K[0-9]+' | head -1) * 512 )); }
cond() {
    local iso nz gov par bad=0
    iso=$(cat /sys/devices/system/cpu/isolated 2>/dev/null); nz=$(cat /sys/devices/system/cpu/nohz_full 2>/dev/null); [ "$nz" = "(null)" ] && nz=
    gov=$(cat /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor 2>/dev/null | sort | uniq -c | tr -s ' \n' ' '); par=$(cat /proc/sys/kernel/perf_event_paranoid)
    echo "[box-check] $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2-) · 커널 $(uname -r) · 격리 «$iso» · nohz_full «$nz» · 조절기$gov· perf_event_paranoid $par · 부하 $(cut -d' ' -f1 /proc/loadavg)"
    [ -n "$iso$nz" ] && { echo "[box-check] ★코어 격리가 켜져 있다"; bad=1; }
    grep -q performance <<<"$gov" && { echo "[box-check] ★performance 조절기가 있다"; bad=1; }
    [ "$par" -le 1 ] && { echo "[box-check] ★perf 가 열려 있다 (기본 Ubuntu = 4)"; bad=1; }
    [ $bad = 0 ] || [ "${BOXCHK_FORCE:-0}" = 1 ]
}
want() { [ -z "${BOXCHK_APPS:-}" ] || [[ " $BOXCHK_APPS " == *" $1 "* ]]; }   # DOS 시나리오에서 이 앱을 도나
make_one() {   # make_one <이름> <시나리오> <엔진>
    local n=$1 e=$3 md=$I/machines/$1 d=$I/disks/$1-C.IMG t tmp i B a x; spec "$2" || return 1; tmp=$(mktemp -d)
    tools/make-machine-dir.sh --config "$INI" --no-disks "$tmp/md" >/dev/null || return 1
    rm -rf "$md" "$tmp/md/disks"; mkdir -p "$md" "$I/disks" "$I/manager"; cp -r "$tmp/md/." "$md/"
    if grep -q '^\[execution\]' "$md/SETUP.INI" 2>/dev/null; then
        sed -i '/^\[execution\]/,/^\[/{/^engine /d}' "$md/SETUP.INI"; sed -i "s/^\[execution\].*/&\nengine    = $e/" "$md/SETUP.INI"
    else printf '\n[execution]\nengine    = %s\n' "$e" >> "$md/SETUP.INI"; fi
    for t in "$md"/TOPOLOGY*.INI; do sed -i -E "s/^([[:space:]]*image[[:space:]]*=[[:space:]]*)(C|S)\.(img|IMG)[[:space:]]*$/\1$n-\2.IMG/" "$t"; done
    rm -f "$d" "$I/disks/$n-S.IMG"; cp --reflink=auto --sparse=always "$M" "$d" && chmod u+w "$d" || return 1
    case $2 in tri|cir) ;; *)                                       # 윈도우 — 마스터는 그대로 · 시나리오 디스크를 붙인다
        x=$I/disks/$n-S.IMG; tools/winbench/osab/mkdisk.sh "$x" 64 >/dev/null && mmd -i "$x@@32256" ::/OSAB || return 1
        iconv -f utf-8 -t cp949 "tools/winbench/osab/scen/$SC.txt" | sed 's/$/\r/' > "$tmp/SCEN.TXT"; mcopy -i "$x@@32256" "$tmp/SCEN.TXT" ::/OSAB/SCEN.TXT || return 1
        for a in tools/winbench/osab/scen/$2-extra/*; do [ -f "$a" ] && mcopy -i "$x@@32256" "$a" "::/OSAB/$(basename "$a")"; done
        rm -rf "$tmp"; return 0 ;; esac
    i="$d@@$(off "$d")"; B='C:\BOUT'
    printf '\xb8\x00\x53\x31\xdb\xcd\x15\xb8\x04\x53\x31\xdb\xcd\x15\xb8\x01\x53\x31\xdb\xcd\x15\xb8\x0e\x53\x31\xdb\xb9\x02\x01\xcd\x15\xb8\x07\x53\xbb\x01\x00\xb9\x03\x00\xcd\x15\xba\x32\x01\xb4\x09\xcd\x21\xc3\x4f\x46\x46\x3a\x20\x73\x74\x69\x6c\x6c\x20\x6f\x6e\x0d\x0a\x24' > "$tmp/OFF.COM"   # APM 1.1 전원 끄기 (리얼 모드)
    mcopy -o -i "$i" "$tmp/OFF.COM" ::/BENCH/OFF.COM
    mcopy -n -i "$i" ::/CONFIG.SYS "$tmp/c"; sed -i 's/^menudefault=[^,]*,.*/menudefault=BENCH,1\r/' "$tmp/c"; mcopy -o -i "$i" "$tmp/c" ::/CONFIG.SYS
    mdeltree -i "$i" ::/BOUT 2>/dev/null; mmd -i "$i" ::/BOUT; mdel -i "$i" ::/BENCH/QUAKE/ID1/QCONSOLE.LOG 2>/dev/null
    {   printf '@ECHO OFF\r\n'
        want pcpb && printf 'CD \\BENCH\\PCPBENCH\r\nPCPBENCH /VGAMODE /ONCE > %s\\PCPB.TXT\r\n' "$B"
        want heretic && for t in $(seq "${BOXCHK_REP:-1}"); do printf 'CD \\GAMES\\HERETIC\r\nHERETIC -timedemo demo1 >> %s\\HERETIC.TXT\r\n' "$B"; done
        for a in 1:bquit:QUAKE 2:bquitl:QUAKED2; do IFS=: read -r t x a <<<"$a"; want "${a,,}" || continue; for _ in $(seq "${BOXCHK_REP:-1}"); do
            printf 'CD \\BENCH\\QUAKE\r\nQUAKE -nocdaudio -condebug +timedemo demo%s +exec %s.cfg\r\nTYPE ID1\\QCONSOLE.LOG >> %s\\%s.TXT\r\nDEL ID1\\QCONSOLE.LOG\r\n' "$t" "$x" "$B" "$a"; done; done
        [ "$e" = hv ] && [ -z "${BOXCHK_APPS:-}" ] || { want doom1 && printf 'CD \\BENCH\\DOOMS\r\nDOOM -timedemo demo3 > %s\\DOOM1.TXT\r\n' "$B"; want doom2 && printf 'CD \\GAMES\\DOOM2\r\nDOOM2 -timedemo demo3 > %s\\DOOM2.TXT\r\n' "$B"; }
        printf 'ECHO END > %s\\END.TXT\r\nC:\\BENCH\\OFF\r\n' "$B"; } > "$tmp/s"
    mcopy -o -i "$i" "$tmp/s" ::/SCENE.BAT; rm -rf "$tmp"
}
run_one() {   # run_one <결과폴더> <idle|busy> <시나리오> <엔진>
    local o=$1/$2-$3-$4 n=bc-$3-$4 pid t0 k r=0 lim loads=()
    [ -f "$o/DONE" ] && { echo "[box-check] $2 $3 $4 — 이미 있음"; return 0; }
    rm -rf "$o"; mkdir -p "$o"; case $3 in w95) lim=3600 ;; tri|cir) lim=900 ;; *) lim=2400 ;; esac
    make_one "$n" "$3" "$4" || { echo "[box-check] $n 을 못 만듦"; return 1; }
    ( cd "$HOME" && exec env OSA_MANAGER=1 OSA_REMOTE=1 OSA_INSTALL="$I" META_MOUNT="$I/manager" OSA_ASSETS="$I/boot" KVM_RUN_SECS=0 \
        OSA_MANAGER_START="$n" ${BOXCHK_ENV:-} "$VMM" ) > "$o/vmm.log" 2>&1 &
    pid=$!; t0=$(date +%s)
    for k in $(seq 60); do grep -aq 'guest runs on' "$o/vmm.log" && break; kill -0 $pid 2>/dev/null || break; sleep 1; done
    grep -aq 'guest runs on' "$o/vmm.log" || { echo "[box-check] ★$n 이 시작하지 않음 — $o/vmm.log"; kill $pid 2>/dev/null; return 1; }
    if [ "$2" = busy ]; then for k in $(seq "$(nproc)"); do ( while :; do :; done ) & loads+=($!); [ "${BOXCHK_PINLOAD:-0}" = 1 ] && taskset -cp $((k - 1)) $! >/dev/null; done; fi
    while kill -0 $pid 2>/dev/null && ! grep -aq 'back to OS Adapter Manager' "$o/vmm.log"; do
        [ $(( $(date +%s) - t0 )) -gt "${BOXCHK_LIMIT:-$lim}" ] && { echo "[box-check] ★$n 시간 초과"; r=1; break; }; sleep 1; done
    [ ${#loads[@]} -gt 0 ] && kill "${loads[@]}" 2>/dev/null
    { echo "ctx"; grep ctxt /proc/$pid/task/$pid/status; } > "$o/ctx.txt" 2>/dev/null
    sleep 2; kill $pid 2>/dev/null; wait $pid 2>/dev/null
    local d=$I/disks/$n-C.IMG f
    case $3 in tri|cir) mcopy -n -i "$d@@$(off "$d")" '::/BOUT/*.TXT' "$o/" 2>/dev/null; [ -f "$o/END.TXT" ] || r=1 ;;
    *)  for f in OUT.TXT CPU.CSV 7ZB.TXT PROC.TXT; do mcopy -n -i "$I/disks/$n-S.IMG@@32256" "::/OSAB/$f" "$o/" 2>/dev/null; done; grep -aq poweroff "$o/OUT.TXT" 2>/dev/null || grep -aq 'marker' "$o/OUT.TXT" 2>/dev/null || r=1
        if [ "$3" = xp ]; then dd if="$d" of="$I/p1.ntfs" bs=512 skip=63 conv=sparse status=none; ntfscat -f "$I/p1.ntfs" /BENCH/Q2/baseq2/qconsole.log > "$o/qconsole.log" 2>/dev/null; rm -f "$I/p1.ntfs"
        else mcopy -n -i "$d@@$(off "$d")" ::/BENCH/Q2/baseq2/qconsole.log "$o/qconsole.log" 2>/dev/null; fi ;; esac
    cp "$I/machines/$n/HOSTLOG.TXT" "$o/" 2>/dev/null; rm -rf "$d" "$I/disks/$n-S.IMG" "$I/machines/$n"       # 다음 판 자리 (결과는 다 꺼냈다)
    [ $r = 0 ] && echo "${BOXCHK_ENV:-}" > "$o/DONE"; echo "$(date +%T) $2 $3 $4 $(( $(date +%s) - t0 )) s$([ $r = 0 ] || echo ' ★끝까지 못 감')"
}
case "${1:-}" in
cond) cond ;;
run)  O=${2:?결과 폴더}; L=${3:?idle 또는 busy}; shift 3; [ $# -gt 0 ] || { echo "시나리오:엔진 을 적는다"; exit 1; }
      mkdir -p "$O"; cond | tee -a "$O/cond.txt"; [ "${PIPESTATUS[0]}" = 0 ] || exit 1
      [ -x "$VMM" ] || { echo "[box-check] $VMM 이 없다 (make pivot)"; exit 1; }
      echo "$(sha256sum "$VMM" | cut -c1-16) $(git log -1 --format=%h) ${BOXCHK_ENV:-}" >> "$O/cond.txt"
      for x in "$@"; do run_one "$O" "$L" "${x%%:*}" "${x##*:}"; done ;;
sum)  shift; python3 tools/box-check-sum.py "${@:?결과 폴더}" ;;
*) sed -n 2,20p "$0" ;;
esac
