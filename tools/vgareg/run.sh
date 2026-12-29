#!/bin/bash
# tools/vgareg/run.sh — VGA 회귀 «빠른 층».  장면 목록은 tools/vgareg/scenes.tsv.
#
#   tools/vgareg/run.sh                 # 표의 장면 전부
#   tools/vgareg/run.sh duke3d800-cirrus sr-credits
#   KNOBS="KVM_SCROLL_PUSH=0" tools/vgareg/run.sh …   # 모든 장면에 노브를 덧건다 (A/B)
#
# ★왜 있나: 2026-08-25.  §scroll-push(4916fff4)가 SR CREDITS 진동을 고치면서 Duke3D
#   VESA 800x600 을 감기게 만들었고, 그게 「잡았다」의 네 번째 부활이었다.  그 커밋은
#   정본(86Box)과 수치까지 맞춰 놓고 커밋했다 — 다만 **한 장면에서만** 맞췄다.  프레임
#   반영 시점을 정하는 «시간 규칙» 은 장면마다 다른 기하·타이밍 위에서 돌기 때문에
#   한 장면으로는 원리적으로 검증되지 않는다.
#
# ★기존 vgamset 카탈로그가 못 잡는 이유(시나리오가 없어서가 아니다 — dk800 은 이미
#   들어 있다): 그쪽은 모드셋 스트림을 재생하고 «정착한 프레임 한 장의 CRC» 를 본다.
#   프레임마다 감긴 정도가 달라지는 결함은 한 장으로 볼 수 없고, 하필 이동량 0 인
#   위상에서 찍히면 골든과 일치해 **통과해 버린다**.  그래서 빠진 축은 시나리오가
#   아니라 «시간» 이다: 게스트가 안 바꾼 구간에서 화면은 같은 자리에 있어야 한다.
#
# 산출물은 전부 프로젝트 루트에 남긴다(사용자가 판정을 검산할 수 있어야 한다):
#   vgareg-<장면>-NNN.png · vgareg-<장면>.log · vgareg-summary.txt
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT" || exit 2
TSV=tools/vgareg/scenes.tsv
KNOBS="${KNOBS:-}"
SHIFT_MAX=${SHIFT_MAX:-16}
want=("$@")
rc=0
: > vgareg-summary.txt

