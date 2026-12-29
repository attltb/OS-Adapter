#!/bin/bash
# tools/p9x-master.sh <master.osad|disk.img> <out.osad|out.img> [patches]  — 설치 디스크에 patcher9x 를 건 사본을 만든다.
#   out 이 .osad 면 원본을 부모로 한 델타 마스터 · .img 면 패치된 일반 이미지 (머신 폴더에서 설정이 끝난 C.IMG 같은 것).
#   HV 축(KVM · 실 CPU)에서 Win9x 의 알려진 버그 (98/98SE/ME TLB invalidation · 95/98FE CPU 속도) 를 빼고 시험하려는 실험
#   환경용 (2026-11-21).  원 마스터는 안 건드린다: 펼쳐 → WINDOWS 를 꺼내 patcher9x → 바뀐 파일만 되넣고 → 원 마스터를
#   부모로 한 .osad.  patches 기본 = tlb,speed.  patcher9x 리눅스 판은 build/p9x/dl/x/patcher9x (없으면 내려받는다).
#   .nvram 도 같이 복사한다.  ini 는 손으로 (image = 를 바꾼 사본).
set -euo pipefail
cd "$(dirname "$0")/.."
SRC=${1:?master.osad}; OUT=${2:?out.osad}; SEL=${3:-tlb,speed}
P9X=build/p9x/dl/x/patcher9x
VER=0.9.91
if [ ! -x "$P9X" ]; then
    mkdir -p build/p9x/dl/x
    curl -sL -o build/p9x/dl/p9x.tgz "https://github.com/JHRobotics/patcher9x/releases/download/v$VER/patcher9x-$VER-linux-amd64.tar.gz"
    tar xzf build/p9x/dl/p9x.tgz -C build/p9x/dl/x
fi
W=build/p9x/$(basename "$OUT" .osad); rm -rf "$W"; mkdir -p "$W/host"
python3 tools/osad.py copy-out "$SRC" "$W/C.img"
START=$(sfdisk -d "$W/C.img" | awk '/start=/{gsub(",","",$4); print $4; exit}')
I="$W/C.img@@$((START * 512))"
mcopy -s -n -i "$I" ::/WINDOWS "$W/host/" >/dev/null
cp -a "$W/host/WINDOWS" "$W/WINDOWS.orig"
SYS=$(ls -d "$W"/host/WINDOWS/[Ss][Yy][Ss][Tt][Ee][Mm])
"$P9X" -auto -no-backup -select "$SEL" "$SYS" | tail -20
CHANGED=$( (LC_ALL=C diff -rq "$W/WINDOWS.orig" "$W/host/WINDOWS" || true) | awk '/^Files .* differ$/{print $4}' | sed "s#^$W/host/##" || true)
[ -n "$CHANGED" ] || { echo "p9x-master: patcher9x 가 아무 파일도 안 바꿨다"; exit 1; }
for f in $CHANGED; do
    echo "  patched: $f"
    mcopy -o -i "$I" "$W/host/$f" "::/$f"
done
case "$OUT" in
*.osad)
    python3 tools/osad.py make "$OUT" "$W/C.img" --parent "$SRC"
    if [ -d "${SRC%.osad}.nvram" ]; then cp -a "${SRC%.osad}.nvram" "${OUT%.osad}.nvram"; fi ;;
*)  mv "$W/C.img" "$OUT" ;;
esac
rm -rf "$W"
echo "p9x-master: $OUT"
