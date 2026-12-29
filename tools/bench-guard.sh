#!/bin/bash
# bench-guard.sh — 긴 대조 캠페인 (tools/bench-suite.sh · tools/winbench/osab/osab-campaign.sh) 의 안전장치.  Source this.
#
#   guard_init <결과 폴더>                 STOPPED.txt 를 지우고 시작
#   guard_preflight <dos|win> <축...>      띄우기 «전» 확인 — 실패면 guard_stop
#   guard_check <설명> <검사 명령...>      판 하나 끝난 뒤: 남은 에뮬레이터 (있으면 캠페인이 띄운 것만 끈다) · bench-run-check.py
#                                          → 0 = 좋은 판 · 1 = 이 판은 버리고 다시 잰다 (부른 쪽이 증거를 _failed/ 로 옮기고 다시 돈다)
#   guard_gave_up <설명>                   BENCH_RETRY (기본 2) 번 다시 재도 실패 — _failed/FAILED.txt 에 적고 다음 판으로 «계속».
#                                          단 서로 다른 판이 BENCH_MAX_FAIL_RUN (기본 3) 개 잇달아 포기되면 계통 고장 → guard_stop
#   guard_stop <이유>                      <결과>/STOPPED.txt · 큰 경보 · exit 3 (부른 체인도 멈추게 종료 코드 3)
#   ★12-14 사용자: «중단되면 확실히 멈추고 다시 잴 수 있게 · 전체 흐름은 끊기지 않게».  그래서 판 하나의 실패는 그 판만 다시 재고,
#     캠페인을 멈추는 것은 (1) 사전 점검 실패 (2) 캠페인이 띄우지 않은 에뮬레이터 · 끌 수 없는 에뮬레이터 (3) 잇단 포기 뿐이다.
#
# ★왜 (12-13 → 12-14 밤): 판 하나가 xkey 빌드 실패로 DOSBox 를 남긴 채 빠져나갔고, 캠페인은 아무 검사 없이 4 시간을 더 돌았다 —
#   남은 DOSBox 6 개가 격리 코어 3 을 나눠 써 QEMU 숫자는 절반이 되고 (판정은 OK) 우리 판은 osa-busy 막이에 걸려 하나도 못 떴다.
#   그래서: 시작 전에 축마다 필요한 것을 확인하고, 판마다 확인해 이상하면 «계속 가지 말고» 멈추고 알린다.
# 노브: BENCH_ALERT=0 (경보 소리 끔 — 기본은 ~/.local/share/claude-alert/ring.sh alarm) ·
#       BENCH_GUARD=0 (안전장치 전부 끔 — 일부러 겹쳐 돌릴 때만, 이유를 말하고).
GUARD_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
. "$GUARD_ROOT/tools/osa-busy.sh"

guard_init() { GUARD_OUT=$1; mkdir -p "$GUARD_OUT"; rm -f "$GUARD_OUT/STOPPED.txt"; GUARD_T0=$(date +%s); GUARD_GIVEUPS=0; }

guard_stop() {
    local why=$1
    { echo "멈춤 $(date '+%F %T')"; echo "$why"; } > "${GUARD_OUT:-.}/STOPPED.txt"
    echo "[guard] ★캠페인 멈춤: $why" >&2
    if [ "${BENCH_ALERT:-1}" != 0 ] && [ -x "$HOME/.local/share/claude-alert/ring.sh" ]; then
        "$HOME/.local/share/claude-alert/ring.sh" alarm >/dev/null 2>&1
    fi
    exit 3
}

