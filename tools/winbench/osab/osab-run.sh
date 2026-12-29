#!/bin/bash
# tools/winbench/osab/osab-run.sh <축> <os> <시나리오.txt(UTF-8)> <출력 디렉터리> [한도 초]
#
#   윈도우 대조 벤치 한 판 — 측정용 마스터의 새 사본으로 부팅 → OSAB.EXE 가 시나리오를 돌리고 스스로 끈다.
#   축 = ours@HV_ONLY · ours@JIT_ONLY · ours@HYBRID · qkvm · qtcg · dbx (DOSBox-X · w98 · w95 · 12-14).  os = w95 (WinBench 96 · 12-14) 도.   os = xp (마스터 build/xpbench/xp-master.img).
#
#   ★같은 것: 마스터 사본 (판마다 새로) · 512 MB · vCPU 1 · std 카드 1024×768×32 (Bochs VBE 드라이버) · C: = virtio-blk ·
#     시나리오 디스크 = 두 번째 virtio-blk · NIC · 사운드 · USB 없음 · 실행 스레드 (우리 vCPU · QEMU vCPU) 만 격리 코어.
#   ★다른 것 (못 맞춤): 칩셋 (우리 i845 · QEMU i440fx) · 보이는 CPU (HV · KVM = 호스트 · 우리 JIT = Pentium 4 · TCG = coreduo).
#
#   시계 검증: 시나리오의 두 표식 (마젠타 → 시안) 을 게스트는 QPC 로, 호스트는 1 초마다 찍은 화면으로 잰다 →
#   clock.txt 에 «게스트 구간 · 호스트 구간 · 비율».  비율이 1 에서 벗어난 판의 시간은 싣지 않는다.
#   화면: 30 초마다 shots/ (판 처음 몇 분에 오류 창이 없는지 사람이 본다).
set -u
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"; cd "$ROOT" || exit 2
AX=$1; OS=$2; SCEN=$3; OUT=$4; LIMIT=${5:-3600}
# ★게스트 PC (RAM · 카드 · 디스크 자리 · 소리 · 마스터) 는 ini 하나가 정한다 — 대조군에 없는 것은 그 ini 의 [axis.qemu] · [axis.dosbox-x]
#   (config.py qemu-machine · dosbox-machine · docs/oracle/DESIGN-EXPERIMENT-INI.md).  여기 남는 것 = 대조군을 «어떻게 돌리나» 뿐이다.
QBIOS=(); FORCE_AFTER_END=
case "$OS" in
xp)  B=build/xpbench; INI=experiments/ini/p4/xb-xp.ini ;;
w98|w98v|w95) # Win98 SE (patcher9x — HV · KVM 에서 VMM.VXD TLB 버그 회피) · Win95 OSR2 한글 (WinBench 96 · 마스터 만든 법 w95/README.md)
     # w98v = 같은 마스터에 반가상 화면 (Bochs VBE «std» 카드 + vmdisp9x 2D 드라이버 · 12-09) — 화면만 다르다.
     case "$OS" in w95) B=build/w95bench; INI=experiments/ini/win95/xb-w95.ini ;; *) B=build/w98bench; INI=experiments/ini/win98/xb-$OS.ini ;; esac
     # ★펌웨어 = 우리 SeaBIOS 빌드 (QEMU 설정 · CONFIG_PNPBIOS) — QEMU 동봉 bios.bin 으로는 이 (비-ACPI) 설치가 «플러그 앤
     #   플레이 바이오스» 를 못 찾아 (코드 24) PCI 가 안 잡히고 디스플레이가 «올바르게 구성되지 않음» (12-09 실측).
     QBIOS=(-bios third_party/seabios/out/bios.bin)
     # ★QEMU-KVM (이 AMD 호스트) 에서 Win98 SE 가 종료 중 VGA BIOS 안 «치명적 오류 06» 으로 안 꺼진다 (TCG · 우리 HV 는 꺼짐 ·
     #   -vme · split irqchip · 우리 VBIOS 로도 같음, 12-09) — 끝 표식 뒤 45 s 면 하니스가 끈다 (결과 파일은 그 전에 써졌다).
     FORCE_AFTER_END=45 ;;
