#!/bin/bash
# tools/bench-ab.sh — 빌드를 판마다 하지 않는 A/B.  바이너리를 한 번씩 떠 두고 번갈아 돌린다.
#
#   tools/bench-ab.sh --snap <이름>                 # 지금 트리를 빌드해 build/ab/<이름> 으로 떠 둔다
#   tools/bench-ab.sh <앱> <이름> <이름>… [-n N] [VAR=val …]
#                                                   # 떠 둔 바이너리들을 번갈아 N 판씩 (기본 3) — 이름 순서대로 한 바퀴씩
#
# 판마다 tools/bench-app.sh 를 OSA_VMM=build/ab/<이름> 으로 부른다 (prun 이 빌드를 건너뛴다).  노브(VAR=val)는 모든 판에 같이.
# 결과: 판마다 판정 줄 · 앱이 doom2 면 realtics · quake 면 timedemo fps · 끝에 이름별 평균 (doom2 는 fps = 4471×35/realtics).
# ★바이너리를 뜬 «뒤» 소스를 고쳐도 된다 — 판은 떠 둔 바이너리로만 돈다.  이미지는 bench-app 이 판마다 준비한다.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd); cd "$ROOT"
AB=build/ab
if [ "${1:-}" = --snap ]; then
    NAME=${2:?usage: bench-ab.sh --snap <이름>}
    mkdir -p "$AB"
    make --no-print-directory pivot >/dev/null 2>&1 || { echo "bench-ab: make pivot 실패"; exit 2; }
    cp build/kvm-vmm "$AB/$NAME" && echo "bench-ab: $AB/$NAME ← $(git rev-parse --short HEAD)$(git diff --quiet -- src tools/dslc || echo ' +작업트리 변경')"
    exit 0
fi
APP=${1:?usage: bench-ab.sh <앱> <이름>… [-n N] [VAR=val …]}; shift
NAMES=(); N=3; KNOBS=()
while [ $# -gt 0 ]; do
    case "$1" in
        -n) N=$2; shift 2 ;;
        *@*) NAMES+=("$1"); shift ;;      # 이름@노브=값 — `=` 를 품으니 전역 노브보다 먼저 가른다
        *=*) KNOBS+=("$1"); shift ;;
        *) NAMES+=("$1"); shift ;;
    esac
done
[ ${#NAMES[@]} -ge 1 ] || { echo "bench-ab: 이름이 없다"; exit 2; }
# ★이름@노브=값[,노브=값] — 같은 바이너리를 판마다 다른 노브로 (예: base base@JIT_PACE=1).  이름 부분만 스냅샷이다.
for nm in "${NAMES[@]}"; do b=${nm%%@*}; [ -x "$AB/$b" ] || { echo "bench-ab: $AB/$b 없음 — --snap $b 먼저"; exit 2; }; done
declare -A SUM CNT FS
for i in $(seq 1 "$N"); do
    for nm in "${NAMES[@]}"; do
        b=${nm%%@*}; NK=(); [ "$b" != "$nm" ] && IFS=',' read -r -a NK <<< "${nm#*@}"
        OUT=$(OSA_VMM="$AB/$b" tools/bench-app.sh "$APP" ${NK[@]+"${NK[@]}"} ${KNOBS[@]+"${KNOBS[@]}"} 2>&1)
        V=$(echo "$OUT" | grep -m1 "판정" | sed 's/^── //')
        R=$(echo "$OUT" | grep -o "in [0-9]* realtics" | grep -o "[0-9]*" | head -1)
        F=$(echo "$OUT" | grep -o "[0-9.]* seconds  *[0-9.]* fps" | tail -1 | awk '{print $3}')   # quake timedemo
        echo "$nm $i: $V${R:+ · realtics $R}${F:+ · fps $F}"
        if [ -n "$R" ]; then SUM[$nm]=$(( ${SUM[$nm]:-0} + R )); CNT[$nm]=$(( ${CNT[$nm]:-0} + 1 )); fi
        if [ -n "$F" ]; then FS[$nm]="${FS[$nm]:-} $F"; fi
    done
done
for nm in "${NAMES[@]}"; do
    [ -n "${FS[$nm]:-}" ] && python3 -c "v=[float(x) for x in '${FS[$nm]}'.split()]; print(f'== $nm: 평균 fps {sum(v)/len(v):.2f} ({len(v)} 판)')"
    [ -n "${CNT[$nm]:-}" ] || continue
    python3 -c "s=${SUM[$nm]}; n=${CNT[$nm]}; m=s/n; print(f'== $nm: 평균 realtics {m:.1f} · fps {4471*35/m:.1f} ({n} 판)')"
done
