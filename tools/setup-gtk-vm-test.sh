#!/usr/bin/env bash
# tools/setup-gtk-vm-test.sh — build «OS Adapter Setup» (GTK4) on Ubuntu 24.04 and shoot its pages
# (DESIGN-INSTALL-LAYOUT.md 2 단계).  This box has no GTK4 headers; the Ubuntu VM gets them.
#
#   tools/setup-gtk-vm-test.sh [DEB]     → build/setup-gtk/osa-setup (the binary, for the package)
#                                          build/setup-gtk/shots-{en,ko,auto}/NN-page.png · build.log · run.log
# The VM (tools/deb-vm-test.sh's image) installs libgtk-4-dev · Xvfb · fonts (the Windows
# helper is tools/win-build.sh's), builds src/install/osa_setup_gtk.c
# against the installer core, then under Xvfb: OSA_SETUP_SHOTS walks every page (① then ② — a blank
# removable USB stick is attached so ② has one; shots never write), in English and Korean; then
# OSA_SETUP_AUTO=install goes through ① with the defaults and installs for real (root in the VM).
set -euo pipefail
cd "$(dirname "$0")/.."
DEB=${1:-build/os-adapter_$(tools/osa-version.sh)-1_amd64.deb}
V=build/vmtest
[ -f "$V/noble.img" ] || { echo "setup-gtk-vm-test: no $V/noble.img (tools/deb-vm-test.sh header)" >&2; exit 1; }
rm -rf -- build/setup-gtk build/vmtest/gtk
W=$V/gtk
SRC=$(tools/scratch.sh setup-gtk 400 $$); trap 'rm -rf -- "$SRC"' EXIT
mkdir -p "$W/seed" "$SRC/src/install" "$SRC/src/ui" "$SRC/po" build/setup-gtk
cp src/install/*.c src/install/*.h src/install/*.inc "$SRC/src/install/"
cp src/ui/version.h "$SRC/src/ui/"           # osi.h: OSA_VERSION
mkdir -p "$SRC/src/config"; cp src/config/machine_order.h "$SRC/src/config/"      # osi_core.c: §mach-order
cp po/ko.po "$SRC/po/"
cp "$DEB" "$SRC/os-adapter.deb"
truncate -s 512M "$W/xfer.ext4"
mkfs.ext4 -q -F -L OSAXFER -d "$SRC" "$W/xfer.ext4"
# the packages the script below installs — in the disk already (tools/vm-base.sh); cache=unsafe below: the disks are thrown away
BASE=$(tools/vm-base.sh gtk libgtk-4-dev build-essential xvfb gettext fonts-dejavu-core fonts-noto-cjk udisks2 dosfstools exfatprogs \
       fdisk tpm2-tools cryptsetup)
qemu-img create -q -f qcow2 -b "$BASE" -F qcow2 "$W/disk.qcow2" 12G
truncate -s 2G "$W/stick.img"
truncate -s 3G "$W/second.ext4"; mkfs.ext4 -q -F -L Second "$W/second.ext4"      # §ins-move: the other disk
truncate -s 96M "$W/phys.img"          # «a passthrough disk» for OS Adapter Disks
truncate -s 64M "$W/luks.img"          # §luks-tpm — a LUKS disk with a TPM key on PCR 7+8 (update-grub changes 8): the warning page

cat > "$W/seed/meta-data" <<'EOF'
instance-id: osa-gtktest
local-hostname: osa-gtktest
EOF
cat > "$W/seed/user-data" <<'EOF'
#cloud-config
password: osa
chpasswd: { expire: false }
write_files:
  - path: /root/gtktest.sh
    permissions: '0755'
    content: |
      #!/bin/sh
      say() { echo "GTKTEST: $*" > /dev/ttyS0; }
      mkdir -p /x && mount -L OSAXFER /x
      cd /x
      say "apt"
      apt-get update -q > /x/apt.log 2>&1
      DEBIAN_FRONTEND=noninteractive apt-get install -y -q libgtk-4-dev build-essential xvfb gettext \
          fonts-dejavu-core fonts-noto-cjk udisks2 dosfstools exfatprogs fdisk tpm2-tools cryptsetup >> /x/apt.log 2>&1 || { say "FAIL apt"; poweroff; }
      LK=/dev/disk/by-id/virtio-osaluks
      echo -n luks12345 | cryptsetup luksFormat --type luks2 -q $LK - && \
          PASSWORD=luks12345 systemd-cryptenroll --tpm2-device=auto --tpm2-pcrs=7+8 $LK > /x/luks.log 2>&1; say "luks-tpm enrol rc=$?"
      say "build"
      gcc -O2 -Wall -Wextra -Isrc -DOSA_LOCALEDIR='"/usr/share/locale"' -o /x/osa-setup \
          src/install/osa_setup_gtk.c src/install/osi_core.c src/install/osi_linux.c \
          $(pkg-config --cflags --libs gtk4) > /x/build.log 2>&1 || { say "FAIL build"; cat /x/build.log > /dev/ttyS0; poweroff; }
      dpkg -i /x/os-adapter.deb > /x/dpkg.log 2>&1
      # after dpkg: the package's own ko .mo would otherwise replace the one from this tree's po/ko.po
      mkdir -p /usr/share/locale/ko/LC_MESSAGES
      msgfmt -o /usr/share/locale/ko/LC_MESSAGES/os-adapter.mo po/ko.po >> /x/build.log 2>&1
      say "shots"
      Xvfb :1 -screen 0 1280x800x24 > /dev/null 2>&1 &
      sleep 2
      export DISPLAY=:1 GSK_RENDERER=cairo NO_AT_BRIDGE=1
      mkdir -p /x/shots-en /x/shots-ko /x/shots-auto /x/shots-sb
      LANG=C.UTF-8 OSA_SETUP_SHOTS=/x/shots-en timeout 120 /x/osa-setup > /x/run.log 2>&1
      mkdir -p "/x/Old Place"; printf '[install]\nid = 00000000-0000-4000-8000-00000000000a\nversion = 0.7\n' > "/x/Old Place/OSADAPTER.INI"   # §ins-change: one that this Linux did not make
      LANG=C.UTF-8 OSA_SETUP_KO=1 OSA_SETUP_SHOTS=/x/shots-ko timeout 120 /x/osa-setup >> /x/run.log 2>&1
      LANG=C.UTF-8 OSA_SETUP_KO=1 OSA_SETUP_SB=1 OSA_SETUP_SHOTS=/x/shots-sb timeout 120 /x/osa-setup >> /x/run.log 2>&1
      mkdir -p /x/shots-unsigned; LANG=C.UTF-8 OSA_SETUP_KO=1 OSA_SETUP_SB=unsigned OSA_SETUP_SHOTS=/x/shots-unsigned timeout 60 /x/osa-setup >> /x/run.log 2>&1
      # §usb-busy: a program with a folder of the stick open — said before anything is erased; gone → the stick is written
      S=/dev/$(lsblk -dno NAME,TRAN | awk '$2=="usb"{print $1; exit}'); mkfs.vfat -I -n STICK $S >> /x/run.log 2>&1; mkdir -p "/media/my stick" /x/shots-usbbusy /x/shots-usb; mount $S "/media/my stick"; echo keep > "/media/my stick/KEEP.TXT"
      (cd "/media/my stick" && exec sleep 600) & sleep 1
      LANG=C.UTF-8 OSA_SETUP_KO=1 OSA_SETUP_SHOTS=/x/shots-usbbusy OSA_SETUP_AUTO=usb timeout 100 /x/osa-setup >> /x/run.log 2>&1
      ls /x/shots-usbbusy | grep -q summary-busy && ! ls /x/shots-usbbusy | grep -q done && ! osa-install usb --device $S --payload /usr/share/os-adapter/payload --yes > /x/usbbusy.log 2>&1 && grep -q 'sleep is using' /x/usbbusy.log && [ -f "/media/my stick/KEEP.TXT" ] && say "usb: busy is said, nothing erased" || say "FAIL usb busy"
      kill $!; wait $! 2>/dev/null
      LANG=C.UTF-8 OSA_SETUP_KO=1 OSA_SETUP_SHOTS=/x/shots-usb OSA_SETUP_AUTO=usb timeout 400 /x/osa-setup >> /x/run.log 2>&1
      ls /x/shots-usb | grep -q done && [ "$(lsblk -no FSTYPE $S | grep -c .)" = 2 ] && [ "$(blkid -o value -s LABEL ${S}1)" = OSA-EFI ] && say "usb: written once it was free" || say "FAIL usb write"
      umount ${S}?* 2>/dev/null; wipefs -qa ${S}2 ${S}1 $S; blockdev --rereadpt $S; udevadm settle      # blank again: the tests below look for installs
      rm -r "/x/Old Place"
      mkdir -p /x/shots-unsigned2; LANG=C.UTF-8 OSA_SETUP_KO=1 OSA_SETUP_SB=unsigned OSA_SETUP_SHOTS=/x/shots-unsigned2 timeout 60 /x/osa-setup >> /x/run.log 2>&1
      ls /x/shots-unsigned | grep -q 'there' && ls /x/shots-unsigned2 | grep -q 'unsigned' && ! ls /x/shots-unsigned /x/shots-unsigned2 | grep -q 'volume\|boot\|summary' && say "unsigned: said on the first page, nothing more asked" || say "FAIL unsigned"
      say "auto install"
      say "luks-tpm before: $(osa-install luks-tpm | grep -c 'PCR 8')"
      LANG=C.UTF-8 OSA_SETUP_SHOTS=/x/shots-auto OSA_SETUP_AUTO=install timeout 300 /x/osa-setup >> /x/run.log 2>&1
      ls -la /var/lib/os-adapter >> /x/run.log 2>&1
      grep -q "OSAdapter/menu.cfg" /boot/grub/grub.cfg && [ -f /boot/efi/EFI/OSAdapter/grubx64.efi ] && efibootmgr | grep -q "OS Adapter" &&
          say "installed: firmware entry + GRUB menu" || say "FAIL install"
      # §ins-change: again — it says so, no volume or folder is asked, the same folder is changed
      ID0=$(grep '^id' /var/lib/os-adapter/OSADAPTER.INI); sed -i "s/^OSA_GRUB_MENU=.*/OSA_GRUB_MENU='no'/" /etc/default/os-adapter; mkdir -p /x/shots-change /var/lib/os-adapter/machines/Keep; : > /var/lib/os-adapter/boot/STALE
      LANG=C.UTF-8 OSA_SETUP_KO=1 OSA_SETUP_SHOTS=/x/shots-change OSA_SETUP_AUTO=install timeout 300 /x/osa-setup >> /x/run.log 2>&1
      [ "$(grep '^id' /var/lib/os-adapter/OSADAPTER.INI)" = "$ID0" ] && [ ! -e /var/lib/os-adapter/boot/STALE ] && [ -d /var/lib/os-adapter/machines/Keep ] && grep -q "OSA_GRUB_MENU='no'" /etc/default/os-adapter &&
          ls /x/shots-change | grep -q there && ! ls /x/shots-change | grep -q 'volume\|folder' && [ "$(efibootmgr | grep -c 'OS Adapter')" = 1 ] && say "changed: the same install, its choices kept" || say "FAIL change"
      # §ins-move: refused while a machine runs · cancelled · moved, the old folder deleted · moved back by the tool
      mkdir -p /second /x/shots-mbusy /x/shots-move && mount -L Second /second
      O=/var/lib/os-adapter; D=/second/os-adapter; C=/boot/efi/EFI/OSAdapter; mkdir -p $O/disks; head -c 300000000 /dev/urandom > $O/disks/R.IMG; printf '[hdd.0]\nide = primary_master\nimage = R.IMG\n[cd.0]\nide = secondary_master\nimage = gpt:%s:/root/cd one.iso\n' $(lsblk -no PARTUUID $(findmnt -no SOURCE /)) > $O/machines/Keep/TOPOLOGY.INI
      echo a-cd > "/root/cd one.iso"; H=$(md5sum < $O/disks/R.IMG); cp $C/grub.cfg /tmp/g0; B0=$(efibootmgr | grep -v BootCurrent)
      mv_() { LANG=C.UTF-8 OSA_SETUP_KO=1 OSA_SETUP_SHOTS=/x/$1 OSA_SETUP_AUTO=$2 timeout 300 /x/osa-setup >> /x/run.log 2>&1; }
      META_MOUNT=$O/machines/Keep sleep 300 & mv_ shots-mbusy move
      ls /x/shots-mbusy | grep -q busy && ! ls /x/shots-mbusy | grep -q volume && ! osa-install move --payload /usr/share/os-adapter/payload --from $O --dest $D > /x/busy.log 2>&1 && grep -q 'Keep is using' /x/busy.log && say "move: refused while «Keep» runs" || say "FAIL move busy"
      kill $!; wait $! 2>/dev/null; sleep 300 3>> $O/disks/R.IMG & osa-install move --payload /usr/share/os-adapter/payload --from $O --dest $D > /x/busy2.log 2>&1; grep -q 'sleep is using' /x/busy2.log && say "move: refused while a program has a disk open" || say "FAIL move open file"
      kill $!; wait $! 2>/dev/null
      for n in 1 2 3 4 5; do         # each condition by its name: a missing picture is not a broken cancel
          P=/x/shots-mcancel$n; mkdir -p $P; mv_ shots-mcancel$n move-cancel; bad=
          [ ! -e $D ] || bad="$bad new-folder-left"
          cmp -s $C/grub.cfg /tmp/g0 || bad="$bad boot-menu-changed"
          [ -f $O/OSADAPTER.INI ] && [ "$(md5sum < $O/disks/R.IMG)" = "$H" ] || bad="$bad old-folder-damaged"
          ls $P | grep -q run || bad="$bad no-run-picture"
          ! ls $P | grep -q moved || bad="$bad moved-anyway"
          [ -z "$bad" ] && say "move cancelled $n: as it was" || say "FAIL move cancel $n:$bad"
      done
      say "empty pictures: $(grep -c '^shot .*: empty' /x/run.log)"
      # used while it is copied: noticed before the boot menu changes
      osa-install move --payload /usr/share/os-adapter/payload --from $O --dest $D > /x/used.log 2>&1 & while [ ! -e $D/disks ]; do sleep .02; done; echo x > $O/machines/Keep/NEW.TXT; wait $!; grep -q 'was used while' /x/used.log && [ ! -e $D ] && cmp $C/grub.cfg /tmp/g0 && say "move: a use meanwhile is noticed" || say "FAIL move used"
      mv_ shots-move move
      [ ! -e $O ] && [ "$(grep '^id' $D/OSADAPTER.INI)" = "$ID0" ] && [ "$(md5sum < $D/disks/R.IMG)" = "$H" ] && grep -q "OSA_INSTALL_DIR='$D'" /etc/default/os-adapter && grep -q "OSA_GRUB_MENU='no'" /etc/default/os-adapter &&
          [ "$(cat "$D/disks/root/cd one.iso" 2>/dev/null || find $D/disks -name 'cd one.iso' -exec cat {} +)" = a-cd ] && grep -q 'image = pool:/.*cd one.iso' $D/machines/Keep/TOPOLOGY.INI && grep -q "$(blkid -s UUID -o value $(findmnt -no SOURCE /second))" $C/grub.cfg && [ "$(efibootmgr | grep -v BootCurrent)" = "$B0" ] &&
          say "moved: the install, its CD, the boot menu; the old folder deleted" || say "FAIL moved"
      osa-install move --payload /usr/share/os-adapter/payload --from $D --dest $O >> /x/run.log 2>&1; [ -f $O/OSADAPTER.INI ] && [ -f $D/OSADAPTER.OLD ] && cmp $C/grub.cfg /tmp/g0 && ! osa-install move-forget --dest $O >> /x/run.log 2>&1 && osa-install move-forget --dest $D >> /x/run.log 2>&1 && [ ! -e $D ] && [ -d $O/machines/Keep ] && say "moved back" || say "FAIL move back"
      rm -f $O/disks/R.IMG; umount /second
      osa-install grub-linux --dest /var/lib/os-adapter --grub-menu yes >> /x/run.log 2>&1; rm -r /var/lib/os-adapter/machines/Keep
      say "disks: build"
      gcc -O2 -Wall -Wextra -Isrc -DOSA_LOCALEDIR='"/usr/share/locale"' -o /x/osa-disks \
          src/install/osa_disks_gtk.c src/install/osi_core.c src/install/osi_linux.c src/install/osi_disks.c \
          $(pkg-config --cflags --libs gtk4) > /x/build-disks.log 2>&1 || { say "FAIL disks build"; cat /x/build-disks.log > /dev/ttyS0; }
      # a machine with one disk: an MBR + a FAT16 partition with a file in it (as a DOS machine's C:)
      I=/var/lib/os-adapter
      mkdir -p $I/machines/DOS $I/machines/Win98 $I/disks
      truncate -s 64M $I/disks/DOS-C.IMG
      echo 'start=2048, type=6, bootable' | sfdisk -q $I/disks/DOS-C.IMG >> /x/disks.log 2>&1
      L=$(losetup -fP --show $I/disks/DOS-C.IMG); udevadm settle; for i in 1 2 3 4 5 6 7 8 9 10; do [ -b ${L}p1 ] && break; sleep 0.3; done
      mkfs.vfat -F 16 -n DOSDISK ${L}p1 >> /x/disks.log 2>&1
      mkdir -p /mnt/t && mount ${L}p1 /mnt/t && echo "hello from the guest disk" > /mnt/t/README.TXT && umount /mnt/t; losetup -d $L
      printf '[hdd.0]\nide = primary_master\nimage = DOS-C.IMG\n' > $I/machines/DOS/TOPOLOGY.INI
      truncate -s 32M $I/disks/EMPTY.IMG     # a disk with nothing on it: Mount must say so and leave no loop device
      # a passthrough disk (the VM's second disk, /dev/vdc — an MBR disk with signature 1234ABCD and a FAT partition):
      # found by its signature, mounted as it is (no loop device)
      P=$(lsblk -dnpo PATH,SIZE | awk '$2=="96M"{print $1}')
      echo "label: dos\nlabel-id: 0x1234abcd\nstart=2048, type=6" | sed 's/\\n/\n/g' | sfdisk -q $P >> /x/disks.log 2>&1
      udevadm settle; mkfs.vfat -F 16 -n PHYSDISK ${P}1 >> /x/disks.log 2>&1
      mount ${P}1 /mnt/t && echo "hello from the physical disk" > /mnt/t/README.TXT && umount /mnt/t
      printf '[hdd.0]\nide = primary_master\nimage = EMPTY.IMG\n[hdd.2]\nide = secondary_slave\nimage = MISSING.IMG\n[hdd.1]\nide = primary_slave\nidentity_mbr = 1234ABCD\nidentity_volser = 00000000\n' > $I/machines/Win98/TOPOLOGY.INI
      osa-install machine-disks --dest $I >> /x/disks.log 2>&1
      mkdir -p /x/shots-disks /x/shots-disks-ko
      LANG=C.UTF-8 OSA_DISKS_SHOTS=/x/shots-disks OSA_DISKS_AUTO=mount timeout 120 /x/osa-disks >> /x/disks.log 2>&1
      LANG=C.UTF-8 OSA_DISKS_KO=1 OSA_DISKS_SHOTS=/x/shots-disks-ko timeout 60 /x/osa-disks >> /x/disks.log 2>&1
      say "disks: cli mount"
      osa-install disk-mount --image $I/disks/EMPTY.IMG >> /x/disks.log 2>&1; say "empty disk: rc=$? · $(losetup -j $I/disks/EMPTY.IMG | wc -l) loop(s) left"
      osa-install disk-mount --image $I/disks/DOS-C.IMG >> /x/disks.log 2>&1 && say "mounted: $(cat /media/root/DOSDISK/README.TXT 2>&1)"
      osa-install disk-unmount --image $I/disks/DOS-C.IMG >> /x/disks.log 2>&1 && say "unmounted: $(losetup -j $I/disks/DOS-C.IMG | wc -l) loop(s) left"
      osa-install machine-disks --dest $I Win98 >> /x/disks.log 2>&1
      osa-install disk-mount --image $P >> /x/disks.log 2>&1 && say "physical mounted: $(cat /media/root/PHYSDISK/README.TXT 2>&1)"
      osa-install disk-unmount --image $P >> /x/disks.log 2>&1 && say "physical unmounted: $(lsblk -no MOUNTPOINT ${P}1 | grep -c .) mount(s) left"
      # ③ the management programs only: refused for this Linux's own install · an install another system made, on a volume that is
      # not open: opened, found, recorded; its folder, the ESP, the firmware entries and GRUB's menu stay as they were — also
      # when the package goes
      E=/boot/efi/EFI/OSAdapter; mkdir -p /x/shots-own /x/shots-bundle /x/shots-bundle-ko
      LANG=C.UTF-8 OSA_SETUP_SHOTS=/x/shots-own OSA_SETUP_AUTO=bundle timeout 60 /x/osa-setup >> /x/run.log 2>&1
      ls /x/shots-own | grep -q purpose-own && say "bundle: this Linux's own install is said so" || say "FAIL bundle own"
      mount -L Second /second; osa-install move --payload /usr/share/os-adapter/payload --from $I --dest $D --grub-menu no >> /x/run.log 2>&1 && osa-install move-forget --dest $I >> /x/run.log 2>&1
      rm /etc/default/os-adapter; all() { (cd /second/os-adapter && find . -printf '%p %U %m %T@\n' | sort; find . -type f -exec md5sum {} + | sort -k2; cd $E && find . -type f -exec md5sum {} + | sort -k2; efibootmgr | grep -v BootCurrent; md5sum /boot/grub/grub.cfg) }
      all > /x/before.txt; umount /second
      LANG=C.UTF-8 OSA_SETUP_SHOTS=/x/shots-bundle OSA_SETUP_AUTO=bundle timeout 100 /x/osa-setup >> /x/run.log 2>&1
      grep -q "OSA_TOOLS_ONLY='yes'" /etc/default/os-adapter && ls /x/shots-bundle | grep -q done && [ "$(osa-install own-dir)" = /media/root/Second/os-adapter ] && say "bundle: opened, found, recorded" || say "FAIL bundle"
      udisksctl unmount -b "$(blkid -L Second)" >> /x/run.log 2>&1; ! osa-install own-dir > /dev/null 2>&1 && [ "$(osa-install own-dir --mount)" = /media/root/Second/os-adapter ] && say "bundle: the folder found again after a start" || say "FAIL own-dir"
      LANG=C.UTF-8 OSA_SETUP_KO=1 OSA_SETUP_SHOTS=/x/shots-bundle-ko OSA_SETUP_AUTO=bundle timeout 100 /x/osa-setup >> /x/run.log 2>&1
      osa-install grub-linux --dest /media/root/Second/os-adapter >> /x/run.log 2>&1; osa-install grub-mark-remove >> /x/run.log 2>&1; dpkg -r os-adapter >> /x/dpkg.log 2>&1
      udisksctl unmount -b "$(blkid -L Second)" >> /x/run.log 2>&1; mount -L Second /second; all > /x/after.txt
      sed -i '/grub.cfg$/d' /x/before.txt /x/after.txt        # (dpkg -r runs update-grub: the same menu, its date)
      cmp /x/before.txt /x/after.txt && ! grep -q osa_boot /boot/grub/grub.cfg && say "bundle: nothing of the install or the boot menu changed, package removed" || say "FAIL bundle changed something"
      # §rm-any: «Remove» — the install another system made, on a volume that is not open · then this Linux's own
      dpkg -i /x/os-adapter.deb >> /x/dpkg.log 2>&1; umount /second; mkdir -p /x/shots-rm /x/shots-rm-ko /x/shots-rm-own
      LANG=C.UTF-8 OSA_SETUP_KO=1 OSA_SETUP_SHOTS=/x/shots-rm-ko OSA_SETUP_AUTO=remove timeout 100 /x/osa-setup >> /x/run.log 2>&1
      ls /x/shots-rm-ko | grep -q find && ls /x/shots-rm-ko | grep -q done && [ ! -e $E ] && ! efibootmgr | grep -q "OS Adapter" && [ -f /media/root/Second/os-adapter/OSADAPTER.INI ] && [ ! -e /media/root/Second/os-adapter/manager/BOOTESP.INI ] && say "remove: another system's install left the boot menu, its folder stays" || say "FAIL remove other"
      udisksctl unmount -b "$(blkid -L Second)" >> /x/run.log 2>&1; rm -f /etc/default/os-adapter
      osa-install install --payload /usr/share/os-adapter/payload --dest /var/lib/os-adapter --grub-menu yes >> /x/run.log 2>&1; grep -q osa_boot /boot/grub/grub.cfg && [ -e $E ] || say "FAIL remove own: not installed first"
      osa-install install --payload /usr/share/os-adapter/payload --dest /var/lib/os-adapter --grub-menu no >> /x/run.log 2>&1; dpkg -i /x/os-adapter.deb >> /x/dpkg.log 2>&1; [ -e $E/grub.cfg ] && say "update: kept in the boot menu" || say "FAIL update lost the boot side"
      cp -r $E /x/esp-was; rm -rf $E; dpkg -i /x/os-adapter.deb >> /x/dpkg.log 2>&1; [ ! -e $E ] && say "update: an install removed elsewhere is not brought back" || say "FAIL update brought it back"
      osa-install install --payload /usr/share/os-adapter/payload --dest /var/lib/os-adapter --grub-menu yes >> /x/run.log 2>&1
      LANG=C.UTF-8 OSA_SETUP_SHOTS=/x/shots-rm-own OSA_SETUP_AUTO=remove timeout 100 /x/osa-setup >> /x/run.log 2>&1
      ls /x/shots-rm-own | grep -q done && [ ! -e $E ] && ! efibootmgr | grep -q "OS Adapter" && ! grep -q osa_boot /boot/grub/grub.cfg && [ ! -e /etc/default/os-adapter ] && [ -f /var/lib/os-adapter/OSADAPTER.INI ] && say "remove: this Linux's own left both menus, its folder stays" || say "FAIL remove own"
      say "files: $(ls /x/shots-en | wc -l) en · $(ls /x/shots-ko | wc -l) ko · $(ls /x/shots-auto | wc -l) auto"
      sync; umount /x
      say OK
      poweroff