*) echo "osab-run: 모르는 os $OS" >&2; exit 2 ;;
esac
RUND=build/run-headless/${INI#experiments/ini/}; RUND=${RUND%.ini}
case "$AX" in ours@*) INI_AXIS= ;; q*) INI_AXIS=qemu ;; dbx) INI_AXIS=dosbox-x ;; *) echo "osab-run: 모르는 축 $AX" >&2; exit 2 ;; esac
cfg() { python3 tools/config.py ${INI_AXIS:+--axis $INI_AXIS} "$@"; }
MASTER=$(cfg c-image-source "$INI") || exit 2         # 그 축의 C: 마스터
DIFFERS=""; [ -n "$INI_AXIS" ] && { DIFFERS=$(cfg runs-on "$INI_AXIS" "$INI") || exit 2; }
if [ "$INI_AXIS" = qemu ]; then
    # QEMU 축 소리 (12-11 사용자: 대조군 소리도 듣는다 — 우리 축도 호스트 스피커로 낸다) = 호스트 스피커 (pa · ★pipewire 백엔드는 SB16 앱이 간헐로 멈춘다 — tools/bench-app.sh 머리말 12-13).
    #   OSAB_QAUDIO=none = 예전 (소리 없음) · OSAB_QWAV=<path> = SB16 출력을 wav 파일로 (§sb16-loop 대조) · OSAB_QSND=<장치> = XP 의 AC97 대신
    QAUD=${OSAB_QAUDIO:-pa}; [ -n "${OSAB_QWAV:-}" ] && QAUD=wav,path=$OSAB_QWAV
    QDEV=$(cfg qemu-machine "$INI" "$QAUD") && QTCGCPU=$(cfg machine "$INI" cpu_model) || exit 2
    mapfile -t QDEV <<<"$QDEV"; QDEV+=("${QBIOS[@]}")
    [ -n "${OSAB_QSND:-}" ] && QDEV=("${QDEV[@]/#AC97,/$OSAB_QSND,}")
fi
mkdir -p "$OUT/shots"
[ -n "$DIFFERS" ] && { echo "── ini 와 다른 점 ($AX · $INI):"; sed 's/^/     /' <<<"$DIFFERS"; } | tee "$OUT/differs.txt"
SD=$B/scen-run.img                        # ini 의 [disk.s] 가 가리키는 자리 (우리 축) — QEMU 축도 같은 파일을 쓴다
QD=$B/qrun; mkdir -p "$QD"
export MTOOLS_SKIP_CHECK=1

