#!/usr/bin/env bash
# tools/bm-install-qemu-test.sh — §bm-install through the user's path, no root: a boot USB (made by osa-install) starts a PC that has
# Windows + Linux volumes, the Manager's «Install on This Computer» is driven by keys, the USB comes out and the PC starts again.
#   1 install into the NTFS volume → files, boot order, start without the USB      2 cancel half way on the ext4 volume → nothing left
#   3 move the install to the other disk volume: cancelled → as it was · done → it starts from there, with the CD that lay on the old
#     volume in its drive · moved back (the kept old folder goes aside) and the old folder deleted
# Wants build/payload (make install-payload) and build/usb/seed (make usb-seed) — a «default» machine, a GAMES folder.  ~2.5 min (MOVE=0: without 3).
# The pictures to look at: build/bm-install/{one,two}/all.png
set -uo pipefail
cd "$(dirname "$0")/.."; B=build/bm-install; S=${SEED:-build/usb/seed}; mkdir -p $B; rm -rf $B/go3 $B/mv? $B/one $B/two $B/again $B/more; F=$B/fail; rm -f $F
ok() { if "${@:2}"; then echo "  ok   $1"; else echo "  ★FAIL $1"; touch $F; fi; }
for m in default; do [ -d "$S/machines/$m" ] && [ -d "$S/GAMES" ] || { echo "no seed in $S (a machine «default» and a folder GAMES)"; exit 2; }; done
tools/bm-install-pc.sh $B/one.img & tools/bm-install-pc.sh $B/two.img &
tools/usb-write-test.sh --bare-metal --size-mb 4096 --seed "$S" $B/usb.img > $B/usb.log 2>&1 || { echo "no USB: $B/usb.log"; exit 1; }
wait; for i in 2 3 4; do cp --sparse=always $B/usb.img $B/usb$i.img; done
part() { python3 - "$1" "$2" "$B/$3" <<'P'
import json, subprocess as s, sys
p = json.loads(s.run(['sfdisk', '-J', sys.argv[1]], capture_output=True, text=True).stdout)['partitiontable']['partitions'][int(sys.argv[2]) - 1]
s.run(['dd', 'if=' + sys.argv[1], 'of=' + sys.argv[3], 'bs=4M', f"skip={p['start']*512}", f"count={p['size']*512}", 'iflag=skip_bytes,count_bytes', 'conv=sparse', 'status=none'], check=True)
P
}
order() { python3 - "$1" <<'P'
import re, sys                                  # the last live BootOrder of OVMF's variable store (state 0x3f = live)
b = open(sys.argv[1], 'rb').read(); r = ''
for m in re.finditer('BootOrder\0'.encode('utf-16le'), b):
    h = m.start() - 60; n = int.from_bytes(b[h+40:h+44], 'little')
    if b[h+2] == 0x3f: r = b[m.end():m.end()+n].hex()
print(r)
P
}
GO="wait=4|down*5 ret|wait=5|still=8"; IFS='|' read -ra GO <<< "$GO"
one() {
    tools/bm-vm.py $B/one $B/one.img $B/usb.img -- "${GO[@]}" shot=1 i wait=2 shot=2 ret wait=2 shot=3 ret wait=.5 shot=4 ret wait=.5 shot=5 ret wait=3 still=20 shot=6 ret off
    mkdir $B/again; cp $B/one/vars $B/again/vars; cp --sparse=always $B/one.img $B/look.img
    if [ "${MOVE:-1}" != 0 ]; then cp --sparse=always $B/look.img $B/mv.img; cp $B/one/vars $B/v0; touch $B/go3; fi
    tools/bm-vm.py $B/again $B/one.img -- wait=5 shot=7 wait=11 still=10 shot=8 & 
    part $B/look.img 2 n; part $B/look.img 1 e; local o; o=$(order $B/one/vars); echo "  boot order $o"
    ok "USB, then ours last in the boot order" test "${o: -4}" = 0400
    ok "our GRUB on the ESP, Microsoft's kept" sh -c "mdir -b -i $B/e ::/EFI/OSAdapter | grep -q grubx64 && mdir -b -i $B/e ::/EFI/Microsoft/Boot | grep -q bootmgfw"
    [ ! -d "$S/drivers" ] || (cd "$S" && find drivers -type f) | while read -r f; do ok "$f" sh -c 'ntfscat -f "$1" "/OS Adapter/$3" | cmp -s - "$2/$3"' x $B/n "$S" "$f"; done
    ok "the machine's disk is the USB's" sh -c "ntfscat -f $B/n '/OS Adapter/disks/default-C.IMG' | cmp -s - $S/disks/default-C.IMG"
    (cd "$S" && find GAMES -type f) > $B/media
    while read -r f; do ok "$f" sh -c 'ntfscat -f "$1" "/OS Adapter/disks/$3" | cmp -s - "$2/$3"' x $B/n "$S" "$f"; done < $B/media
    ok "the NTFS volume is clean" sh -c "ntfsfix -n $B/n | grep -q 'processed successfully'"
    wait; rm -f $B/n $B/e
    # §ins-change: the USB again - it says OS Adapter is there and asks, no disk to choose; nothing is picked; one machine is added
    part $B/one.img 1 e0; tools/bm-vm.py $B/more $B/one.img $B/usb.img -- "${GO[@]}" i wait=2 shot=9 ret wait=2 shot=10 "up*2 ret" wait=.5 "down*2 ret" wait=.5 ret wait=.5 shot=11 ret wait=3 still=20 shot=12 ret off
    part $B/one.img 3 x1; part $B/one.img 1 e1; part $B/one.img 2 n1
    ok "changed: only there" sh -c "! debugfs -R 'ls -l /var/lib' $B/x1 2>/dev/null | grep -q os-adapter"
    ok "changed: the machine was added beside the first" sh -c "ntfsls -p '/OS Adapter/machines' $B/n1 | sort | tr '\\n' : | grep -q 'default:default 2:'"
    ok "changed: the first one's disk is as it was" sh -c "ntfscat -f $B/n1 '/OS Adapter/disks/default-C.IMG' | cmp -s - $S/disks/default-C.IMG"
    ok "changed: both in the menu, the same install" sh -c "mcopy -n -i $B/e1 ::/EFI/OSAdapter/menu.cfg - | grep -q 'default 2' && mcopy -n -i $B/e0 ::/EFI/OSAdapter/grub.cfg - > $B/c0 && mcopy -n -i $B/e1 ::/EFI/OSAdapter/grub.cfg - | cmp -s - $B/c0"
    rm -f $B/n1
    rm -f $B/x1 $B/e0 $B/e1 $B/c0 $B/look.img; tools/shots.sh $B/one/all.png $B/one/[1-6].png $B/again/[78].png $B/more/9.png $B/more/1[012].png
}
two() {
    BPS=60000000 tools/bm-vm.py $B/two $B/two.img $B/usb2.img -- "${GO[@]}" i wait=2 "down ret" wait=2 ret wait=.3 ret wait=.3 shot=1 ret wait=4 shot=2 ret wait=.4 shot=3 wait=12 shot=4
    part $B/two.img 3 x; part $B/two.img 1 y
    ok "cancelled: no folder left" sh -c "! debugfs -R 'ls -l /var/lib' $B/x 2>/dev/null | grep -q os-adapter"
    ok "cancelled: the ext4 volume is clean" sh -c "e2fsck -fn $B/x >/dev/null 2>&1"
    ok "cancelled: nothing on the ESP" sh -c "! mdir -b -i $B/y ::/EFI | grep -q OSAdapter"
    rm -f $B/x $B/y; tools/shots.sh $B/two/all.png $B/two/[1-4].png
}
put() { python3 - "$1" "$2" "$B/$3" <<'P'
import json, subprocess as s, sys
p = json.loads(s.run(['sfdisk', '-J', sys.argv[1]], capture_output=True, text=True).stdout)['partitiontable']['partitions'][int(sys.argv[2]) - 1]
s.run(['dd', 'if=' + sys.argv[3], 'of=' + sys.argv[1], 'bs=4M', f"seek={p['start']*512}", 'oflag=seek_bytes', 'conv=notrunc', 'status=none'], check=True)
P
}
# §ins-move — the PC as `one` left it after the first install (NTFS volume), beside the others
three() {
    local I=$B/mv.img U="/OS Adapter" L=/var/lib/os-adapter g u
    until [ -e $B/go3 ]; do sleep .5; [ $SECONDS -lt 400 ] || { touch $F; return; }; done
    g=$(sfdisk --part-uuid $I 2); part $I 2 m2; part $I 3 m3; u=$(blkid -p -s UUID -o value $B/m2)
    head -c 3000000 /dev/urandom > $B/game.iso; ntfscp -f -q $B/m2 $B/game.iso /game.iso
    ntfscat -f $B/m2 "$U/machines/default/TOPOLOGY.INI" | grep -v '^\[cd\.' > $B/topo; printf '\n[cd.0]\nide = secondary_master\nimage = gpt:%s:/game.iso\n' "$g" >> $B/topo
    ntfscp -f -q $B/m2 $B/topo "$U/machines/default/TOPOLOGY.INI"
    printf "# c\nOSA_INSTALL_DIR='/mnt/win/OS Adapter'\nOSA_VOL_UUID='%s'\nOSA_VOL_REL='/OS Adapter'\nOSA_BOOT_UUID='x'\nOSA_GRUB_MENU='yes'\n" "$u" > $B/conf; printf 'UUID=%s /mnt/win ntfs3 defaults 0 0\n' "$u" > $B/fstab
    debugfs -w -R 'mkdir /etc/default' $B/m3 2>/dev/null; debugfs -w -R "write $B/conf /etc/default/os-adapter" $B/m3 >/dev/null 2>&1; debugfs -w -R "write $B/fstab /etc/fstab" $B/m3 >/dev/null 2>&1
    put $I 2 m2; put $I 3 m3; part $I 1 g0; mcopy -n -i $B/g0 ::/EFI/OSAdapter/grub.cfg - > $B/c3
    for i in a x; do mkdir $B/mv$i; cp $B/v0 $B/mv$i/vars; done; cp --sparse=always $I $B/mvx.img
    ext() { debugfs -R "cat $2" "$1" 2>/dev/null; }
    ( BPS=40000000 tools/bm-vm.py $B/mvx $B/mvx.img $B/usb4.img -- "${GO[@]}" i wait=3 "down ret" wait=.5 ret wait=.5 ret wait=5 shot=1 ret wait=.5 shot=2 wait=12 shot=3
      part $B/mvx.img 3 y3; part $B/mvx.img 1 y1; part $B/mvx.img 2 y2
      ok "move cancelled: it was copying" test "$(dumpe2fs -h $B/y3 2>/dev/null | awk '/Lifetime writes/ {print ($4=="GB"?1024:1)*$3}')" -gt 100
      ok "move cancelled: nothing left there" sh -c "! debugfs -R 'ls -l /var/lib' $B/y3 2>/dev/null | grep -q os-adapter"
      ok "move cancelled: the boot menu and the install are as they were" sh -c "mcopy -n -i $B/y1 ::/EFI/OSAdapter/grub.cfg - | cmp -s - $B/c3 && ntfscat -f $B/y2 '$U/OSADAPTER.INI' | grep -q '^id'"
      rm -f $B/y? ) &
    tools/bm-vm.py $B/mva $I $B/usb3.img -- "${GO[@]}" i wait=3 shot=1 "down ret" wait=.5 shot=2 ret wait=.5 shot=3 ret wait=3 still=60 shot=4 ret off
    part $I 1 m1; part $I 2 m2; part $I 3 m3
    ok "moved: the marker there, the old one set aside" sh -c "ntfscat -f $B/m2 '$U/OSADAPTER.OLD' | grep -q '^id' && ! ntfscat -f $B/m2 '$U/OSADAPTER.INI' >/dev/null 2>&1"
    ok "moved: the same id"           test "$(ext $B/m3 $L/OSADAPTER.INI | grep '^id')" = "$(ntfscat -f $B/m2 "$U/OSADAPTER.OLD" | grep '^id')"
    ok "moved: the disk"              sh -c "debugfs -R 'cat $L/disks/default-C.IMG' $B/m3 2>/dev/null | cmp -s - $S/disks/default-C.IMG"
    ok "moved: the CD in the drive came along" sh -c "debugfs -R 'cat $L/disks/game.iso' $B/m3 2>/dev/null | cmp -s - $B/game.iso && debugfs -R 'cat $L/machines/default/TOPOLOGY.INI' $B/m3 2>/dev/null | grep -qx 'image = pool:/game.iso'"
    ok "moved: that Linux knows the new place" sh -c "debugfs -R 'cat /etc/default/os-adapter' $B/m3 2>/dev/null > $B/mconf; grep -qx \"OSA_INSTALL_DIR='$L'\" $B/mconf && grep -qx \"OSA_VOL_REL='$L'\" $B/mconf && grep -q $(blkid -p -s UUID -o value $B/m3) $B/mconf && grep -qx \"OSA_GRUB_MENU='yes'\" $B/mconf"
    ok "moved: the boot menu looks there" sh -c "mcopy -n -i $B/m1 ::/EFI/OSAdapter/grub.cfg - | grep -q $(blkid -p -s UUID -o value $B/m3)"
    ok "moved: the ext4 volume is clean" sh -c "e2fsck -fn $B/m3 >/dev/null 2>&1"
    ok "moved: the boot order stays"  test "$(order $B/mva/vars)" = "$(order $B/v0)"
    # without the USB it starts · then back to the first volume, where the old folder still is
    mkdir $B/mvb $B/mvc $B/mvd; cp $B/mva/vars $B/mvb/vars; cp $B/mva/vars $B/mvc/vars; cp --sparse=always $I $B/mvb.img
    tools/bm-vm.py $B/mvb $B/mvb.img -- wait=16 still=10 shot=5 &
    tools/bm-vm.py $B/mvc $I $B/usb3.img -- "${GO[@]}" i wait=3 "down ret" wait=.5 shot=6 ret wait=.5 ret wait=3 still=60 "down ret" wait=.5 shot=7 ret wait=2 still=20 shot=8 ret off
    part $I 2 m2; part $I 3 m3
    ok "moved back: the folder has its name, the kept one is aside" sh -c "ntfscat -f $B/m2 '$U/OSADAPTER.INI' | grep -q '^id' && ntfscat -f $B/m2 '$U.old/OSADAPTER.OLD' | grep -q '^id'"
    ok "moved back: the disk, the CD" sh -c "ntfscat -f $B/m2 '$U/disks/default-C.IMG' | cmp -s - $S/disks/default-C.IMG && ntfscat -f $B/m2 '$U/disks/game.iso' | cmp -s - $B/game.iso"
    ok "moved back: that Linux finds it by its fstab" sh -c "debugfs -R 'cat /etc/default/os-adapter' $B/m3 2>/dev/null | grep -qx \"OSA_INSTALL_DIR='/mnt/win/OS Adapter'\""
    ok "the old folder is deleted"    sh -c "! debugfs -R 'ls -l /var/lib' $B/m3 2>/dev/null | grep -q os-adapter"
    cp $B/mvc/vars $B/mvd/vars; tools/bm-vm.py $B/mvd $I -- wait=16 still=10 shot=9; wait
    tools/shots.sh $B/mva/all.png $B/mva/[1-4].png $B/mvb/5.png $B/mvc/[678].png $B/mvd/9.png $B/mvx/[123].png
    rm -f $B/m? $B/g0 $B/c3 $B/topo $B/mconf $B/conf $B/fstab $B/mv*.img $B/usb[34].img $B/v0 $B/go3
}
one > $B/one.txt 2>&1 & two > $B/two.txt 2>&1 & { [ "${MOVE:-1}" = 0 ] || three; } > $B/three.txt 2>&1 & wait; cat $B/one.txt $B/two.txt $B/three.txt
if [ -e $F ]; then echo "BM-INSTALL: FAIL"; exit 1; fi; echo "BM-INSTALL: OK (look at $B/one/all.png — the copied machine started without the USB, then the installation changed)"
