#!/bin/bash
# tools/scene-set.sh — 장면 디스패처 마스터에 «이번에 돌릴 것» 을 써 넣는다.
#
#   tools/scene-set.sh "CD \GAMES\DOOM2" "DOOM2 -timedemo demo1"
#
# ★왜 이런 모양인가: 시나리오마다 1.1 GB 마스터를 뜨면 디스크가 못 버틴다.  그래서
#   마스터는 «한 장» 이고, AUTOEXEC 이 끝에서 C:\SCENE.BAT 을 부른다.  장면 전환은
#   그 몇 십 바이트 파일 하나를 mtools 로 갈아 끼우는 것이다(VM 불필요, 즉시).
#   그 디스크의 C:\GAMES 에 DOOM · DOOM2 · HERETIC · DUKE3D · TYRIAN · WOLF3D ·
#   PERSIA · HOCUS · COSMO · KEEN1 이 이미 들어 있다.
#
# ★★이 마스터는 «공유 상태» 다 — 지난 실행이 남긴 SCENE.BAT 을 다음 실행이 물려받는다.
#   그 함정은 이 저장소가 이미 겪었다(vgafuzz 픽스처가 프로세스 경계를 넘어 남아
#   직전 시나리오가 다음 결과를 224행 ↔ 3행으로 갈랐다).  그래서 **돌리는 쪽이 매번
#   자기 장면을 쓴다** 를 규약으로 한다.  비워 두고 「아마 맞겠지」로 돌리지 마라.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT"
# 마스터 = SCENE_IMG, 없으면 SCENE_INI(기본 msdoskr/trio64/bench.ini)가 부팅하는 이미지 — 돌릴 ini 와 같은 것이어야 한다.
IMG=${SCENE_IMG:-$(python3 tools/config.py c-image-source "${SCENE_INI:-experiments/ini/msdoskr/trio64/bench.ini}")}
tools/osad.py info "$IMG" >/dev/null 2>&1 && { echo "$(basename "$0"): $IMG is an .osad delta master (§master-delta) — this tool writes into the master; point it at a plain .img" >&2; exit 2; }
[ -f "$IMG" ] || { echo "scene-set: 마스터 없음 $IMG" >&2; exit 2; }
[ $# -ge 1 ] || { echo "usage: scene-set.sh <명령줄...>" >&2; exit 2; }
OFF=$(( $(sfdisk -d "$IMG" 2>/dev/null | awk '/start=/{ s=$4; gsub(",","",s); print s; exit }') * 512 ))   # C: image: first partition
TMP=$(mktemp); trap 'rm -f "$TMP" "$TMP.back"' EXIT
{ printf '@ECHO OFF\r\n'; for l in "$@"; do printf '%s\r\n' "$l"; done; } > "$TMP"
MTOOLS_SKIP_CHECK=1 mcopy -o -i "$IMG@@$OFF" "$TMP" ::/SCENE.BAT
# ★되읽어 비교한다 — mtools 는 엉뚱한 오프셋에 조용히 쓴다(testcpu 픽스처에서 겪었다).
MTOOLS_SKIP_CHECK=1 mcopy -n -i "$IMG@@$OFF" ::/SCENE.BAT "$TMP.back"
cmp -s "$TMP" "$TMP.back" || { echo "scene-set: 되읽기 불일치 — 거부" >&2; exit 2; }
echo "scene-set: $* → $(basename "$IMG")::/SCENE.BAT ($(stat -c%s "$TMP") B)"
