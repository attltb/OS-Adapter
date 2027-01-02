#!/bin/bash
# tools/launch-check.sh — 데스크톱의 Manager 는 하나 (§one-mgr) · --start (§mgr-start) · 바로가기 (§shortcut) 점검 · 리눅스 박스 러너 · 약 1 분
#   실행기 (tools/pkg/os-adapter-manager) 로 켠다 — 사용자와 같은 길.  머신 셋: one · «it's 100%» · zshare (one 의 디스크).
#   결과 = build/launch-check/log (그림 · 로그) · 여러 머신 동시에 = tools/multi-check.sh · 윈도우 = tools/launch-check.ps1
set -u
if [ -z "${RT:-}" ] && command -v gnome-shell >/dev/null; then exec "$(dirname "$0")/box-desktop.sh" "$0" "$@"; fi
R=$(cd "$(dirname "$0")/.." && pwd); cd "$R" || exit 2
W=$R/build/launch-check; I=$W/inst; L=$W/log; INI=experiments/ini/msdoskr/cirrus/bench.ini
rm -rf "$W"; mkdir -p "$L" "$W/bin" "$I/disks" "$I/manager" "$I/machines"
export OSA_MANAGER_VMM=$R/build/kvm-vmm XDG_DATA_HOME=$W/share PATH=$W/bin:$PATH; A=$XDG_DATA_HOME/applications
cp tools/pkg/os-adapter-manager "$W/bin/"
FAIL=0; chk() { if eval "$2"; then echo "  통과  $1"; else echo "  ★실패 $1"; FAIL=1; fi; }
M=$(python3 tools/config.py c-image-source "$INI") && [ -f "$M" ] || { echo "마스터 없음: $INI"; exit 1; }
mk() {
    local md=$I/machines/$1 t=$I/tmp-mk; tools/make-machine-dir.sh --config "$INI" --no-disks "$t" >/dev/null || exit 1
    rm -rf "$t/disks"; mv "$t" "$md"
    for t in "$md"/TOPOLOGY*.INI; do sed -i -E "s/^([[:space:]]*image[[:space:]]*=[[:space:]]*)C\.(img|IMG)[[:space:]]*$/\1$2/" "$t"; done
    [ -f "$I/disks/$2" ] || { cp --reflink=auto --sparse=always "$M" "$I/disks/$2"; chmod u+w "$I/disks/$2"; }
}
O="it's 100%"; mk one ONE.IMG; mk "$O" TWO.IMG; mk zshare ONE.IMG; ln -s "$I" "$W/link"
run() { local n=$1; shift; ( cd "$HOME" && exec env SHOT_PATH="$L/$n.ppm" KEY_PATH="$L/$n.key" "$@" ) > "$L/$n.log" 2>&1 & P=$!; }   # run <이름> <명령> → P
w() { for _ in $(seq 60); do eval "$1" && return 0; sleep .25; done; return 1; }          # 조건이 될 때까지 (15 초)
gone() { ! kill -0 "$1" 2>/dev/null; }
key() { local n=$1 p=$2; shift 2; for k in "$@"; do echo "key $k" > "$L/$n.key"; kill -USR2 "$p"; sleep .4; done; }
shot() { rm -f "$L/$1.ppm"; kill -USR1 "$2"; w "[ -s '$L/$1.ppm' ]"; sleep .2; python3 -c "from PIL import Image; Image.open('$L/$1.ppm').save('$L/$3.png')"; }
envof() { tr '\0' '\n' < "/proc/$1/environ" 2>/dev/null; }
mpid() { for p in $(pgrep -U "$(id -u)" -f "^/proc/self/exe$"); do envof "$p" | grep -qxF "META_MOUNT=$I/machines/$1" && ! envof "$p" | grep -q '^OSA_SETUP_ONLY=' && { echo "$p"; return; }; done; }
off() { local p; p=$(mpid "$1"); [ -n "$p" ] && kill "$p" && w "gone $p"; }
ALL=; trap 'for p in $ALL $(mpid one) $(mpid "$O") $(mpid uno) $(mpid zshare); do kill $p 2>/dev/null; done' EXIT
OM=os-adapter-manager; act() { xprop -root _NET_ACTIVE_WINDOW 2>/dev/null; }

