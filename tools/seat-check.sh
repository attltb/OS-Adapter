#!/bin/bash
# tools/seat-check.sh — several machines on bare metal (§multi · docs/host/DESIGN-MULTI-MACHINE.md): the rules of §2-§4, driven by
# keys in QEMU PCs that start our kernel and initramfs (tools/seat-vm.py).  ~1.5 min · seat-check.sh NAME… = only those scenes · three PCs at a time · SEAT_BUILD=1 = make pivot-drm +
# the initramfs first · SEAT_IMG=1 = the disk again (machines one · two · zshare, which has one's disk).
# (while the Manager shows a machine's Setup, «t» names it by that machine)
# The pictures to look at: build/seat-check/all.png
set -u; ONLY="$*"; cd "$(dirname "$0")/.." || exit 2
W=build/seat-check; V=tools/seat-vm.py; INI=experiments/ini/msdoskr/cirrus/bench.ini; mkdir -p $W; F=$W/fail; rm -f $F
if [ "${SEAT_BUILD:-0}" = 1 ]; then { make -j12 pivot-drm && make appliance-initramfs; } > $W/make.log 2>&1 || { tail $W/make.log; exit 1; }; fi
if [ ! -f $W/pc.img ] || [ ! -f $W/stick.img ] || [ "${SEAT_IMG:-0}" = 1 ]; then
    rm -rf $W/inst; N=$(tools/scratch.sh seat-check 400 $$) || exit 1; trap 'rm -rf -- "$N"' EXIT      # (only the disk is kept)
    tools/make-install-dir.sh $N/inst --machine one=$INI --machine two=$INI --machine zshare=$INI --default-manager --no-assets > $W/img.log 2>&1 || { tail $W/img.log; exit 1; }
    sed -i 's/zshare-C.IMG/one-C.IMG/I' $N/inst/machines/zshare/TOPOLOGY*.INI; rm -f $N/inst/disks/zshare-*
    for m in one two; do printf '\n[ports]\nusb_controller = on\nusb_port1 = device\nusb_port2 = device\n' >> $N/inst/machines/$m/SETUP.INI; done     # (auto)
    printf '\n[ports]\nusb_controller = off\n' >> $N/inst/machines/zshare/SETUP.INI; truncate -s 64M $W/stick.img; echo ',,c' | sfdisk -q $W/stick.img
    tools/make-install-disk.sh --install $N/inst --out $W/pc.img --fs ext4 --vol-dir / >> $W/img.log 2>&1 || { tail $W/img.log; exit 1; }
fi
U='grep=manager: screen up'; H='grep=\[seat\] process \d+ has'; SW='ctrl+alt+home'; T='sh=echo $(t up | busybox tr " " "\n" | busybox sort) "|" $(t front)'
# pc NAME APPEND WANT step… — WANT = the «t» lines in order, joined by «;»
pc() {
    local n=$1 app=$2 want=$3 got; shift 3; [[ -z $ONLY || " $ONLY " = *" $n "* ]] || return; rm -rf ${W:?}/$n; $V start $W/$n $W/pc.img $app || { touch $F; return; }
    $V $W/$n "$@" > $W/$n.txt 2>&1; got=$(grep '|' $W/$n.txt | sed 's/ *| */|/' | tr '\n' ';')
    if [ "$got" = "$want" ] && ! grep -q 'not in the log\|still on\|no answer\|qmp:' $W/$n.txt && ! /bin/grep -aq 'Out of memory' $W/$n/ser; then echo "  ok   $n"
    else echo "  ★FAIL $n: $(tr '\n' ' ' < $W/$n.txt)"; echo "        want $want"; touch $F; fi
    kill "$(cat $W/$n/pid)" 2>/dev/null
}
two=("$U" wait=.5 'home ret' "$H@2" wait=4 "$SW" wait=.6 'right ret' wait=.5 ret "$H@3" wait=4)     # Manager, one, two (in front)
pc alone-off osa.machine=one 'one|one;' 'grep=guest runs on' wait=2 "$T" ctrl+alt+end end &
pc alone-dies osa.machine=one 'Manager|Manager;' 'grep=guest runs on' wait=1 'sh=t kill one' "$U" wait=.7 "$T" shot=1 quit &
pc refused "" 'Manager one|one;Manager one|Manager;' "$U" wait=.5 'home ret' "$H@2" wait=3 "$SW" wait=.6 'right ret' wait=.5 'down ret' wait=1 shot=1 "$T" \
    'esc esc' wait=.4 "$SW" wait=.6 ret wait=.8 'home down down ret' wait=1 shot=2 "$T" quit & wait