want_scene() { [ ${#want[@]} -eq 0 ] && return 0; local s; for s in "${want[@]}"; do [ "$s" = "$1" ] && return 0; done; return 1; }
note() { echo "$*" | tee -a vgareg-summary.txt; }

note "== VGA 회귀(빠른 층) $(git rev-parse --short HEAD) ${KNOBS:+· 덧노브 $KNOBS}"
while IFS=$'\t' read -r name ini judge arg knobs scene; do
    case "$name" in \#*|"") continue;; esac
    want_scene "$name" || continue
    [ -f "$ini" ] || { note "SKIP $name — ini 없음 ($ini)"; continue; }
    [ "$knobs" = "-" ] && knobs=""
    # ★장면 디스패처 마스터를 쓰는 ini 면 «매번» 자기 장면을 쓴다.  공유 상태를
    # 물려받으면 엉뚱한 것을 재고도 모른다.  scene 열이 '-' 면 건너뛴다.
    if [ -n "${scene:-}" ] && [ "$scene" != "-" ]; then
        ( IFS=';'; set -- $scene; SCENE_INI="$ini" tools/scene-set.sh "$@" ) >/dev/null || {
            note "SKIP $name — scene-set 실패"; continue; }
    fi
    rm -f "vgareg-$name"-*.png "vgareg-$name.log"
    tools/prun.sh --clean >/dev/null 2>&1
    if ! tools/prun.sh start "$ini" $knobs $KNOBS >/dev/null 2>&1; then
        note "SKIP $name — prun start 실패"; continue
    fi
    case "$judge" in
    shift)
        n=0; up=0
        for i in $(seq 1 40); do
            sleep 1; n=$((n+1)); f=$(printf 'vgareg-%s-%03d.png' "$name" "$n")
            tools/prun.sh shot "$f" >/dev/null 2>&1 || continue
            [ "$(tools/vgareg/size.sh "$f")" = "$(tools/vgareg/size.sh "$arg")" ] && { up=1; break; }
        done
        if [ "$up" != 1 ]; then note "SKIP $name — 골든과 같은 모드가 40초 안에 안 떴다"
        else
            for i in $(seq 1 70); do n=$((n+1)); tools/prun.sh shot "$(printf 'vgareg-%s-%03d.png' "$name" "$n")" >/dev/null 2>&1; done
            read -r cuts med <<EOF
$(python3 tools/vgareg/shift.py "$arg" $(ls "vgareg-$name"-*.png | sort -V) | tee "vgareg-$name.log" \
  | python3 -c '
import sys
v = sorted(abs(int(f[2])) for f in (l.split() for l in sys.stdin)
           if len(f) == 3 and f[1] != "-" and float(f[1]) > 0.5)
print(len(v), v[len(v)//2] if v else -1)')
EOF
            if [ "$cuts" -lt 2 ]; then note "SKIP $name — 판정 국면을 못 잡았다 (컷 $cuts)"
            elif [ "$med" -le "$SHIFT_MAX" ]; then note "PASS $name — 이동량 ${med}px (컷 $cuts)"
            else note "FAIL $name — 이동량 ${med}px (컷 $cuts) · vgareg-$name-*.png"; rc=1; fi
        fi;;
    tear)
        for i in $(seq 1 24); do sleep 5; done
        # ★`prun start` 세션의 시리얼 로그는 /tmp/osa-run/<핸들>/log 다.
        #   /dev/shm/osa-prun.*.log 는 `prun once` 쪽 경로라, 그걸 보면 빈 로그를 읽고
        #   「요약이 안 나왔다」로 조용히 SKIP 된다 — 실측으로 한 번 그렇게 흘렸다.
        L=$(ls -t /tmp/osa-run/*/log /dev/shm/osa-prun.*.log 2>/dev/null | head -1)
        [ -n "$L" ] && sed -e 's/\x1b\[[0-9;]*[a-zA-Z]//g' "$L" > "vgareg-$name.log"
        # ★절대 횟수가 아니라 «천 프레임당» 으로 판정한다 — 횟수는 실행 길이에 비례해서,
        #   창을 늘리면 같은 품질이 FAIL 로 뒤집힌다(실측: 40 초 7 회 ↔ 120 초 19 회).
        read -r frames tears <<EOT
$(grep -ao '[0-9]* 프레임 중 ★찢김 [0-9]* 회' "vgareg-$name.log" 2>/dev/null | tail -1   | sed 's/[^0-9]\+/ /g')
EOT
        if [ -z "${tears:-}" ] || [ -z "${frames:-}" ] || [ "${frames:-0}" -eq 0 ]; then
            note "SKIP $name — [scroll-back] 요약이 안 나왔다"
        else
            per=$(( tears * 1000 / frames ))
            if [ "$per" -le "$arg" ]; then note "PASS $name — 찢김 $tears/$frames = ${per}‰ (기준 ≤${arg}‰)"
            else note "FAIL $name — 찢김 $tears/$frames = ${per}‰ (기준 ≤${arg}‰) · vgareg-$name.log"; rc=1; fi
        fi;;
    guest)
        # 게스트 안의 .COM 이 스스로 판정한다 — 우리는 그 줄을 읽기만 한다.
        # (그래서 같은 .COM 을 86Box 에 그대로 올려 «같은 질문에 두 기계가 뭐라 답했나»
        #  를 볼 수 있다.  판정을 호스트가 하면 그 대조가 불가능해진다.)
        for i in $(seq 1 "$arg"); do sleep 5; done
        L=$(ls -t /tmp/osa-run/*/log /dev/shm/osa-prun.*.log 2>/dev/null | head -1)
        [ -n "$L" ] && sed -e 's/\x1b\[[0-9;]*[a-zA-Z]//g' "$L" > "vgareg-$name.log"
        V=$(grep -a "조합 .* — " "vgareg-$name.log" 2>/dev/null | tail -1)
        if [ -z "$V" ]; then note "SKIP $name — 게스트 판정 줄이 안 나왔다"
        elif printf '%s' "$V" | grep -q "PASS"; then note "PASS $name — ${V#*조합 }"
        else note "FAIL $name — ${V#*조합 } · vgareg-$name.log"; rc=1; fi;;
    *) note "SKIP $name — 모르는 판정 '$judge'";;
    esac
    tools/prun.sh --clean >/dev/null 2>&1
done < "$TSV"
note "== 결과: $([ $rc -eq 0 ] && echo 전부 PASS 또는 SKIP || echo '★FAIL 있음')"
exit $rc
