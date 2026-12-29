#!/bin/bash
# osa-paths.sh — osa-paths.conf 를 읽고 장기 보존 링크를 확인한다.  Source this.
#
#   . "$(dirname "$0")/osa-paths.sh"
#   osa_env_check                # 링크·디스크가 어긋나면 이유를 찍고 exit 1
#
# 값의 정의는 osa-paths.conf 하나다 — 여기는 읽기만 한다.

OSA_PATHS_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=../osa-paths.conf
. "$OSA_PATHS_ROOT/osa-paths.conf"
# 이 컴퓨터만의 값 (윈도우 PC 의 E:/OSA-enviroments 등) — 커밋하지 않는다 (.gitignore).  Makefile 도 같은 파일을 -include.
[ -f "$OSA_PATHS_ROOT/osa-paths.local.conf" ] && . "$OSA_PATHS_ROOT/osa-paths.local.conf"

# 링크로 $OSA_ENV_DIR 에 잇는 experiments/ 아래 디렉터리들.  Makefile 의 env-link 가
# 같은 목록을 이 변수에서 읽는다.
OSA_ENV_LINKS="masters snapshots lib"

# experiments/<d> 가 $OSA_ENV_DIR/<d> 를 가리키는 링크이고 그 끝이 실제로 있는가
# (데이터 디스크가 마운트돼 있는가).  어긋나면 고치는 법을 찍고 멈춘다.
osa_env_check() {
    local d link want got
    for d in $OSA_ENV_LINKS; do
        link="$OSA_PATHS_ROOT/experiments/$d" want="$OSA_ENV_DIR/$d"
        if [ -z "$OSA_ENV_DIR" ]; then      # 따로 안 둠: 보통 폴더(없으면 만든다) · 옛 링크면 그 끝이 있는지만
            [ -e "$link" ] || [ -L "$link" ] || mkdir -p "$link"
            [ -d "$link" ] || { echo "osa-paths: experiments/$d -> $(readlink "$link") 가 없다 — 데이터 디스크가 마운트되지 않았다." >&2; exit 1; }
            continue
        fi
        if [ ! -L "$link" ]; then
            echo "osa-paths: experiments/$d 가 링크가 아니다 — 저장소 디스크에 쌓인다." >&2
            echo "  내용을 $want 로 옮긴 뒤 \`make env-link\`." >&2
            exit 1
        fi
        got=$(readlink "$link")
        if [ "$got" != "$want" ]; then
            echo "osa-paths: experiments/$d -> $got 인데 osa-paths.conf 는 $want 다." >&2
            echo "  \`make env-link\` 로 링크를 값에 맞춘다." >&2
            exit 1
        fi
        if [ ! -d "$want" ]; then
            echo "osa-paths: $want 가 없다 — 데이터 디스크가 마운트되지 않았다." >&2
            exit 1
        fi
    done
}