pc front-off "" 'Manager one two|two;Manager one|one;Manager one|Manager;one|one;' "${two[@]}" "$T" ctrl+alt+end wait=1.5 shot=1 "$T" right ret wait=.8 "$T" 'end ret' wait=1.2 "$T" ctrl+alt+end end &
pc front-dies "" 'Manager one|one;Manager one|one;Manager|Manager;' "${two[@]}" 'sh=t kill two' wait=1.5 shot=1 "$T" ret wait=.8 "$T" 'sh=t kill one' wait=1.5 shot=2 "$T" quit &
pc back-dies "" 'Manager two|two;' "${two[@]}" 'sh=t kill one' wait=1.5 shot=1 "$T" quit & wait
pc computer-off "" 'Manager one two|two;' "${two[@]}" "$SW" wait=.6 'down ret' wait=.6 shot=1 ret wait=1.5 shot=2 esc wait=.5 "$T" ret wait=.6 ret wait=1.5 ret end &
Q='o spc 4 0 2 spc'                                        # DOS debug: a byte to the log port
pc keys "" 'typed|yes;' "$U" wait=.5 'home ret' "$H@2" wait=4 f5 wait=4 'c d spc backslash d o s ret d e b u g ret' wait=.7 "$SW" wait=.6 esc wait=.4 \
    "$Q 7 f ret" 'grep=\x7f' "$SW" wait=.6 ret wait=.8 "$SW" wait=.6 esc wait=.4 ctrl+t wait=1 't o u c h spc slash r u n slash z z ret' wait=.5 \
    'sh=[ -e /run/zz ] && echo "typed|yes"' shot=1 quit &       # after the switcher no key is left down, in the guest or in the Manager