# ── 시나리오 디스크 ──
tools/winbench/osab/mkdisk.sh "$SD" 64 >/dev/null || exit 2
mmd -i "$SD@@32256" ::/OSAB
{ iconv -f utf-8 -t cp949 "$SCEN" > "$OUT/SCEN.raw" && sed "s/$/\r/" "$OUT/SCEN.raw" > "$OUT/SCEN.TXT" && rm "$OUT/SCEN.raw"; } || { echo "osab-run: 시나리오를 CP949 로 못 바꿈" >&2; exit 2; }
mcopy -i "$SD@@32256" "$OUT/SCEN.TXT" ::/OSAB/SCEN.TXT
X=$(dirname "$SCEN")/$OS-extra; [ -d "$X" ] && for f in "$X"/*; do mcopy -i "$SD@@32256" "$f" "::/OSAB/$(basename "$f")"; done   # 시나리오 부속 (Quake 2 cfg 등)

shot() {   # shot <out.png>
    case "$AX" in
        ours@*) tools/prun.sh shot "$1" >/dev/null 2>&1 ;;
        q*)     tools/qmpc.py "$QD/qmp.sock" shot "$1" >/dev/null 2>&1 ;;
        dbx)    local w; w=$(DISPLAY=$DBDISP xdotool search --pid "$QPID" 2>/dev/null | tail -1); [ -n "$w" ] &&
                DISPLAY=$DBDISP xwd -silent -id "$w" > "$QD/cur.xwd" 2>/dev/null && tools/winbench/osab/xwd2png.py "$QD/cur.xwd" "$1" 2>/dev/null ;;
    esac
}
alive() {
    case "$AX" in
        ours@*) tools/prun.sh status 2>/dev/null | grep -q ALIVE ;;
        q*|dbx) kill -0 "$QPID" 2>/dev/null ;;
    esac
}

# ── 기동 ──
T0=$(date +%s.%N)
case "$AX" in
ours@*)
    ENG=${AX#ours@}
    tools/prun.sh stop >/dev/null 2>&1
    # ★화면 내보내기 1 초 주기 — 헤드리스 (SDL dummy · GL 없음) 에선 창 크기 조정·AA 를 CPU 가 60 Hz 로 해서 공유 L3 를
    #   다툰다 (12-09 실측: 7-Zip b 37.1 s → 32.5 s).  실사용은 GL.  QEMU 축은 -display none (아예 안 그림) 이라 맞춘다.
    # 캠페인이 고정한 바이너리 (<결과 루트>/kvm-vmm · osab-campaign.sh) 가 있으면 그것 — 캠페인 도중 src 가 바뀌어도
    # prun 의 자동 빌드가 측정 바이너리를 바꾸지 않게.
    PIN="$(dirname "$(dirname "$OUT")")/kvm-vmm"; [ -x "$PIN" ] && export OSA_VMM="$PIN" && echo "vmm: $PIN" >> "$OUT/pin.log"
    # OSAB_MASTER=<img> — 우리 축만 다른 C 마스터 (마스터 대조 · 12-14 DMA 전 ↔ 후): 기계 폴더를 새로 만든 뒤 C.IMG 만 바꾸고 그대로 띄운다
    if [ -n "${OSAB_MASTER:-}" ]; then
        make --no-print-directory machine-dir CONFIG="$INI" >/dev/null 2>&1 || { echo "osab-run: machine-dir 실패"; exit 2; }
        cp --sparse=always "$OSAB_MASTER" "$RUND/disks/C.IMG" && chmod u+w "$RUND/disks/C.IMG" || exit 2
        export OSA_KEEP=1; echo "master: $OSAB_MASTER" >> "$OUT/pin.log"
    fi
    # §cold-img (12-16) — 띄우기 전에 실행 이미지를 호스트 페이지 캐시에 둔다 (두 축 같은 조건 · 노브 OSAB_WARM=0 = 예전 길).
    #   마스터는 O_DIRECT 로 읽어 복사하고 (8 GB 마스터를 캐시로 읽으면 14 GB 호스트에서 갓 쓴 이미지가 밀린다) 이미지는 데이터
    #   구간만 읽는다 (imgwarm.py).  밀린 판: 우리 HV XP 복사 325 → 485-805 ms · 창 첫 열기 +25 %.  QEMU-KVM 이 안 흔들린 (342 ms)
    #   까닭 = 그 마스터 (xp-master-qkvm.img) 는 sparse 라 cp 가 데이터 1.5 GB 만 읽었다 — 우리 축 마스터는 8 GB 를 다 할당한 파일.
    if [ "${OSAB_WARM:-1}" = 1 ]; then
        if [ -z "${OSAB_MASTER:-}" ]; then
            make --no-print-directory machine-dir CONFIG="$INI" >/dev/null 2>&1 || { echo "osab-run: machine-dir 실패"; exit 2; }
            rm -f "$RUND/disks/C.IMG"
            dd if="$MASTER" of="$RUND/disks/C.IMG" bs=4M iflag=direct conv=sparse status=none && chmod u+w "$RUND/disks/C.IMG" || exit 2
            export OSA_KEEP=1
        fi
        python3 -I tools/winbench/osab/imgwarm.py "$RUND"/disks/*.IMG "$SD" > "$OUT/warm.txt"
    fi
    # ★VMM 기한 (KVM_RUN_SECS) 은 판 한도보다 길게 — prun 기본 3600 s 이면 JIT 판 한도 5400 s 가 소용없고, 기한이 끝나 VMM 이 스스로 나간 것을
    #   «OFF» 로 적었다 (12-13 Win98 JIT r1 · 12-14).  env 는 뒤의 값이 이긴다 (prun 이 우리 인자를 자기 값 뒤에 둔다).
    PRESENT_PERIOD=${OSAB_PRESENT_PERIOD:-1000000} tools/prun.sh start "$INI" CPU="$ENG" KVM_RUN_SECS=$(( ${LIMIT%.*} + 600 )) > "$OUT/start.log" 2>&1 || { echo "osab-run: prun start 실패"; exit 2; }
    T0=$(date +%s.%N)
    ;;
qkvm|qkvm-rec|qkvm-iot|qtcg)
    # 축 변형 (12-09): qkvm = QEMU 기본값 (cache=writeback · aio=threads · I/O 는 메인 루프) ·
    #   qkvm-rec = libvirt/RHEL 권장 (cache=none · aio=native · iothread · PIT 틱 delay · RTC slew) ·
    #   qkvm-iot = qkvm-rec 에서 캐시만 우리와 같은 조건 (호스트 페이지 캐시 · writeback · aio=threads).
    DC="cache=writeback"; QX=(); QRTC="base=localtime"; QD2=("${QDEV[@]}")
    QEMU=$(tools/osa-tool.sh qemu 11.1) || exit 2; QFW=(); for d in "${QEMU%/*}"/../qemu-*/pc-bios; do [ -d "$d" ] && QFW=(-L "$d"); done
    case "$AX" in qkvm-rec|qkvm-iot)
        [ "$AX" = qkvm-rec ] && DC="cache=none,aio=native" || DC="cache=writeback,aio=threads"
        QX=(-object iothread,id=io0 -global kvm-pit.lost_tick_policy=delay); QRTC="base=localtime,driftfix=slew"
        for i in "${!QD2[@]}"; do case "${QD2[$i]}" in virtio-blk-pci,*) QD2[$i]="${QD2[$i]},iothread=io0" ;; esac; done ;;
    esac
    # ★Win95 · KVM = split 이 기본 (12-16) — 커널 PIT 면 게스트의 61h 쓰기마다 QEMU 가 KVM_SET_PIT2 로 카운터를 처음부터 다시 세게 해
    #   WinBench 96 이 CPU 속도를 0 으로 재고 «나누기 오류» 로 죽는다 (UPSTREAM-DEFECTS §2.8).  OSAB_QMACH= (빈 값) 이면 QEMU 기본값.
    [ "$OS" = w95 ] && [ "$AX" != qtcg ] && OSAB_QMACH=${OSAB_QMACH-,kernel_irqchip=split}
    if [ "$AX" != qtcg ]; then QACC="-accel kvm"; QCPU="${OSAB_QCPU:-host${OSAB_QCPU_SUFFIX:-}}"; else QACC="-accel tcg"; QCPU="$QTCGCPU"; fi
    # OSAB_QMASTER=<img> — QEMU 축만 다른 C 마스터 (후보 이미지 대조 · 우리 축은 OSA_KEEP=1 로 같은 이미지를 RUND 에 두고)
    # ★XP · KVM 축 (-cpu host) 기본 = 이 호스트 CPU 를 미리 깐 마스터 (12-14 · mk-qmaster.sh 머리말) — 기본 마스터는 우리 VMM 의
    #   CPU 로 깔려 QEMU 축만 매 판 로그온 때 «새 프로세서» 를 설치했고, 그 서명 확인이 카탈로그 DB 를 미리 데웠다.
    QM=${OSAB_QMASTER:-}
    if [ -z "$QM" ] && [ "$OS" = w95 ]; then
        QM=$MASTER
        [ -f "$QM" ] && grep -qx "base=$(cat $B/w95-master.sha16)" "$QM.stamp" 2>/dev/null \
            || { echo "osab-run: QEMU 축 Win95 마스터 $QM 가 없거나 낡았다 — tools/winbench/osab/w95/README.md" >&2; exit 2; }
    fi
    if [ -z "$QM" ] && [ "$OS" = xp ] && [ "$AX" != qtcg ] && [ "${QCPU%%,*}" = host ]; then
        QM=$B/xp-master-qkvm.img
        WANT=$(printf 'ACPI\\%s_-_X86_FAMILY_%s_MODEL_%s' "$(sed -n 's/^vendor_id\s*:\s*//p' /proc/cpuinfo | head -1)" \
               "$(sed -n 's/^cpu family\s*:\s*//p' /proc/cpuinfo | head -1)" "$(sed -n 's/^model\s*:\s*//p' /proc/cpuinfo | head -1)" | tr a-z A-Z)
        [ -f "$QM" ] && grep -qx "base=$(cat $B/xp-master.sha16)" "$QM.stamp" 2>/dev/null && grep -qxF "cpu=$WANT" "$QM.stamp" \
            || { echo "osab-run: QEMU 축 마스터 $QM 가 없거나 낡았다 (기본 마스터 · 호스트 CPU 와 안 맞음) — tools/winbench/osab/mk-qmaster.sh 로 만들라" >&2; exit 2; }
    fi
    if [ "${OSAB_WARM:-1}" = 1 ]; then   # §cold-img — 우리 축과 같게
        rm -f "$QD/c.img"; dd if="${QM:-$MASTER}" of="$QD/c.img" bs=4M iflag=direct conv=sparse status=none || exit 2; chmod u+w "$QD/c.img"
        python3 -I tools/winbench/osab/imgwarm.py "$QD/c.img" "$SD" > "$OUT/warm.txt"
    else
        cp --sparse=always "${QM:-$MASTER}" "$QD/c.img"; chmod u+w "$QD/c.img"
    fi
    rm -f "$QD/qmp.sock"
    T0=$(date +%s.%N)
    "$QEMU" "${QFW[@]}" $QACC -machine pc${OSAB_QMACH:-} -cpu $QCPU -smp 1 \
        -drive file="$QD/c.img",format=raw,if=none,id=c,$DC \
        -drive file="$SD",format=raw,if=none,id=s,$DC "${QD2[@]}" "${QX[@]}" \
        ${OSAB_QEXTRA:-} -rtc $QRTC -display none -qmp unix:"$QD/qmp.sock",server=on,wait=off -name osab \
        > "$OUT/qemu.log" 2>&1 & QPID=$!
    for _ in $(seq 1 50); do [ -S "$QD/qmp.sock" ] && break; sleep 0.1; done
    [ -n "${OSAB_NOPIN:-}" ] && echo "[pin-emu] OSAB_NOPIN — 묶지 않음" > "$OUT/pin.log" || tools/pin-emu.sh "$QPID" $(tools/qmpc.py "$QD/qmp.sock" vcpu-tids) > "$OUT/pin.log" 2>&1
    echo "$("$QEMU" --version | head -1) · $QACC · -machine pc${OSAB_QMACH:-} · -cpu $QCPU · $DC · ${QD2[*]} ${QX[*]} · rtc $QRTC · C 마스터 ${QM:-$MASTER}$( [ -f "${QM:-x}.stamp" ] && echo " ($(tr '\n' ' ' < "$QM.stamp"))")" >> "$OUT/pin.log"
    ;;
