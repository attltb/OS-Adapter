#!/bin/bash
# osa-busy.sh — «다른 에뮬레이터가 이미 돌고 있나» 를 실행 «전» 에 막는다.  Source this.
#
#   . tools/osa-busy.sh
#   osa_busy_guard "prun start"      # 겹치면 목록을 찍고 return 1
#
# ★왜 도구가 막나 (2026-10-09): 확인용 prun 을 켜 둔 채 testcpu 캠페인을 겹쳐 띄워, 4 코어 호스트에서 두 VMM 이 코어를
#   다퉜다 — 페이서 판의 배율이 1.00 → 0.82 로 떨어졌고 사용자는 느려진 소리를 들었다.  «겹치지 마라» 는 메모리 규칙은
#   하던 일에 몰두한 순간에 안 지켜진다 — 그래서 실행을 띄우는 입구가 직접 본다.
#
# 대상 = 게스트를 돌리는 프로세스 이름(/proc/<pid>/comm — 패턴 grep 이 아니라 이름이라 이 스크립트 자신과 안 맞는다):
#   kvm-vmm (prun · make new · 캠페인) · qemu-system* (qrun · new-qemu) · 86Box (86run) · dosbox* (bench-app dosbox 축)
# 겹치는 것이 의도면 `OSA_ALLOW_OVERLAP=1` (이유를 사용자에게 말하고).

osa_busy_list() {
    local c n p
    for c in /proc/[0-9]*/comm; do
        read -r n <"$c" 2>/dev/null || continue
        case "$n" in
            kvm-vmm|qemu-system*|86Box|dosbox*)
                p=${c#/proc/}; p=${p%/comm}
                echo "  pid=$p $n — $(tr '\0' ' ' </proc/$p/cmdline 2>/dev/null | cut -c1-120)";;
        esac
    done
}

osa_busy_guard() {
    local what=${1:-실행} list
    [ "${OSA_ALLOW_OVERLAP:-0}" = 1 ] && return 0
    list=$(osa_busy_list)
    [ -z "$list" ] && return 0
    echo "[busy] $what 거부 — 다른 에뮬레이터가 돌고 있다 (코어를 다퉈 서로의 결과·체감을 망친다):" >&2
    echo "$list" >&2
    echo "[busy] 먼저 끄거나 (prun stop · 86run stop --name N), 의도한 겹침이면 OSA_ALLOW_OVERLAP=1" >&2
    return 1
}
