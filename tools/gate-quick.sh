#!/bin/bash
# tools/gate-quick.sh <출력 디렉터리> [노브 ...] — 빠른 게이트 (변경을 커밋하기 전)
#
#   ① 첫 클래스 tcpu86s — 부팅이 되어야 나머지가 돈다
#   ② MS-DOS 부팅 — bench-app dhry 한 판 (SeaBIOS → MS-DOS IO.SYS → AUTOEXEC → 앱 완주).  testcpu 클래스는 FreeDOS 로
#      부팅해서 MS-DOS 의 길(IO.SYS 의 `call far cs:[m]` · 자기 코드 바로 아래 스택 등)을 안 밟는다 — 그 회귀를 여기서 잡는다
#   ③ 나머지 빠른 클래스
#   하나라도 실패하면 거기서 멈춘다.  결과 = <dir>/camp.out (한 줄씩) · 끝 표식 = <dir>/status (END).
#   노브를 안 주면 기본 경로 (스텁 + proc + §inl).
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT" || exit 2
O=${1:?출력 디렉터리}; shift
KN="$*"
mkdir -p "$O"; : > "$O/camp.out"; rm -f "$O/status"
stop() { echo "STOP at $1" >> "$O/camp.out"; echo END > "$O/status"; exit 1; }
cls() {   # cls <클래스>
    local c=$1
    EXTRA_KNOBS="$KN" tools/testcpu-pivot-campaign.sh "$c" > "$O/camp.$c.out" 2>&1
    grep -E "^$c " "$O/camp.$c.out" >> "$O/camp.out"
    if grep -qE "FAIL|INCOMPLETE" "$O/camp.$c.out" || ! grep -qE "^$c " "$O/camp.$c.out"; then stop "$c"; fi
}
msdos() {
    local v
    # shellcheck disable=SC2086
    BENCH_INI=experiments/ini/msdoskr/trio64/bench.ini tools/bench-app.sh --axis ours dhry $KN > "$O/msdos.out" 2>&1
    cp build/bench-app/ours/dhry.png "$O/msdos.png" 2>/dev/null
    v=$(grep -a '판정:' "$O/msdos.out" | tail -1 | sed 's/^── //')
    echo "msdos-boot ${v:-판정 없음}" >> "$O/camp.out"
    case "$v" in "판정: OK"*) ;; *) stop msdos-boot ;; esac
}
cls tcpu86s
msdos
for c in tcpup16s tcpus32 tcpumemp tcpustr tcpusegs tcpupop tcpustk tcpupm16 tcpupm32 tcpuretf tcpuiret tcpuv86p tcpufpu tcpuzdw smcflag dispsem tcpudevw; do
    cls "$c"
done
echo END > "$O/status"
