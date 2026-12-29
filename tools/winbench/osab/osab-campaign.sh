#!/bin/bash
# tools/winbench/osab/osab-campaign.sh <os> <시나리오.txt> <결과 루트> <판 수> [축...]
#   osab-run.sh 를 «판 번호 → 축» 순서로 차례로 돌린다 (r1 의 모든 축, r2 의 모든 축 …) — 시간에 따른 호스트 흔들림이
#   한 축에 몰리지 않게.  한 번에 VM 하나.  끝나면 osab-sum.py 표 → <결과 루트>/table.md.
#   축 기본 = ours@HV_ONLY ours@HYBRID ours@JIT_ONLY qkvm qtcg (dbx = DOSBox-X · w98·w95 · 넘겨야 돈다).  한도: HV·KVM 1800 s · JIT·TCG·dbx 5400 s.
#   ★안전장치 (12-14 · tools/bench-guard.sh): 사전 점검 · 판마다 검사 (남은 에뮬레이터 · 판정 OFF · 시계 비율 ·
#     OSAB_BASELINE=<예전 캠페인 폴더> 이면 고른 단계만 중앙값 ±OSAB_BASE_TOL (기본 0.30)) — 걸린 판은 _failed/ 로 옮기고
#     BENCH_RETRY (기본 2) 번 다시 잰다 · 그래도 실패면 적고 계속 · 캠페인 멈춤 (경보 · 종료 코드 3) 은 계통 고장일 때만.
#   이어 돌리기: 판정 OFF 로 끝난 판만 건너뛴다 (실패한 판은 다시 돈다).
set -u
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"; cd "$ROOT" || exit 2
OS=$1; SCEN=$2; RES=$3; N=$4; shift 4
AXES=("$@"); [ ${#AXES[@]} = 0 ] && AXES=(ours@HV_ONLY ours@HYBRID ours@JIT_ONLY qkvm qtcg)
mkdir -p "$RES"
. tools/bench-guard.sh; guard_init "$RES"; guard_preflight win "${AXES[@]}"
{
    echo "# 캠페인 $(date -Is) · os=$OS · 시나리오=$SCEN · 판=$N · 축=${AXES[*]}"
    echo "host: $(uname -r) · $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2) · governor $(guard_governors)"
    echo "cmdline: $(cat /proc/cmdline)"
    echo "kvm-vmm: $(git rev-parse --short HEAD) $(git status --short src | wc -l) 바뀐 src 파일 · $(stat -c %y build/kvm-vmm)"
    echo "qemu: $(tools/osa-tool.sh --version qemu)"
    case "$OS" in xp) MS=build/xpbench/xp-master.sha16 ;; w98) MS=build/w98bench/w98-master.sha16 ;; w98v) MS=build/w98bench/w98v-master.sha16 ;; w95) MS=build/w95bench/w95-master.sha16 ;; esac
    echo "master: $(cat "$MS" 2>/dev/null) (sha256 앞 16)"
    case " ${AXES[*]} " in *" dbx "*) echo "dosbox-x: $(tools/osa-tool.sh --version dosbox-x) · 마스터 $(sha256sum build/${OS%v}bench/$OS-master-dbx.img 2>/dev/null | cut -c1-16)" ;; esac
} >> "$RES/env.txt"   # 이어 돌리기면 뒤에 덧붙인다
cp "$SCEN" "$RES/scenario.txt"
tools/bench-share.py stamp "$RES"
# 측정 바이너리를 캠페인 폴더에 고정 (osab-run 이 쓴다) — 도중의 src 변경 · prun 자동 빌드가 판 사이에 섞이지 않게.
[ -x "$RES/kvm-vmm" ] || { make --no-print-directory pivot >/dev/null 2>&1 && cp build/kvm-vmm "$RES/kvm-vmm"; }
echo "kvm-vmm 고정: $RES/kvm-vmm $(sha256sum "$RES/kvm-vmm" 2>/dev/null | cut -c1-16)" >> "$RES/env.txt"
for r in $(seq 1 "$N"); do
    for ax in "${AXES[@]}"; do
        d="$RES/${ax/@/-}/r$r"
        grep -q "verdict=OFF" "$d/clock.txt" 2>/dev/null && continue   # 이어 돌리기 (정상으로 끝난 판만)
        case "$ax" in *JIT*|qtcg|dbx) lim=5400 ;; *) lim=1800 ;; esac
        ok=0
        for try in $(seq 0 "${BENCH_RETRY:-2}"); do
            rm -rf "$d"; mkdir -p "$d"
            echo "[$(date +%T)] $ax r$r 시작$([ "$try" -gt 0 ] && echo " (다시 재기 $try)")" >> "$RES/progress.log"
            tools/winbench/osab/osab-run.sh "$ax" "$OS" "$SCEN" "$d" "$lim" > "$d/run.log" 2>&1
            echo "[$(date +%T)] $ax r$r 끝: $(head -2 "$d/clock.txt" 2>/dev/null | tr '\n' ' ')" >> "$RES/progress.log"
            BASE=(); [ -n "${OSAB_BASELINE:-}" ] && BASE=(--base "$OSAB_BASELINE" --axis "${ax/@/-}" --tol "${OSAB_BASE_TOL:-0.30}")
            if guard_check "$ax r$r" tools/bench-run-check.py win "$d" "${BASE[@]}" >> "$RES/progress.log"; then ok=1; break; fi
            guard_keep "${ax/@/-} r$r try$try" "$d"
        done
        [ $ok = 1 ] || guard_gave_up "$ax r$r" 2>> "$RES/progress.log"
    done
done
python3 tools/winbench/osab/osab-sum.py "$RES" > "$RES/table.md"
[ "${BENCH_SHARE:-1}" = 0 ] || tools/bench-share.py record "$RES"   # 다른 PC 와 나눠 볼 기록 (docs/bench · 커밋은 따로)
echo "[$(date +%T)] 캠페인 끝" >> "$RES/progress.log"
