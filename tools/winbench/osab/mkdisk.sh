#!/bin/bash
# tools/winbench/osab/mkdisk.sh <out.img> <size_mb> [<호스트 경로>=<디스크 경로> ...]
#   FAT32 한 파티션 (MBR · 63 섹터 시작) 디스크를 만들고 파일 · 폴더를 넣는다 — 측정용 윈도우 마스터의
#   준비 디스크와 시나리오 디스크 (OSAB\SCEN.TXT · 결과 OSAB\OUT.TXT) 를 같은 꼴로 만든다.
#   우리 VMM (virtio_blk2) 과 QEMU (두 번째 virtio-blk / IDE) 에 그대로 붙는다.
#   ★디스크 서명 (MBR 0x05AB0001) · FAT 일련번호 고정 — XP 는 서명이 다른 디스크를 새 «볼륨» 장치로 깔고 재시작을 묻는다 (12-09 실측).
set -eu
OUT=$1; MB=$2; shift 2
rm -f "$OUT"; truncate -s "${MB}M" "$OUT"
printf 'label: dos\nlabel-id: 0x05ab0001\nstart=63, type=c, bootable\n' | sfdisk -q "$OUT"
OFF=$((63 * 512)); SECT=$(( MB * 2048 - 63 ))
export MTOOLS_SKIP_CHECK=1
mformat -i "$OUT@@$OFF" -N 05AB0001 -F -T "$SECT" -h 16 -s 63 -H 63 -v OSAB ::
for spec in "$@"; do
    src=${spec%%=*}; dst=${spec#*=}
    d=$(dirname "$dst"); [ "$d" != / ] && [ "$d" != . ] && mmd -i "$OUT@@$OFF" -D s "::$d" 2>/dev/null || true
    # 중간 폴더도 만든다
    p=""; IFS=/ read -ra parts <<<"${d#/}"; for x in "${parts[@]}"; do [ -n "$x" ] || continue; p="$p/$x"; mmd -i "$OUT@@$OFF" "::$p" 2>/dev/null || true; done
    mcopy -s -o -i "$OUT@@$OFF" "$src" "::$dst"
done
echo "mkdisk: $OUT (${MB} MB FAT32, 파티션 오프셋 $OFF)"