# USB (§multi-usb): who has the stick (disk) and the other device (dev).  uN MACHINE=given|taken… = what they remember of both
u() { echo "sh=for i in $*; do for d in usb:46f4:0001:STICKa:0:131072 dev:08e6:4433:1-0000_00_05.0-2; do echo \"\${i#*=} 0 = \$d\"; done > /host/machines/\${i%%=*}/USBDISKS.INI; done"; }
TU='sh=echo "$(t front)|$(t usb)"'; P="plug=x1,usb-ccid plug=a,$W/stick.img"
pc usb-back "" 'two|one:dev one:disk;Manager|one:dev;one|one:dev one:disk;' "$U" "$(u one=given two=taken)" "${two[@]:1}" wait=3 $P wait=2 shot=1 "$TU" pull=a "$SW" wait=.6 'right ret' wait=1 \
    ${P#* } wait=2 "$TU" "$SW" wait=.6 'right ret' wait=2.5 "$TU" quit &      # hidden in front: at once the one's in the back · the Manager in front: waits for a machine
pc usb-front "" 'two|two:dev two:disk;one|two:dev two:disk;one|one:dev one:disk;' "$U" "$(u one=given two=given)" "${two[@]:1}" wait=3 $P wait=2 "$TU" "$SW" wait=.6 ret wait=1.5 shot=1 "$TU" 'sh=t kill two' wait=3 "$TU" quit & wait
pc usb-new "" 'two|two:disk;one|two:disk;no|record;' "${two[@]}" 'sh=while [ $(busybox cut -d. -f1 /proc/uptime) -lt 21 ]; do busybox sleep 1; done' $P wait=2 "$TU" "$SW" wait=.6 ret wait=1.5 "$TU" \
    'sh=busybox grep -q STICKa /host/machines/one/USBDISKS.INI || echo "no|record"' quit &       # only the machine on the screen decides about a new one
pc usb-none "" 'zshare|two:dev two:disk;' "$U" "$(u two=given)" wait=.5 'home down ret' "$H@2" wait=4 "$SW" wait=.6 'right ret' wait=.5 'down ret' "$H@3" wait=6 $P wait=2 shot=1 "$TU" quit &       # no USB in the one in front
J=ctrl+alt+j; TF='sh=echo "$(t front)|"'                    # the switcher's key, changed while a machine runs: both have the new one at once, and it cannot be off
pc hotkey "" 'Manager|;one|;one|;Manager|;' "$U" wait=.5 'home ret' "$H@2" wait=3 "$SW" wait=.6 ret wait=1 s wait=.3 'ret ret' wait=.3 'down*8 ret' wait=.3 delete wait=.3 shot=1 $J wait=.5 shot=2 ret "$TF" \
    'esc esc esc esc' wait=.3 $J wait=.6 ret wait=1 "$TF" "$SW" wait=.6 ret wait=.6 "$TF" $J wait=.6 ret wait=1 "$TF" quit &
# the kernel's lines in the logs (host/kmsg.c): an error 12 times = 5 lines in every log · the computer's start only in the first program's
KE='sh=busybox mkdir -p /run/m; for i in 1 2 3 4 5 6 7 8 9 10 11 12; do busybox mount -t exfat /dev/nvme0n1p1 /run/m; done 2>/dev/null'
KL() { echo "sh=f=/host/$1/HOSTLOG.TXT; echo \"${1##*/}|\$(busybox grep -c 'kernel. k=.* ERROR .*invalid fs_name' \$f) \$(busybox grep -c 'pid1 start' \$f) \$(busybox grep -c 'messages of this computer' \$f)\""; }
pc kernel-log "" 'one|5 0 1;manager|5 1 0;' "$U" wait=.5 'home ret' "$H@2" wait=3 "$KE" wait=.5 ctrl+alt+l wait=1 "$(KL machines/one)" 'ctrl+alt+s' wait=1 'right*4' wait=.4 shot=1 "$SW" wait=.6 ret wait=1 ctrl+alt+l wait=1 "$(KL manager)" quit &
pc setup "" 'one two|two;one two|one;Manager one|Manager;' "$U" wait=.5 'home ret' "$H@2" wait=3 "$SW" wait=.6 ret wait=1 'home down right' wait=.4 'down ret' wait=2.5 shot=1 "$T" \
    "$SW" wait=.6 ret wait=.8 "$T" "$SW" wait=.6 ret wait=.8 esc wait=2.5 shot=2 "$T" quit &
pc no-manager osa.machine=one 'one|one;Manager one|Manager;Manager one|one;' 'grep=guest runs on' wait=3 "$T" "$SW" wait=.6 shot=1 'down ret' "$U" wait=1 shot=2 "$T" "$SW" wait=.6 ret wait=.8 "$T" quit & wait
# Del in the switcher · a full computer
pc del-machine "" 'Manager one two|two;Manager two|two;Manager|Manager;' "${two[@]}" "$SW" wait=.6 delete wait=.4 shot=1 'esc' wait=.3 "$T" delete wait=.3 shot=2 'up ret' wait=2 "$T" \
    'left left' wait=.2 'home delete' wait=.3 'up ret' wait=2 "$T" quit &       # DOS does not know the button: «Turn Off» alone, asked once · the one in the back, then the one in front
pc del-manager "" 'one two|two;one two|two;' "${two[@]}" "$SW" wait=.6 'right' wait=.3 shot=1 delete wait=1.5 shot=2 "$T" esc wait=.5 "$T" quit &
SMP=2 pc cores osa.machine=one 'one|one;one two|two;' 'grep=guest runs on' wait=3 "$SW" wait=.6 'end ret' wait=.6 ret wait=.8 shot=1 "$T" esc wait=.4 ret wait=.6 'up ret' "$H@2" wait=3 "$T" quit & wait
SMP=2 pc cores-manager "" 'Manager one|Manager;Manager one two|two;' "$U" wait=.5 'home ret' "$H@2" wait=3 "$SW" wait=.6 ret wait=1 'home down ret' wait=.8 shot=1 "$T" 'up ret' "$H@3" wait=3 "$T" quit &
pc off-manager "" 'Manager|Manager;' "$U" wait=.5 'home ret' "$H@2" wait=3 "$SW" wait=.6 ret wait=1 'home right' wait=.4 'down ret' wait=.5 shot=1 'up' wait=.3 shot=2 'ret' wait=2 "$T" quit & wait
# two monitors: the second one goes with the machine and its signal never stops (OFF = looks, every 5 ms, that found it dark after it was first lit)
D2="sh=sed -i '/^\[devices\]/a video2 = bochs_display' /host/machines/two/SETUP.INI"
LK='sh=(while :; do [ "$(cat /sys/class/drm/card0-Virtual-2/enabled)" = enabled ] && s=on || s=off; [ "$s" = "$l" ] || echo $s; l=$s; busybox usleep 5000; done > /run/dark) > /dev/null 2>&1 &'
OF='sh=n=$(busybox grep -c off /run/dark); [ "$n" != 0 ] && [ "$(busybox tail -n 1 /run/dark)" = on ] && n=first; echo "off|$n"'
hd() { local n=$1 want=$2; shift 2; HEADS=2 pc $n video=Virtual-2:1280x800e "$want" "$U" "$D2" "$@" "${two[@]:1:4}" "$LK" "${two[@]:5}" wait=1 shot2=1 "$SW" wait=.6 ret wait=1.5 shot2=2 "$SW" wait=.6 ret wait=1.5 "$SW" wait=.6 'right ret' wait=1.5 shot2=3 "$T" "$OF" quit; }
hd heads 'Manager one two|Manager;off|0;' &
hd heads-dark 'Manager one two|Manager;off|first;' 'sh=f=/host/$(busybox grep -o "manager/hosts/[^ ]*ini" /host/manager/HOSTLOG.TXT | busybox head -1); busybox mkdir -p ${f%/*}; echo "[display]" > $f; echo "log_spare_monitors = off" >> $f' &
wait       # (the GPU's path: GL=1 with a disk that has boot/MESA — none here)
tools/shots.sh $W/all.png $(ls -d $W/{alone-dies,usb-back,usb-front,usb-none,refused,front-off,front-dies,back-dies,computer-off,hotkey,setup,no-manager,keys,del-machine,del-manager,cores,cores-manager,off-manager}/[12].png) >/dev/null 2>&1
if [ -e $F ]; then echo "SEAT: FAIL"; exit 1; fi; echo "SEAT: OK (look at $W/all.png)"
