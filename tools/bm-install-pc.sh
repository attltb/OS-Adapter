#!/usr/bin/env bash
# tools/bm-install-pc.sh OUT — a blank PC's disk for tools/bm-install-qemu-test.sh: a GPT disk as a Windows + Linux PC has it.
# p1 ESP (a Windows boot manager that is not one: the firmware goes on to the next entry) · p2 NTFS «Windows» · p3 ext4 with an
# os-release and a user's home · p4 BitLocker's first sector · p5 NTFS left hibernated
set -euo pipefail
O=$1; W=$(mktemp -d "$(dirname "$O")/pc.XXXX"); trap 'rm -rf -- "$W"' EXIT
rm -f -- "$O"; truncate -s 20G "$O"
sfdisk -q "$O" <<E2
label: gpt
start=2048, size=100M, type=uefi, name="EFI system partition"
size=8G, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7
size=5G, type=linux
size=3G, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7
size=3G, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7
E2
at() { sfdisk -J "$O" | python3 -c "import json,sys; print(json.load(sys.stdin)['partitiontable']['partitions'][$1-1]['start']*512)"; }
put() { dd if="$1" of="$O" bs=4M seek="$(at "$2")" oflag=seek_bytes conv=notrunc,sparse status=none; }
truncate -s 100M "$W/esp"; mkfs.vfat -F 32 ${ESPID:+-i $ESPID} "$W/esp" >/dev/null; mmd -i "$W/esp" ::/EFI ::/EFI/Microsoft ::/EFI/Microsoft/Boot; echo none > "$W/t"; mcopy -i "$W/esp" "$W/t" ::/EFI/Microsoft/Boot/bootmgfw.efi; put "$W/esp" 1
ntfs() { truncate -s "$2" "$W/n"; mkntfs -q -F -f -L "$1" -p 2048 "$W/n" >/dev/null 2>&1; }
ntfs Windows 8G
# a folder Windows/System32 cannot be made by ntfscp: the volume's label names it
put "$W/n" 2; rm "$W/n"
mkdir -p "$W/l/etc" "$W/l/home/someone" "$W/l/var/lib"; printf 'NAME="Ubuntu"\nPRETTY_NAME="Ubuntu 26.04 LTS"\n' > "$W/l/etc/os-release"; truncate -s 5G "$W/x"; mkfs.ext4 -q -F -d "$W/l" "$W/x"; put "$W/x" 3; rm "$W/x"
python3 - "$W/b" <<'E2'
import struct, sys                                        # what blkid looks for: the boot sector and the metadata it points to
b = bytearray(0x200200); b[0:11] = b'\xeb\x58\x90-FVE-FS-'; b[160:176] = bytes.fromhex('3bd66749292ed84a8399f6a339e3d001'); b[176:184] = struct.pack('<Q', 0x200000)
b[510:512] = b'\x55\xaa'; b[0x200000:0x200008] = b'-FVE-FS-'; b[0x200008:0x20000c] = struct.pack('<HH', 64, 2); open(sys.argv[1], 'wb').write(b)
E2
put "$W/b" 4
ntfs Sleeping 3G; printf 'HIBR' > "$W/h"; head -c 8192 /dev/zero >> "$W/h"; ntfscp -f -q "$W/n" "$W/h" /hiberfil.sys; put "$W/n" 5
echo "[bm-install-pc] $O"
