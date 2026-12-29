#!/usr/bin/env bash
# tools/build-nic-driver-floppy.sh — Win9x NE2000/RTL8029 드라이버 디스켓을 만든다.
#
# ★자산이 아니라 **레시피**다 ([[feedback_repro_asset_reference_policy]]).  산출물은
# `experiments/lib/w9xmedia/drivers/NIC/rtl8029.img` 이고 그 트리는 gitignore 다 — 커밋되는 것은
# 이 스크립트뿐이며, 입력은 **우리가 이미 가진 미디어**다:
#
#     experiments/lib/w9xmedia/osr25en1/Win95_OSR25.iso : drivers/netlan/rtl8029/
#         netrt.inf     PCI\VEN_10EC&DEV_8029 → rtl8029.sys (NDIS3 미니포트)
#         rtl8029.sys   36,352 B
#         pcind.dos     14,854 B  (NDIS2 실모드 — DOS 축에서 쓸 수 있다)
#
# ★이게 중요한 이유: 한글 OSR2 설치 CD 의 INF 141개에는 `VEN_10EC&DEV_8029` 항목이
# **0건**이라(netpci.inf 는 DEC 21040/21140 뿐, netnovel.inf 의 NE2000 은 전부 ISA)
# Win95 가 우리 NIC 을 「PCI Ethernet Controller · Class Unknown」으로만 올린다.
# ViRGE 와 정확히 같은 모양이고, 해법도 같다 — 드라이버 디스켓을 A: 에 물린다.
# 외부에서 받아 오지 않는다: 같은 마이크로소프트 배포 CD 안에 이미 있다.
#
# 쓰는 법:
#     tools/build-nic-driver-floppy.sh
#     # 그 뒤 w9xmedia-lib 을 다시 구우면(Makefile 이 내용 STAMP 로 감지) ini 에서
#     #     floppy_a = 3.5_hd w9xmedia:/drivers/NIC/rtl8029.img
#
# root 불필요 — mtools 로만 만든다(프로젝트 규약, loop/mount 안 쓴다).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT"

ISO=experiments/lib/w9xmedia/osr25en1/Win95_OSR25.iso
SRC=drivers/netlan/rtl8029
OUTDIR=experiments/lib/w9xmedia/drivers/NIC
OUT="$OUTDIR/rtl8029.img"

[[ -f "$ISO" ]] || { echo "build-nic-driver-floppy: 입력 ISO 가 없다: $ISO" >&2; exit 2; }
command -v 7z    >/dev/null || { echo "7z 필요"    >&2; exit 2; }
command -v mformat >/dev/null || { echo "mtools 필요" >&2; exit 2; }

STAGE=$(mktemp -d); trap 'rm -rf "$STAGE"' EXIT
7z e -y -o"$STAGE" "$ISO" "$SRC/*" >/dev/null

# 있어야 하는 셋.  하나라도 없으면 **거부**한다 — 반쯤 찬 디스켓은 게스트에서
# 「드라이버가 이상하다」로 위장한다 ([[feedback_indistinguishable_paths_need_refusal_not_warning]]).
for f in netrt.inf rtl8029.sys pcind.dos; do
    [[ -s "$STAGE/$f" ]] || { echo "build-nic-driver-floppy: ISO 에서 $f 를 못 꺼냈다" >&2; exit 2; }
done

mkdir -p "$OUTDIR"
rm -f "$OUT"
# 1.44 MB 표준 3.5" — Win95 의 「디스크 넣기」가 기대하는 모양.
mformat -C -f 1440 -v RTL8029 -i "$OUT" ::
MTOOLS_SKIP_CHECK=1 mcopy -i "$OUT" "$STAGE"/netrt.inf "$STAGE"/rtl8029.sys "$STAGE"/pcind.dos ::/

echo "build-nic-driver-floppy: wrote $OUT"
MTOOLS_SKIP_CHECK=1 mdir -i "$OUT" ::/
