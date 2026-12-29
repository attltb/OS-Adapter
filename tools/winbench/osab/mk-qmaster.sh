#!/bin/bash
# tools/winbench/osab/mk-qmaster.sh [xp] — QEMU-KVM 축 전용 XP 마스터 (이 호스트 CPU 를 미리 깐 것) 를 만든다.
#
#   ★왜 (12-14): XP 측정 마스터는 우리 VMM 이 보이는 CPU 로 깔렸다.  QEMU-KVM 축 (-cpu host) 은 호스트 CPU 를 그대로 보여서
#     XP 가 매 판 로그온 때 «새 프로세서» 를 설치한다 (판마다 마스터 새 사본).  그 설치의 서명 확인이 CryptSvc 카탈로그 DB
#     (catroot2 · ESENT) 를 로그온 때 미리 열어, 뒤의 첫 서명 확인 (예: 글꼴 폴더 첫 열기) 이 QEMU 축에서만 ~150 ms 싸졌다.
#     CPU 를 미리 깐 마스터로 QEMU = 296–313 ms · 우리 286–302 ms (bench-results/20261214-xpfonts/cpuinst).
#   어떻게: 기본 마스터 사본을 QEMU-KVM (-cpu host) 으로 한 번 부팅 → 로그온 · 30 s · 끄기 → 그 C: 를 마스터로.
#     setupapi.log 에 이 호스트 CPU 설치 줄이 있어야 성공.  표 (stamp) = 기본 마스터 sha16 · 호스트 CPU · QEMU 판.
#   ★CPU 가 다른 호스트 (옛 PC · 새 PC) 마다 따로 만든다 — 파일은 git 밖 (build/).  기본 마스터가 바뀌면 다시 만든다
#     (osab-run 이 표를 보고 안 맞으면 거절한다).
set -u
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"; cd "$ROOT" || exit 2
OS=${1:-xp}
[ "$OS" = xp ] || { echo "mk-qmaster: os=$OS 는 대상 아님 (XP 만 — ACPI 프로세서 장치 설치)" >&2; exit 2; }
B=build/xpbench; BASE=$B/xp-master.img; Q=$B/xp-master-qkvm.img
[ -f "$BASE" ] && [ -f $B/xp-master.sha16 ] || { echo "mk-qmaster: $BASE · xp-master.sha16 없음" >&2; exit 2; }
pgrep -x qemu-system-i38 >/dev/null && { echo "mk-qmaster: QEMU 가 이미 돈다 — 끝난 뒤에" >&2; exit 2; }
VEND=$(sed -n 's/^vendor_id\s*:\s*//p' /proc/cpuinfo | head -1); FAM=$(sed -n 's/^cpu family\s*:\s*//p' /proc/cpuinfo | head -1)
MOD=$(sed -n 's/^model\s*:\s*//p' /proc/cpuinfo | head -1)
WANT=$(echo "ACPI\\${VEND}_-_X86_FAMILY_${FAM}_MODEL_${MOD}" | tr a-z A-Z)
W=$B/qprep; rm -rf "$W"; mkdir -p "$W/run"
printf '# QEMU-KVM 축 마스터 준비: 로그온 (새 CPU 설치) 뒤 끄기\nlog logon\nsleep 30000\npoweroff\n' > "$W/scen.txt"
echo "mk-qmaster: $BASE → QEMU-KVM -cpu host 한 번 부팅 (기대 설치: $WANT)"
OSAB_QMASTER=$BASE tools/winbench/osab/osab-run.sh qkvm xp "$W/scen.txt" "$W/run/r1" 600 > "$W/run.log" 2>&1
grep -q 'verdict=OFF' "$W/run.log" || { echo "mk-qmaster: 준비 부팅이 스스로 꺼지지 않음 — $W/run.log" >&2; exit 2; }
T=$W/p1.ntfs; dd if=$B/qrun/c.img of="$T" bs=4M iflag=skip_bytes skip=32256 conv=sparse status=none
ntfscat -f "$T" /WINDOWS/setupapi.log | iconv -f cp949 -t utf-8 > "$W/setupapi.log" 2>/dev/null; rm -f "$T"
grep -F "\"$WANT\\_0\"" "$W/setupapi.log" | grep -q '장치를 설치했습니다' \
    || { echo "mk-qmaster: setupapi.log 에 $WANT 설치 줄이 없다 — $W/setupapi.log" >&2; exit 2; }
cp --sparse=always $B/qrun/c.img "$Q.tmp" && mv "$Q.tmp" "$Q"
{
    echo "base=$(cat $B/xp-master.sha16)"
    echo "cpu=$WANT"
    echo "qemu=$(tools/osa-tool.sh --version qemu)"
    echo "made=$(date -Is)"
} > "$Q.stamp"
echo "mk-qmaster: $Q 완료"; cat "$Q.stamp"