dbx)
    # DOSBox-X 축 (12-14 · Win98 만) — DOS 축의 DOSBox 처럼 «성능 고점» 참조 (dynamic_x86 · cycles=max) · 설정 dbx/w98.conf.in.
    #   ★칩셋·카드가 다르다 (DOSBox-X = S3 Trio64 · DOSBox-X IDE · ISA PnP) → 마스터 = DOSBox-X 에서 처음부터 설치한 것
    #   (기본 마스터를 옮겨 띄우면 DOSBox-X 가 무작위 segfault · 만든 법 dbx/README.md · 표 = DOSBox-X 판).
    #   자기 Xvfb 안에서 돈다 (사용자 화면을 안 건드린다).
    #   소리 = 호스트 스피커 (12-11 · OSAB_DBX_AUDIO=dummy 면 끔 — 측정 조건 가르기용으로만).
    DBX=${OSAB_DBX_BIN:-$(tools/osa-tool.sh dosbox-x)} && [ -n "$DBX" ] || exit 2
    DBXV=$(tools/osa-tool.sh --version dosbox-x)
    DM=${OSAB_DBXMASTER:-}
    if [ -z "$DM" ]; then
        DM=$MASTER
        [ -f "$DM" ] && grep -qxF "dosbox-x=$DBXV" "$DM.stamp" 2>/dev/null \
            || { echo "osab-run: DOSBox-X 축 마스터 $DM 가 없거나 DOSBox-X 판과 안 맞음 — 만든 법은 tools/winbench/osab/dbx/README 참고" >&2; exit 2; }
    fi
    QD=$B/dbxrun; mkdir -p "$QD"; rm -f "$QD"/cur.*
    cp --sparse=always "$DM" "$QD/c.img"; chmod u+w "$QD/c.img"
    # OSAB_DBX_SET="키=값;키=값" — 설정 틀의 같은 키 줄을 바꾼다 (가르기용 · 예: "core=normal;cputype=pentium_mmx")
    DBMACH=$(cfg dosbox-machine dosbox-x "$INI") || exit 2
    sed -e "s#@MACHINE@#${DBMACH//$'\n'/\\n}#" -e "s#@C@#$ROOT/$QD/c.img#" -e "s#@S@#$ROOT/$SD#" tools/winbench/osab/dbx/$OS.conf.in > "$QD/run.conf"
    IFS=';' read -ra KV <<< "${OSAB_DBX_SET:-}"
    for kv in "${KV[@]}"; do [ -n "$kv" ] || continue
        grep -q "^${kv%%=*}  *=" "$QD/run.conf" || { echo "osab-run: OSAB_DBX_SET 의 ${kv%%=*} 가 설정 틀에 없다" >&2; exit 2; }
        sed -i "s#^${kv%%=*}  *=.*#${kv%%=*} = ${kv#*=}#" "$QD/run.conf"; done
    [ -n "${OSAB_DBX_SET:-}" ] && echo "설정 바꿈: $OSAB_DBX_SET" >> "$OUT/pin.log"
    DBDISP=:$(( 250 + RANDOM % 50 ))      # bench-app 의 DOSBox (:200~249) · 86run (:99~160) 과 안 겹치게
    Xvfb "$DBDISP" -screen 0 1600x1200x24 -nolisten tcp >/dev/null 2>&1 & XVFB=$!
    sleep 1
    T0=$(date +%s.%N)
    # snap 은 숨김 디렉터리·/tmp 를 못 읽는다 — 설정·이미지 모두 프로젝트 아래 절대 경로
    DISPLAY=$DBDISP SDL_AUDIODRIVER=${OSAB_DBX_AUDIO:-pulseaudio} setsid "$DBX" -nopromptfolder -defaultdir "$ROOT/$QD" -fastlaunch \
        -conf "$ROOT/$QD/run.conf" > "$OUT/dosbox.log" 2>&1 &
    # snap 래퍼는 실제 dosbox-x 와 PID 가 다르다 — 이 설정 파일을 연 dosbox-x 를 찾는다
    QPID=""; for _ in $(seq 1 50); do
        for p in $(pgrep -x dosbox-x); do tr '\0' ' ' < /proc/$p/cmdline 2>/dev/null | grep -qF "$ROOT/$QD/run.conf" && QPID=$p; done
        [ -n "$QPID" ] && break; sleep 0.1; done
    [ -n "$QPID" ] || { echo "osab-run: dosbox-x 가 안 떴다 — $OUT/dosbox.log" >&2; kill $XVFB 2>/dev/null; exit 2; }
    # 묶기: DOSBox-X 는 메인 스레드가 게스트를 돌린다.  늦게 생기는 스레드 (오디오 등) 는 만든 스레드의 코어를 물려받으므로
    #   (pin-emu 머리말) 첫 표식에서 한 번 더 묶는다 (아래 감시 루프).
    sleep 2
    [ -n "${OSAB_NOPIN:-}" ] && echo "[pin-emu] OSAB_NOPIN — 묶지 않음" > "$OUT/pin.log" || tools/pin-emu.sh "$QPID" "$QPID" > "$OUT/pin.log" 2>&1
    echo "DOSBox-X $DBXV · 설정 dbx/$OS.conf.in · 소리 ${OSAB_DBX_AUDIO:-pulseaudio} · C 마스터 $DM$( [ -f "$DM.stamp" ] && echo " ($(tr '\n' ' ' < "$DM.stamp"))")" >> "$OUT/pin.log"
    ;;
