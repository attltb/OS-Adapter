#!/bin/bash
# tools/perfcase-round.sh — 성능 케이스 라운드 한 벌을 자동으로 (docs/cpu/DESIGN-PERF-CASES.md §6)
#
#   tools/perfcase-round.sh [-o 출력] [-n 시간판수] [-c 빈도판수] [-m "real pm32 pm32pg v86 pm32vcpi"] [시나리오...|*]
#
# 모드마다:  시간 판(우리 · DOSBox; v86·pm32vcpi 는 우리만 — DOSBox 대조군은 real·pm32pg) → 빈도 판(우리, JIT_STATS=fam…) →
#            검사(tools/perfcase-check.py) → 단계 풀이(tools/perfcase-solve.py --base …)
# 끝에 <출력>/README.md 에 모드별 검사·풀이를 모은다.
#
# ★성능 측정이다 — 시작 전에 호스트가 한가한지 확인하고(부하를 기록한다), 도는 동안 다른 prun 을 띄우지 마라
#   (prun 자리 `/tmp/osa-run/default` 는 하나다 — 겹치면 두 판이 서로를 망가뜨린다, 2026-09-28 실측).
# ★기본 커널(단계 1 — 기본 케이스를 확정하는 시나리오)은 아래 BASE.  새 커널을 더하면 그것이 기본 케이스만 쓰는지
#   보고 여기에 넣는다.  rep 앞의 cld · push ds/pop es 는 rep 한 번에 넣어 푼다(--drop): 늘 함께만 나온다.
# ★«블록 진입» 도 뺀다 — 지금 커널에서는 jcc·jmpr 와 한 짝으로만 움직여 pm32 에서 조건수 4e5 (그 비용은 분기가 떠안는다).
#   가르려면 블록 진입과 분기를 따로 움직이는 커널이 필요하다 (DESIGN-PERF-CASES §7 과제).
set -u
set -f   # ★시나리오 «*» 가 셸 글롭으로 파일 이름이 되지 않게 (2026-09-28: 4 시간짜리 라운드가 warm 만 돌았다)
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT" || exit 2
OUT=""; N=3; C=2; MODES="real pm32 pm32pg v86 pm32vcpi"
while getopts "o:n:c:m:" o; do case $o in o) OUT=$OPTARG;; n) N=$OPTARG;; c) C=$OPTARG;; m) MODES=$OPTARG;; *) exit 2;; esac; done
shift $((OPTIND - 1))
SCEN=${*:-*}
OUT=${OUT:-bench-results/$(date +%Y%m%d-%H%M)-perfround}
BASE=regmix16,regmix32,regu1,regu2,regu4,regu8,sum8,sum16,sum32,xsum16,count16,fill8,fill16,fill32,inc8,inc16,inc32,xor16,addcopy16,ldw1,ldw2,ldw8,lif,lcall,lnest4,lsw,lbig
HOLD=xor16,addcopy16,lnest4
mkdir -p "$OUT"
tools/prun.sh status 2>/dev/null | grep -q ALIVE && { echo "perfcase-round: prun 이 이미 돈다 — 겹치면 판이 망가진다" >&2; exit 2; }
{ echo "# perfcase-round $(date '+%F %T')"; echo "HEAD $(git rev-parse --short HEAD)$(git diff --quiet HEAD -- src tools/tests/perf || echo ' (+작업트리 변경)')"
  echo "모드: $MODES · 시간 판 $N · 빈도 판 $C · 시나리오: $SCEN"; echo "시작 부하: $(cut -d' ' -f1-3 /proc/loadavg)"; } > "$OUT/meta.txt"
cat "$OUT/meta.txt"

for M in $MODES; do
    D=$OUT/$M
    AX="ours dosbox"; case $M in v86|pm32vcpi|pm32vcpinf) AX=ours ;; esac
    # 시간 판은 -p (perf stat: 사이클·명령·ic_fw32) — 국면마다 op 캐시 상태가 남아 흔들림을 설명한다 (계수만, 시간에 무해)
    PERF_EVENTS=cycles,instructions,ic_fw32 tools/perfcase-run.sh -M "$M" -a "$AX" -n "$N" -p -o "$D/time" warm $SCEN 2>&1 | sed "s/^/[$M] /"
    [ "${PIPESTATUS[0]}" = 0 ] || { echo "perfcase-round: ✗ $M 시간 판 실패 — 멈춘다 ($D/time/FAILED)"; exit 3; }
    tools/perfcase-run.sh -M "$M" -m count -n "$C" -o "$D/count" warm $SCEN 2>&1 | sed "s/^/[$M] /"
    [ "${PIPESTATUS[0]}" = 0 ] || { echo "perfcase-round: ✗ $M 빈도 판 실패 — 멈춘다 ($D/count/FAILED)"; exit 3; }
    # DOSBox 가 못 만드는 조건의 대조군: v86 → 같은 .COM 의 리얼 모드 · pm32vcpi → pm32pg (둘 다 페이징 켜짐)
    CTL=""; case $M in v86) CTL=real ;; pm32vcpi) CTL=pm32pg ;; pm32vcpinf) CTL=pm32pgnf ;; esac
    [ -n "$CTL" ] && [ -d "$OUT/$CTL/time/dosbox" ] && ln -sfn "../../$CTL/time/dosbox" "$D/time/dosbox"
    python3 tools/perfcase-check.py "$D" --mode "$M" > "$D/check.md"; echo "[$M] 검사 rc=$?"
    python3 tools/perfcase-wobble.py "$D/time/ours" > "$D/wobble.md" 2>&1
    python3 tools/perfcase-solve.py --count "$D/count/ours" --time "$D/time" --min-share 0.01 --holdout "$HOLD" \
        --base "$BASE" --drop ' flagop$' --drop ' push/pop Sreg$' --drop '\(블록 진입\)$' --json "$D/cases.json" > "$D/solve.md" 2>&1
done

{ cat "$OUT/meta.txt"; echo "끝 부하: $(cut -d' ' -f1-3 /proc/loadavg)"; echo
  for M in $MODES; do echo "## $M"; echo; cat "$OUT/$M/check.md"; echo; sed -n '/^- 단계/,$p' "$OUT/$M/solve.md"; echo
      echo "판별 JIT·호스트 계수(흔들림): [$M/wobble.md]($M/wobble.md)"; echo; done
} > "$OUT/README.md"
python3 tools/perfcase-summary.py "$OUT" $MODES > "$OUT/SUMMARY.md"
echo "perfcase-round: → $OUT/README.md · $OUT/SUMMARY.md"
