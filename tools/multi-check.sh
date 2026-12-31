#!/bin/bash
# tools/multi-check.sh — 여러 머신 동시에 켜기 (§multi · docs/host/DESIGN-MULTI-MACHINE.md) 점검 · 리눅스 박스 러너
#
#   사용자와 같은 길: OS Adapter Manager 를 데스크톱 프로그램으로 띄우고 목록에서 키로 머신을 켠다.
#   머신 셋을 만든다: one · two (디스크 따로) · zshare (one 의 디스크를 쓴다 — 거절되어야 한다).
#   보는 것 = 둘이 함께 돈다 · 코어 · MAC 이 다르다 · 디스크 겹침 거절 · 다시 시작해도 켜져 있음 · 창 앞으로 · 끄기 ·
#            죽으면 까닭 · Manager 를 닫아도 머신은 남는다.
#   MULTI_ENGINE=jit|hybrid|hv (기본 hybrid) · MULTI_DUMMY=1 = 창 없이 (SDL dummy) · 결과 = build/multi-check/<엔진>/log · 엔진을 바꿔 여러 벌을 동시에 돌려도 된다
set -u
# 창은 사용자 바탕 화면이 아니라 따로 띄운 GNOME 에 (12-31: 이 시험 중에 gnome-shell 이 두 번 죽어 로그인 세션이 통째로 끝났다) · MULTI_HERE=1 = 지금 바탕 화면에
if [ -z "${RT:-}" ] && [ "${MULTI_HERE:-0}" != 1 ] && [ "${MULTI_DUMMY:-0}" != 1 ] && command -v gnome-shell >/dev/null; then exec "$(dirname "$0")/box-desktop.sh" "$0" "$@"; fi
R=$(cd "$(dirname "$0")/.." && pwd); cd "$R" || exit 2
E=${MULTI_ENGINE:-hybrid}; I=$R/build/multi-check/$E/inst; L=$R/build/multi-check/$E/log; VMM=${MULTI_VMM:-$R/build/kvm-vmm}; INI=experiments/ini/${MULTI_INI:-msdoskr/cirrus/bench.ini}
rm -rf "$L" "$I"; mkdir -p "$L" "$I/disks" "$I/manager" "$I/machines"
FAIL=0; ok() { echo "  통과  $1"; }; bad() { echo "  ★실패 $1"; FAIL=1; }
chk() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
M=$(python3 tools/config.py c-image-source "$INI") && [ -f "$M" ] || { echo "마스터 없음: $INI"; exit 1; }
mk() {   # mk <이름> <디스크 이름>
    local md=$I/machines/$1 t=$I/tmp-$1
    tools/make-machine-dir.sh --config "$INI" --no-disks "$t" >/dev/null || exit 1
    rm -rf "$t/disks"; mv "$t" "$md"
    sed -i '/^\[execution\]/,/^\[/{/^engine /d}' "$md/SETUP.INI"
    if grep -q '^\[execution\]' "$md/SETUP.INI"; then sed -i "s/^\[execution\].*/&\nengine    = $E/" "$md/SETUP.INI"; else printf '\n[execution]\nengine    = %s\n' "$E" >> "$md/SETUP.INI"; fi
    for t in "$md"/TOPOLOGY*.INI; do sed -i -E "s/^([[:space:]]*image[[:space:]]*=[[:space:]]*)C\.(img|IMG)[[:space:]]*$/\1$2/" "$t"; done
    [ -f "$I/disks/$2" ] || { cp --reflink=auto --sparse=always "$M" "$I/disks/$2"; chmod u+w "$I/disks/$2"; }
}
mk one ONE.IMG; mk two TWO.IMG; mk zshare ONE.IMG
[ "${MULTI_DUMMY:-0}" = 1 ] && export SDL_VIDEODRIVER=dummy
start_mgr() {
    ( cd "$HOME" && exec env OSA_MANAGER=1 OSA_REMOTE=1 OSA_INSTALL="$I" META_MOUNT="$I/manager" OSA_ASSETS="$I/boot" KVM_RUN_SECS=0 \
        SHOT_PATH="$L/shot.ppm" KEY_PATH="$L/key" "$VMM" ) >> "$L/vmm.log" 2>&1 &
    MG=$!; for _ in $(seq 60); do grep -aq '\[manager\] screen' "$L/vmm.log" && break; sleep .5; done
}
key() { for k in "$@"; do echo "key $k" > "$L/key"; kill -USR2 "$MG"; sleep .5; done; }   # Manager 에 키
shot() { rm -f "$L/shot.ppm"; kill -USR1 "${2:-$MG}"; for _ in $(seq 20); do sleep .25; [ -s "$L/shot.ppm" ] && break; done; sleep .3; python3 -c "from PIL import Image; Image.open('$L/shot.ppm').save('$L/$1.png')" 2>/dev/null; }
pid() { for p in $(pgrep -U "$(id -u)" -f "^/proc/self/exe$"); do tr '\0' '\n' < "/proc/$p/environ" 2>/dev/null | grep -qx "META_MOUNT=$I/machines/$1" && { echo "$p"; return; }; done; }
runs() { [ -n "$(pid "$1")" ]; }
wait_run() { for _ in $(seq 40); do runs "$1" && return 0; sleep .25; done; return 1; }
wait_off() { for _ in $(seq 60); do runs "$1" || return 0; sleep .25; done; return 1; }
vcpu_core() { local p; p=$(pid "$1"); taskset -cp "$p" 2>/dev/null | grep -o '[0-9,-]*$'; }
up() { for _ in $(seq 80); do [ "$(grep -ac '스레드.*코어 [0-9]* · 나머지' "$L/vmm.log")" -ge "$1" ] && return; sleep .25; done; }   # 게스트가 도는 머신이 n 번째까지 떴다
end() { for m in one two zshare; do p=$(pid $m); [ -n "$p" ] && kill "$p"; done; kill "$MG" 2>/dev/null; }
trap end EXIT
start_mgr
echo "[multi] 엔진 $E · 켜기"
key home enter; chk "one 이 따로 켜진다" "wait_run one"; chk "Manager 는 남는다" "kill -0 $MG"
up 1; shot list-one
key home down enter; chk "two 도 켜진다" "wait_run two"; up 2; sleep 2
chk "one 은 그대로 돈다" "runs one"
C1=$(vcpu_core one); C2=$(vcpu_core two); chk "vCPU 코어가 다르다 ($C1 · $C2)" "[ -n '$C1' ] && [ '$C1' != '$C2' ]"
chk "MAC 이 다르다 ($(grep -a 'card MAC' "$L/vmm.log" | grep -ao '52:54[0-9a-f:]*' | tr '\n' ' '))" "[ \$(grep -a 'card MAC' '$L/vmm.log' | grep -ao '52:54[0-9a-f:]*' | sort -u | wc -l) = 2 ]"
key home down down enter; sleep 3; chk "one 의 디스크를 쓰는 zshare 는 거절" "! runs zshare"; shot refused
P1=$(pid one); key home enter; sleep 1; chk "켜진 머신에서 Enter = 창만 앞으로 (새로 켜지 않음)" "[ '$P1' = '$(pid one)' ]"
shot one-guest "$P1"; shot two-guest "$(pid two)"
echo "[multi] 다시 시작 (Ctrl+Alt+F12 와 같은 콜드 리셋) — 디스크를 잠깐 놓는 동안에도 겹쳐 켜지지 않는다"
R0=$(grep -ac 'guest runs on' "$L/vmm.log"); echo "reset" > "$L/key"; kill -USR2 "$(pid one)"; sleep .3
key home down down enter; for _ in $(seq 60); do [ "$(grep -ac 'guest runs on' "$L/vmm.log")" -gt "$R0" ] && break; sleep .25; done
chk "one 이 다시 떴다 (같은 프로세스)" "[ \$(grep -ac 'guest runs on' '$L/vmm.log') -gt $R0 ] && [ '$P1' = '$(pid one)' ]"; sleep 1
chk "그동안에도 zshare 는 거절" "! runs zshare"; chk "two 는 그대로" "runs two"
# MULTI_RESETS=N = 다시 시작을 N 번 더 (12-31: 창이 사라졌다 나타날 때 GNOME 의 독이 죽은 적이 있다 — tools/box-desktop.sh 안에서만)
for _ in $(seq "${MULTI_RESETS:-0}"); do
    R0=$(grep -ac 'guest runs on' "$L/vmm.log"); echo "reset" > "$L/key"; kill -USR2 "$(pid one)" 2>/dev/null || { bad "one 이 없다"; break; }
    for _ in $(seq 40); do [ "$(grep -ac 'guest runs on' "$L/vmm.log")" -gt "$R0" ] && break; sleep .1; done