*) echo "osab-run: 모르는 축 $AX" >&2; exit 2 ;;
esac

# ── 멈춤 표본 (12-14): 판이 한도를 넘거나 (TIMEOUT) OSAB_HANG_S 를 넘으면 «끄기 전에» 게스트 상태를 남긴다 → <out>/hang/ ──
#   우리 축: 화면 · 디버그 콘솔 regs 6 번 (사이마다 게스트를 1.5 s 돌려 고리의 여러 자리) · 디버그 스냅샷 (SNAPDBG.BIN) · 그때까지 VMM 로그.
#   QEMU 축: 화면 · info registers 3 번 · 명령 · PIC · LAPIC.
#   ★왜: 12-13 Win98 JIT r1 이 복사 뒤 한 시간 멈췄는데 아무 증거 없이 꺼져 재현 35 판에도 안 잡혔다.
hang_sample() {
    local h="$OUT/hang"; mkdir -p "$h"; echo "$(date '+%F %T') 표본 ($1 · ${el%.*} s)" > "$h/why.txt"
    shot "$h/screen.png"
    case "$AX" in
    ours@*)
        local L=/tmp/osa-run/default/log L0; L0=$(wc -l < "$L")
        for k in 1 2 3 4 5 6; do tools/prun.sh open >/dev/null 2>&1; sleep 0.5; tools/prun.sh cmd "regs" >/dev/null 2>&1; sleep 0.5; tools/prun.sh cont >/dev/null 2>&1; sleep 1.5; done
        rm -f "$RUND/SNAPSHOT/SNAPDBG.BIN"
        tools/prun.sh open >/dev/null 2>&1; sleep 0.5; tools/prun.sh cmd "snap" >/dev/null 2>&1
        for _ in $(seq 1 60); do [ -s "$RUND/SNAPSHOT/SNAPDBG.BIN" ] && break; sleep 1; done; sleep 2
        tools/prun.sh cont >/dev/null 2>&1; sleep 1
        tail -n +"$L0" "$L" > "$h/console.log"; cp "$L" "$h/vmm-at-hang.log"
        cp "$RUND/SNAPSHOT/SNAPDBG.BIN" "$h/" 2>/dev/null ;;
    q*)
        for hc in 'info registers' 'info registers' 'info registers' 'x/16i $eip' 'info pic' 'info lapic'; do echo "## $hc" >> "$h/qemu-state.txt"
            tools/qmpc.py "$QD/qmp.sock" human-monitor-command "{\"command-line\":\"$hc\"}" 2>&1 | python3 -c 'import json,sys; r=json.load(sys.stdin); print(r if isinstance(r,str) else r.get("return",r))' >> "$h/qemu-state.txt" 2>&1
            sleep 1; done ;;
    esac
    echo "[osab-run] 멈춤 표본 → $h" >&2
}