echo "[launch] 하나만"
run mg $OM "$I"; MG=$P; ALL="$ALL $MG"; w "grep -aq '\[manager\] screen' $L/mg.log"
run mg2 $OM "$I"; chk "둘째 Manager 는 스스로 끝난다" "w 'gone $P'"; wait "$P"; chk "  끝날 때 오류가 아니다 · 첫째는 남는다" "[ $? = 0 ] && kill -0 $MG && grep -aq 'is open already' $L/mg2.log"
run mg3 $OM "$W/link/"; chk "다른 길로 쓴 같은 폴더도" "w 'gone $P' && grep -aq 'is open already' $L/mg3.log"
mkdir -p "$W/inst2/machines" "$W/inst2/manager"; run mg4 $OM "$W/inst2"; chk "다른 설치 폴더는 따로 열린다" "w \"grep -aq '\[manager\] screen' $L/mg4.log\" && kill -0 $P"; kill "$P"
echo "[launch] --start"
run s1 $OM --start one "$I"; S=$P; ALL="$ALL $S"; chk "Manager 가 있어도 머신만 켜진다 (같은 프로세스)" "w '[ \"\$(mpid one)\" = $S ]' && kill -0 $MG"
chk "Manager 도 켜진 것을 안다" "w \"grep -aq \\\"'one' runs\\\" $L/mg.log\""; shot mg "$MG" list-one-runs
run s2 $OM --start one "$I"; chk "이미 켜진 머신 = 창만 앞으로, 끝난다" "w 'gone $P' && [ '$(mpid one)' = $S ]"
fail() { ALL="$ALL $P"; chk "$1 → 까닭을 보인다" "w \"grep -aq 'failed: .*$3' $L/$2.log\" && kill -0 $P"; sleep .5; shot "$2" "$P" "$2"; key "$2" "$P" "$4"; chk "  $4 = 끝난다" "w 'gone $P'"; }
run s3 $OM --start zshare "$I"; fail "디스크를 다른 머신이 쓴다" s3 "in use by" enter
run s4 $OM --start "no such" "$I"; fail "없는 머신" s4 "no machine named" esc
off one
echo "[launch] 설정이 열린 머신"
key mg "$MG" home right down enter; chk "Manager 가 설정을 연다" "w \"envof $MG | grep -q '^OSA_SETUP_ONLY='\""; sleep 1
# 목록 차례 = it's 100% · one · zshare → 연 것은 첫째
run s5 $OM --start "$O" "$I"; fail "설정이 열린 머신" s5 "settings are open" enter
run mg5 $OM "$I"; chk "설정을 보이는 동안에도 Manager 는 하나" "w 'gone $P' && grep -aq 'is open already' $L/mg5.log"
K=$(grep -ac '\[manager\] screen' "$L/mg.log"); key mg "$MG" esc; w "[ \$(grep -ac '\[manager\] screen' $L/mg.log) -gt $K ]"; sleep .5
run s6 $OM --start "$O" "$I"; ALL="$ALL $P"; chk "설정을 닫으면 켜진다" "w '[ \"\$(mpid \"\$O\")\" = $P ]'"; off "$O"
echo "[launch] 바로가기 (앱 목록)"
key mg "$MG" home right down down down down down enter; D=$(ls "$A"/*.desktop 2>/dev/null); shot mg "$MG" shortcut
chk "앱 목록에 하나 생긴다 · 형식이 맞다" "[ \$(ls '$A' | wc -l) = 1 ] && desktop-file-validate $D && grep -qxF \"Name=$O\" $D"; cat "$D"
( cd "$HOME" && exec gio launch "$D" ) > "$L/gio.log" 2>&1 & chk "앱 목록에서 켜진다 (이름에 ' · % 가 있어도)" "w '[ -n \"\$(mpid \"\$O\")\" ]'"; off "$O"; sleep 1
key mg "$MG" esc home down right down down down down down enter; chk "머신마다 하나" "[ \$(ls '$A' | wc -l) = 2 ] && grep -qx 'Name=one' $A/*"
key mg "$MG" up up up enter backspace backspace backspace u n o enter; sleep .3; shot mg "$MG" renamed          # Rename It
chk "머신 이름을 바꾸면 따라간다" "[ -d '$I/machines/uno' ] && grep -qx 'Name=uno' $A/* && ! grep -qx 'Name=one' $A/*"
run s7 $OM --start uno "$I"; ALL="$ALL $P"; chk "새 이름으로 켜진다" "w '[ \"\$(mpid uno)\" = $P ]'"; off uno; sleep .7
key mg "$MG" down down down down down down enter; shot mg "$MG" remove; key mg "$MG" down enter; sleep .5                     # Remove This Machine
chk "머신을 지우면 없어진다" "[ ! -d '$I/machines/uno' ] && [ \$(ls '$A' | wc -l) = 1 ] && ! grep -qx 'Name=uno' $A/*"
kill "$MG"; w "gone $MG"; run mg6 $OM "$I"; ALL="$ALL $P"; chk "닫은 뒤에는 다시 열린다" "w \"grep -aq '\[manager\] screen' $L/mg6.log\""
echo "[launch] $([ $FAIL = 0 ] && echo 모두 통과 || echo ★실패 있음) · $L"; exit $FAIL