# 남은 에뮬레이터 (판이 끝났는데 살아 있는 kvm-vmm · qemu · 86Box · dosbox).  10 s 기다려 준 뒤에도 있으면:
#   캠페인 시작 «뒤» 에 뜬 것 (= 우리 판이 남긴 것 · 사전 점검이 시작 때 0 개를 확인했다) 만 끄고 이 판은 실패로 친다.
#   캠페인 전부터 있던 것 · 끈 뒤에도 남는 것은 손대지 않고 캠페인을 멈춘다 (뒤 판을 모두 오염시키니까).
guard_leftovers() {
    local list i pid et age n=0
    for i in $(seq 1 20); do list=$(osa_busy_list); [ -z "$list" ] && return 0; sleep 0.5; done
    { echo "== $(date '+%F %T') ${GUARD_WHAT:-}"; echo "$list"; } >> "${GUARD_OUT:-.}/leftovers.txt"
    age=$(( $(date +%s) - ${GUARD_T0:-0} ))
    for pid in $(echo "$list" | sed -n 's/^ *pid=\([0-9]*\) .*/\1/p'); do
        et=$(ps -o etimes= -p "$pid" 2>/dev/null | tr -d ' '); [ -n "$et" ] || continue
        [ "$et" -lt "$age" ] || guard_stop "캠페인 전부터 있던 에뮬레이터가 보인다 — 손대지 않음 (${GUARD_OUT}/leftovers.txt):
$list"
        if [ "$(cat /proc/$pid/comm 2>/dev/null)" = kvm-vmm ]; then "$GUARD_ROOT/tools/prun.sh" stop >/dev/null 2>&1; else kill "$pid" 2>/dev/null; fi
        n=$((n+1))
    done
    for i in $(seq 1 20); do [ -z "$(osa_busy_list)" ] && break; sleep 0.5; done
    for pid in $(osa_busy_list | sed -n 's/^ *pid=\([0-9]*\) .*/\1/p'); do
        et=$(ps -o etimes= -p "$pid" 2>/dev/null | tr -d ' '); [ -n "$et" ] && [ "$et" -lt "$age" ] && kill -9 "$pid" 2>/dev/null
    done
    sleep 1
    list=$(osa_busy_list); [ -n "$list" ] && guard_stop "남은 에뮬레이터를 끄지 못했다 (${GUARD_OUT}/leftovers.txt):
$list"
    echo "남은 에뮬레이터 ${n} 개를 껐다 (이 판은 버림)"
    return 1
}