# ── 감시: 1 초마다 화면 → 표식 · 30 초마다 저장 ──
M1=""; M2=""; n=0; VERDICT=""
while :; do
    el=$(echo "$(date +%s.%N) - $T0" | bc)
    alive || { VERDICT=OFF
               # 우리 축: VM 이 없어진 게 «게스트 전원 끔» 인지 — 아니면 VMM 이 스스로 나갔다 (기한 · 충돌) — 그건 OFF 가 아니다 (12-14)
               case "$AX" in ours@*) /bin/grep -aq '\[power\] guest soft-off' /tmp/osa-run/default/log 2>/dev/null || VERDICT="VMM-EXIT(게스트가 끄지 않음)" ;; esac
               break; }
    if [ -n "$M2" ] && [ -n "${FORCE_AFTER_END:-}" ] && [ "$(echo "$(date +%s.%N) - $M2 > $FORCE_AFTER_END" | bc)" = 1 ]; then
        VERDICT="OFF-forced(끝 표식 +${FORCE_AFTER_END}s)"; break; fi
    if [ "$(echo "$el > $LIMIT" | bc)" = 1 ]; then VERDICT="TIMEOUT ${LIMIT}s"; [ -d "$OUT/hang" ] || hang_sample TIMEOUT; break; fi
    if [ -n "${OSAB_HANG_S:-}" ] && [ ! -d "$OUT/hang" ] && [ -z "$M2" ] && [ "$(echo "$el > $OSAB_HANG_S" | bc)" = 1 ]; then hang_sample "OSAB_HANG_S=$OSAB_HANG_S"; fi
    ts=$(date +%s.%N)
    if shot "$QD/cur.png"; then
        c=$(python3 -c "
from PIL import Image
im=Image.open('$QD/cur.png').convert('RGB'); w,h=im.size
px=[im.getpixel((x,y)) for x,y in ((w//4,h//4),(w//2,h//2),(3*w//4,3*h//4),(w//4,3*h//4))]
near=lambda p,q: all(abs(a-b)<=12 for a,b in zip(p,q))   # 16 bpp 화면은 ff00ff 가 (248,0,248) 로 온다
print('M' if all(near(p,(255,0,255)) for p in px) else 'C' if all(near(p,(0,255,255)) for p in px) else '-')" 2>/dev/null)
        if [ "$c" = M ] && [ -z "$M1" ]; then M1=$ts
            [ "$AX" = dbx ] && [ -z "${OSAB_NOPIN:-}" ] && { echo "── 첫 표식에서 다시 묶음"; tools/pin-emu.sh "$QPID" "$QPID"; } >> "$OUT/pin.log" 2>&1
            # OSAB_COLD=1 — 첫 표식에서 게스트 C 이미지를 호스트 페이지 캐시에서 비운다 (찬 캐시 «첫 실행» · 축마다 같은 조건 · root 불필요)
            if [ "${OSAB_COLD:-0}" = 1 ]; then
                case "$AX" in ours@*) CI=$RUND/disks/C.IMG ;; *) CI=$QD/c.img ;; esac
                python3 -c "
import os,sys; fd=os.open(sys.argv[1],os.O_RDONLY); os.fsync(fd); os.posix_fadvise(fd,0,0,os.POSIX_FADV_DONTNEED); os.close(fd)" "$CI" \
                    && echo "cold: $CI $(date +%T.%N)" >> "$OUT/pin.log"
            fi
        fi
        [ "$c" = C ] && [ -z "$M2" ] && M2=$ts
        if [ $((n % 30)) = 0 ]; then cp "$QD/cur.png" "$OUT/shots/$(printf %05d "$((10#0${el%.*}))").png"; fi
    fi
    n=$((n + 1))
    sleep 0.7
done
TEND=$(date +%s.%N)
case "$AX" in
    ours@*) cp /tmp/osa-run/default/log "$OUT/vmm.log" 2>/dev/null; tools/prun.sh stop >/dev/null 2>&1
            CIMG=$RUND/disks/C.IMG; SIMG=$RUND/disks/S.IMG ;;
    q*)     tools/qmpc.py "$QD/qmp.sock" quit >/dev/null 2>&1; sleep 1; kill -9 "$QPID" 2>/dev/null
            CIMG=$QD/c.img; SIMG=$SD ;;
    dbx)    # SIGTERM 은 확인 창을 띄우고 디스크를 쥔다 — 게스트가 스스로 끄지 않았으면 -9
            kill -9 "$QPID" 2>/dev/null; sleep 0.5; kill "$XVFB" 2>/dev/null
            CIMG=$QD/c.img; SIMG=$SD ;;
esac
# ── 수거 ──
for f in OUT.TXT CPU.CSV 7ZB.TXT QPC.TXT CMDPROBE.TXT PROC.TXT; do mcopy -n -i "$SIMG@@32256" "::/OSAB/$f" "$OUT/$f" 2>/dev/null; done
if [ "$OS" = xp ]; then
    dd if="$CIMG" of="$QD/p1.ntfs" bs=4M iflag=skip_bytes skip=32256 conv=sparse status=none
    ntfscat -f "$QD/p1.ntfs" /BENCH/Q2/baseq2/qconsole.log > "$OUT/qconsole.log" 2>/dev/null
    rm -f "$QD/p1.ntfs"
else
    mcopy -n -i "$CIMG@@32256" ::/BENCH/Q2/baseq2/qconsole.log "$OUT/qconsole.log" 2>/dev/null
fi
{
    echo "axis=$AX os=$OS verdict=$VERDICT host_total=$(echo "$TEND - $T0" | bc | cut -c1-8)s"
    g1=$(sed -n 's/^marker ff00ff shown=\([0-9.]*\).*/\1/p' "$OUT/OUT.TXT" 2>/dev/null | head -1)
    g2=$(sed -n 's/^marker 00ffff shown=\([0-9.]*\).*/\1/p' "$OUT/OUT.TXT" 2>/dev/null | head -1)
    if [ -n "$M1" ] && [ -n "$M2" ] && [ -n "$g1" ] && [ -n "$g2" ]; then
        python3 -c "
g=($g2-$g1)/1000; h=$M2-$M1
print(f'clock guest={g:.2f}s host={h:.2f}s ratio(host/guest)={h/g:.4f} (host side ±0.7 s sampling)')"
    else
        echo "clock n/a (M1=$M1 M2=$M2 g1=$g1 g2=$g2)"
    fi
    echo "boot_to_osab_host=$( [ -n "$M1" ] && echo "$M1 - $T0" | bc | cut -c1-7 )s (호스트: 기동 → 첫 표식 · 시나리오의 앞 sleep 포함)"
} > "$OUT/clock.txt"
cat "$OUT/clock.txt"
