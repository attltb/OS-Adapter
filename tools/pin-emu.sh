#!/bin/bash
# tools/pin-emu.sh <pid> <실행 스레드 tid...> — 대조 축 (QEMU · DOSBox) 을 우리 VMM 과 같은 꼴로 코어에 묶는다.
#
#   우리 VMM (cpu_pin.c §vcpu-isol): vCPU 스레드 = 격리 코어 (isolated ∪ nohz_full) · 나머지 스레드 = 하우스키핑 코어.
#   여기서도 같게: 게스트를 실행하는 스레드 (QEMU vCPU · DOSBox 메인) 만 격리 코어, 나머지 (I/O · 오디오 · 화면) 는 하우스키핑.
#   프로세스 통째로 격리 코어에 묶지 않는다 — 그러면 대조 축의 보조 스레드가 한 코어를 나눠 써 거꾸로 불리해진다.
#   격리 코어가 없으면 아무것도 안 한다.  묶은 뒤 스레드별 (tid 이름 코어 목록) 을 찍는다 — 판 기록용.
#   PIN_WATCH=1: 프로세스가 끝날 때까지 0.5 s 마다 «나중에 생긴 스레드» 도 하우스키핑으로 옮긴다 (끝에 요약 한 줄).
#   ★왜 (12-14): 리눅스에서 새 스레드는 «만든 스레드» 의 코어 목록을 물려받는다.  DOSBox 는 메인 (= 격리 코어) 이 렌더 (llvmpipe ×3) ·
#     오디오 · 타이머 스레드를 만든다 — 묶는 순간 (기동 1 s 뒤) 아직 없던 스레드는 전부 격리 코어에 같이 앉아 메인과 한 코어를 나눴다.
#     12-13 캠페인 DOSBox 판 대부분이 그랬고 Heretic 220 → 315 realtics (−30 %).  12-09 는 기동이 빨라 (소리 없음) 다 잡혔다.
set -u
PID=$1; shift
ISO=$(cat /sys/devices/system/cpu/nohz_full 2>/dev/null); [ -n "$ISO" ] && [ "$ISO" != "(null)" ] || ISO=$(cat /sys/devices/system/cpu/isolated 2>/dev/null)
[ -n "$ISO" ] || { echo "[pin-emu] 격리 코어 없음 — 묶지 않음"; exit 0; }
ISO=${ISO%%,*}; ISO=${ISO%%-*}
HK=$(python3 -c "import os; print(','.join(str(c) for c in range(os.cpu_count()) if c != $ISO))")
for t in /proc/$PID/task/*; do taskset -p -c "$HK" "${t##*/}" >/dev/null 2>&1; done
for t in "$@"; do taskset -p -c "$ISO" "$t" >/dev/null 2>&1 || echo "[pin-emu] tid $t 를 코어 $ISO 에 못 묶음"; done
for t in /proc/$PID/task/*; do
    echo "[pin-emu] tid ${t##*/} $(cat "$t/comm") → $(taskset -p -c "${t##*/}" 2>/dev/null | sed 's/.*: //')"
done
if [ "${PIN_WATCH:-0}" = 1 ]; then
    declare -A SEEN; for t in /proc/$PID/task/*; do SEEN[${t##*/}]=1; done
    EXEC=" $* "; LATE=0
    while kill -0 "$PID" 2>/dev/null; do
        for t in /proc/$PID/task/*; do
            tid=${t##*/}; [ -n "${SEEN[$tid]:-}" ] && continue; SEEN[$tid]=1
            [[ "$EXEC" == *" $tid "* ]] && continue
            taskset -p -c "$HK" "$tid" >/dev/null 2>&1 && { LATE=$((LATE+1)); echo "[pin-emu] 늦은 tid $tid $(cat "$t/comm" 2>/dev/null) → $HK"; }
        done
        sleep 0.5
    done
    echo "[pin-emu] 감시 끝 · 늦은 스레드 ${LATE} 개를 코어 $HK 로 옮김 · 스레드 ${#SEEN[@]} 개 본 것"
fi