# 측정 코어 = 에뮬 실행 스레드가 묶이는 격리 코어 (tools/pin-emu.sh · cpu_pin.c §vcpu-isol 와 같은 규칙: nohz_full · 없으면 isolated).
# 12-16: 예전엔 코어 3 을 박아 두어, 측정 코어가 7 · 15 인 새 PC 에서 사전 점검이 늘 실패했다.  격리 코어가 없으면 코어 3 (옛 PC 기본).
guard_emu_cores() {
    local iso; iso=$(cat /sys/devices/system/cpu/nohz_full 2>/dev/null)
    [ -n "$iso" ] && [ "$iso" != "(null)" ] || iso=$(cat /sys/devices/system/cpu/isolated 2>/dev/null)
    [ -n "$iso" ] || iso=3
    local part a b; for part in ${iso//,/ }; do
        a=${part%-*}; b=${part#*-}; seq "$a" "$b"
    done
}
# «코어 7 performance · 코어 15 performance» — 캠페인 기록 (env.txt) 용
guard_governors() {
    local c out=(); for c in $(guard_emu_cores); do
        out+=("코어 $c $(cat /sys/devices/system/cpu/cpu$c/cpufreq/scaling_governor 2>/dev/null || echo '?')")
    done
    local IFS='·'; echo "${out[*]}"
}

guard_preflight() {
    [ "${BENCH_GUARD:-1}" = 0 ] && return 0
    local kind=$1; shift; local ax tool miss=()
    cd "$GUARD_ROOT" || exit 2
    local busy; busy=$(osa_busy_list); [ -n "$busy" ] && miss+=("이미 도는 에뮬레이터:
$busy")
    local c; for c in $(guard_emu_cores); do
        [ "$(cat /sys/devices/system/cpu/cpu$c/cpufreq/scaling_governor 2>/dev/null)" = performance ] || miss+=("코어 $c governor ≠ performance")
    done
    local free; free=$(df -BG --output=avail "$GUARD_ROOT/build" | tail -1 | tr -dc 0-9); [ "${free:-0}" -ge 10 ] || miss+=("build 디스크 여유 ${free} GB < 10 GB")
    for ax in "$@"; do
        case "${ax%%@*}" in
        ours) [ -x "${OSA_VMM:-build/kvm-vmm}" ] || miss+=("우리 바이너리 없음 (${OSA_VMM:-build/kvm-vmm})") ;;
        qkvm|qtcg) tool=$(tools/osa-tool.sh qemu 11.1 2>&1) || miss+=("$tool") ;;
        dbx) [ -n "${OSAB_DBX_BIN:-}" ] || tool=$(tools/osa-tool.sh dosbox-x 2>&1) || miss+=("$tool") ;;
        dosbox|86box)
            command -v Xvfb >/dev/null || miss+=("Xvfb 없음")
            command -v xdotool >/dev/null || miss+=("xdotool 없음")
            tool=$(tools/osa-tool.sh "${ax%%@*}" 2>&1) || miss+=("$tool")
            # bench-app 이 키 누름 · DOSBox 화면 찍기에 쓰는 build/xkey — 여기서 미리 빌드해 본다
            if ! { [ -x build/xkey ] && [ build/xkey -nt tools/xkey.c ]; }; then
                gcc -O2 -o build/xkey tools/xkey.c -lX11 -lXtst 2>/dev/null || miss+=("xkey 빌드 실패 — libxtst-dev 필요 (sudo apt install -y libxtst-dev)")
            fi ;;
        esac
    done
    # 게스트 디스크 이미지 (12-16: data 볼륨이 마운트 안 된 채 시작해 판마다 실패했다 — 첫 판 전에 여기서 잡는다)
    local ini="" img m
    case "$kind:${OS:-}" in
    dos:*) ini=${BENCH_INI:-experiments/ini/msdoskr/trio64/bench.ini} ;;
    win:xp) ini=experiments/ini/p4/xb-xp.ini; case " $* " in *" qkvm"*) [ -r build/xpbench/xp-master-qkvm.img ] || miss+=("QEMU-KVM 용 XP 마스터 없음 — tools/winbench/osab/mk-qmaster.sh") ;; esac ;;
    win:w98|win:w98v) ini=experiments/ini/win98/xb-$OS.ini ;;
    win:w95) ini=experiments/ini/win95/xb-w95.ini ;;
    esac
    if [ -n "$ini" ] && [ ! -f "$ini" ]; then miss+=("ini 없음: $ini")
    elif [ -n "$ini" ]; then
        while read -r img; do
            case "$img" in */scen-run.img) continue ;; esac      # 판마다 새로 만든다
            [ -r "$img" ] && [ -s "$img" ] && continue
            m=$(readlink -m "$img"); case "$m" in
            /media/*) m=$(echo "$m" | cut -d/ -f1-4); mountpoint -q "$m" || img="$img — 볼륨 $m 이 마운트되지 않았다 (파일 관리자에서 열거나 udisksctl mount)" ;; esac
            miss+=("디스크 이미지를 못 읽음: $img")
        done < <(tools/config.py guest-images "$ini" | cut -f2 | grep -vxe -)
    fi
    if [ ${#miss[@]} -gt 0 ]; then
        local m; m=$(printf -- '- %s\n' "${miss[@]}")
        guard_stop "사전 점검 실패 (아무 판도 안 돌렸다):
$m"
    fi
    echo "[guard] 사전 점검 통과 (${kind} · 축 $*)"
}

guard_check() {
    [ "${BENCH_GUARD:-1}" = 0 ] && return 0
    GUARD_WHAT=$1; shift
    guard_leftovers || { echo "     [check] 다시 잰다 — 판이 끝난 뒤 에뮬레이터가 남았다 (${GUARD_OUT}/leftovers.txt)"; return 1; }   # ★부분 셸 금지 (guard_stop 의 exit 가 캠페인을 멈춰야 한다)
    local r; r=$("$@" 2>&1); local rc=$?
    echo "     [check] $r"
    [ $rc = 0 ] && { GUARD_GIVEUPS=0; return 0; }
    return 1
}

# 실패한 판의 증거를 <결과>/_failed/<설명>.<시도>/ 로 옮긴다 (이어 돌리기 · 표 · 기준값이 읽는 자리에서 빠지게).  guard_keep <설명> <파일 또는 폴더...>
guard_keep() {
    local what=$1; shift; local d="${GUARD_OUT:-.}/_failed/$(echo "$what" | tr -c 'A-Za-z0-9._@#-' '_' | sed 's/_*$//').$(date +%H%M%S)"
    mkdir -p "$d"; local f; for f in "$@"; do [ -e "$f" ] && mv "$f" "$d/"; done
}

guard_gave_up() {
    [ "${BENCH_GUARD:-1}" = 0 ] && return 0
    mkdir -p "${GUARD_OUT:-.}/_failed"
    echo "$(date '+%F %T') $1 — ${BENCH_RETRY:-2} 번 다시 재도 실패 · 건너뜀" >> "${GUARD_OUT:-.}/_failed/FAILED.txt"
    echo "[guard] $1 — 포기하고 다음 판으로 (${GUARD_OUT}/_failed/FAILED.txt)" >&2
    GUARD_GIVEUPS=$((GUARD_GIVEUPS+1))
    [ "$GUARD_GIVEUPS" -ge "${BENCH_MAX_FAIL_RUN:-3}" ] && guard_stop "서로 다른 판 ${GUARD_GIVEUPS} 개가 잇달아 다시 재도 실패 — 계통 고장으로 보고 멈춤 (${GUARD_OUT}/_failed/FAILED.txt)"
    return 0
}