runcmd:
  - [ /root/gtktest.sh ]
EOF
xorriso -as mkisofs -quiet -output "$W/seed.iso" -volid cidata -joliet -rock "$W/seed" 2>/dev/null
cp /usr/share/OVMF/OVMF_VARS_4M.fd "$W/vars.fd"
# no -no-reboot below: with a TPM, shim's fallback resets once after writing the boot entry (the first boot)
mkdir -p "$W/tpm"
swtpm socket --tpmstate dir="$(realpath "$W")/tpm" --ctrl type=unixio,path="$(realpath "$W")/tpm.sock" --tpm2 --daemon \
      --pid file="$(realpath "$W")/swtpm.pid"
for _ in $(seq 1 50); do [ -S "$W/tpm.sock" ] && break; sleep 0.1; done
echo "[setup-gtk-vm-test] VM: apt + build + shots (several minutes)"
timeout 1500 qemu-system-x86_64 -enable-kvm -cpu host -m 3G -smp 4 \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
    -drive if=pflash,format=raw,file="$W/vars.fd" \
    -drive file="$W/disk.qcow2",if=none,id=d0,format=qcow2,cache=unsafe,discard=unmap,detect-zeroes=unmap -device virtio-blk-pci,drive=d0,bootindex=0 \
    -drive file="$W/seed.iso",if=virtio,format=raw,readonly=on -drive file="$W/xfer.ext4",if=virtio,format=raw,cache=unsafe \
    -drive file="$W/phys.img",if=virtio,format=raw \
    -drive file="$W/second.ext4",if=none,id=sec,format=raw,cache=unsafe,discard=unmap,detect-zeroes=unmap -device virtio-blk-pci,drive=sec,serial=osasecond \
    -drive file="$W/luks.img",if=none,id=lk,format=raw -device virtio-blk-pci,drive=lk,serial=osaluks \
    -chardev socket,id=chrtpm,path="$W/tpm.sock" -tpmdev emulator,id=tpm0,chardev=chrtpm -device tpm-tis,tpmdev=tpm0 \
    -device qemu-xhci -drive if=none,id=stick,file="$W/stick.img",format=raw,cache=unsafe,discard=unmap,detect-zeroes=unmap -device usb-storage,drive=stick,removable=on \
    -vga std -display none -serial file:"$W/serial.log" -nic user,model=virtio-net-pci >/dev/null 2>&1 || true
kill "$(cat "$W/swtpm.pid" 2>/dev/null)" 2>/dev/null || true
tr -d '\r' < "$W/serial.log" | grep -a '^GTKTEST' || true
debugfs -R "rdump / $(realpath build/setup-gtk)" "$W/xfer.ext4" >/dev/null 2>&1 || true
rm -f -- "$W"/{disk.qcow2,second.ext4,stick.img,xfer.ext4}      # (at once: what the SSD has not been given yet never is)
ls build/setup-gtk
grep -aq '^GTKTEST: OK' <(tr -d '\r' < "$W/serial.log") && ! grep -aq '^GTKTEST: FAIL' <(tr -d '\r' < "$W/serial.log") || { echo "[setup-gtk-vm-test] FAILED" >&2; exit 1; }
