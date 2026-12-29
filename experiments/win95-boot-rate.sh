#!/bin/bash
# experiments/win95-boot-rate.sh — 설치된 Win95 가 데스크톱까지 뜨는가를 «비율» 로 잰다.
#
# ★★한 판은 판정이 아니다.  2026-09-02 실측에서 어떤 커밋의 정상 확률이 ~2/3 이었고,
#   그 상태에서 「양호 vs 불량」 한 쌍은 우연히 나온다 — 그날의 A/B 한 배치가 통째로
#   뒤집혀 보였다.  ∴ 기본 N=6 이고, 결과는 «분포» 로 낸다.
#
# ★★상태를 뭉개지 않는다.  화면 해상도가 상태를 이름 붙인다:
#     1024x768  데스크톱 (양호)
#      640x480  Windows 「치명적인 오류 0D」(#GP) 블루스크린
#      720x400  텍스트 오류(VPOWERD/APM 초기화 실패 등) — 대개 뒤이어 전원 차단
#      640x400  부트 로고에서 정지
#   전에는 「1024x768 이 아니면 불량」이라 넷이 한 이름이었고, 새 실패 모드가 언제
#   시작됐는지를 스크린샷 mtime 을 뒤져서야 알았다.
#
# ★판마다 prun 스테이지를 지운다.  `prun stop` 은 안 지운다(스스로 `'prun --clean'
#   to wipe` 라 적어 둔다) — 판당 62 MB 가 /dev/shm 에 쌓이고, 80 판이면 900 MB 다
#   (호스트 RAM 5 GB).  빈도를 바꾼다: 실측 청소 전 2/6 → 후 4/6.
#
# 사용: experiments/win95-boot-rate.sh <트리> <꼬리표> [N] [ini] [env=val ...]
set -u
T=${1:?트리}; tag=${2:?꼬리표}; N=${3:-6}
INI=${4:-experiments/ini/win95/installed-kor-cirrus.ini}
shift 4 2>/dev/null || shift $#
cd "$T" || exit 1
declare -A CNT
for i in $(seq 1 "$N"); do
    rm -f /tmp/w95r-*.png
    timeout 60 tools/prun.sh stop  >/dev/null 2>&1
    timeout 60 tools/prun.sh --clean >/dev/null 2>&1   # ★스테이지를 지운다
    timeout 200 tools/prun.sh start "$INI" "$@" >/dev/null 2>&1
    for s in $(seq -w 1 12); do sleep 9
        timeout 30 tools/prun.sh shot /tmp/w95r-$s.png >/dev/null 2>&1; done
    L=/tmp/osa-run/default/log; cp "$L" "/tmp/w95rlog-$tag-$i.txt" 2>/dev/null
    timeout 60 tools/prun.sh stop >/dev/null 2>&1
    last=$(ls /tmp/w95r-*.png 2>/dev/null | tail -1)
    if [ -z "$last" ]; then st="☒스크린샷없음"
    elif ! grep -q "SeaBIOS" "$L" 2>/dev/null; then st="☒부팅안함"
    else
        dim=$(python3 - "$last" <<'PY'
import struct,sys
d=open(sys.argv[1],'rb').read(33); w,h=struct.unpack('>II',d[16:24]); print("%dx%d"%(w,h))
PY
)
        case "$dim" in
          1024x768) st="✔데스크톱" ;;
          640x480)  st="★치명적오류0D" ;;
          720x400)  st="★텍스트오류" ;;
          640x400)  st="★부트로고정지" ;;
          *)        st="?미분류($dim)" ;;
        esac
        cp "$last" "$(dirname "$0")/../build/w95r-$tag-$i.png" 2>/dev/null
    fi
    CNT[$st]=$(( ${CNT[$st]:-0} + 1 ))
    echo "  $tag-$i : $st"
done
printf "== %s : " "$tag"
for k in "${!CNT[@]}"; do printf "%s %d/%d  " "$k" "${CNT[$k]}" "$N"; done
echo