done
echo "[multi] 메뉴 · 끄기"
key home right; sleep .5; shot menu-running; key down enter; sleep .5; shot turnoff; key up enter
chk "Turn It Off 로 one 이 꺼진다" "wait_off one"; chk "two 는 남는다" "runs two"; sleep 1; shot after-off
key esc esc; key home down down enter; chk "이제 zshare 가 켜진다" "wait_run zshare"; up 3
echo "[multi] 죽었을 때 · Manager 닫기"
kill -KILL "$(pid zshare)"; sleep 2; shot died; chk "Manager 가 죽은 것을 안다" "grep -aq \"'zshare' is gone\" '$L/vmm.log'"
P2=$(pid two); kill -TERM "$MG"; sleep 3; chk "Manager 를 닫아도 two 는 돈다" "[ -n '$P2' ] && kill -0 $P2"
: > "$L/vmm2.log"; mv "$L/vmm.log" "$L/vmm1.log"; : > "$L/vmm.log"; start_mgr; sleep 1; shot reopened
P=$(pid two); key home down enter; sleep 1; chk "다시 연 Manager 도 two 가 켜진 것을 안다" "[ -n '$P' ] && [ '$P' = '$(pid two)' ]"
( cd "$HOME" && exec env OSA_MANAGER=1 OSA_REMOTE=1 OSA_INSTALL="$I" META_MOUNT="$I/manager" OSA_ASSETS="$I/boot" OSA_MANAGER_START=two timeout 15 "$VMM" ) > "$L/start.log" 2>&1; R=$?
chk "이미 켜진 머신의 바로가기 (--start) = 창만 앞으로 부르고 끝난다" "[ $R = 0 ] && [ '$P' = '$(pid two)' ]"
K=$(grep -ac '\[manager\] screen' "$L/vmm.log"); key home right down enter; sleep 3; shot setup-one
chk "two 가 도는 동안 one 의 설정을 연다" "tr '\0' '\n' < /proc/$MG/environ | grep -q '^OSA_SETUP_ONLY=' && [ '$P' = '$(pid two)' ]"
key esc; for _ in $(seq 20); do [ "$(grep -ac '\[manager\] screen' "$L/vmm.log")" -gt "$K" ] && break; sleep .25; done; sleep .5; shot after-setup
chk "설정에서 Manager 로 돌아온다" "[ \$(grep -ac '\[manager\] screen' '$L/vmm.log') -gt $K ]"
echo "[multi] $([ $FAIL = 0 ] && echo 모두 통과 || echo ★실패 있음) · 그림과 로그 = $L"
exit $FAIL
