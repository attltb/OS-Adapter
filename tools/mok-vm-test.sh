#!/usr/bin/env bash
# tools/mok-vm-test.sh — Secure Boot (§mok · DESIGN-SELF-UPDATE.md §Secure Boot (A) — the PROJECT key) on Ubuntu
# 24.04 in QEMU: OVMF with Microsoft's keys, Secure Boot ON.
#
#   tools/mok-vm-test.sh boot1         cloud-init: the package · sbsigntool · sb-state (enroll) · «install» with the
#                                      package's (unsigned dev) payload = REFUSED · «install --mok-password-stdin»
#                                      with a payload whose kernel is signed with the project key (as a release's —
#                                      the private key from $OSA_RELEASE_KEYS) · sbverify with keys/project-sb.pem ·
#                                      mokutil --list-new · GRUB default = the Manager · power off
#                                      REL=build/release/V: the payload = that release's bundle (signed by
#                                      tools/make-release.sh — §구현 순서 9) instead of signing build/payload here ·
#                                      DEB=…/os-adapter_V_amd64.deb DEB_PAYLOAD=1: a release's package and its own payload
#   tools/mok-vm-test.sh boot2         the same NVRAM (MokNew staged): shim shows MokManager — started in the
#                                      BACKGROUND with a QMP socket, for driving with `key` and `shot`
#   tools/mok-vm-test.sh boot3         after the enrolment + one OS Adapter start: Ubuntu again (picked in GRUB by
#                                      keys) with a new cloud-init seed — is MokTimeout back (gone) and
#                                      manager/MOKTIMEOUT.TXT gone (the appliance put it back)?
#   tools/mok-vm-test.sh key K...      QMP send-key (one chord per argument: ret · down · o-s-a … as qcodes)
#   tools/mok-vm-test.sh type TEXT     type TEXT (letters · digits) then nothing else
#   tools/mok-vm-test.sh shot NAME     screendump → build/vmtest/mok/NAME.png
#   tools/mok-vm-test.sh stop
# Password used: osa12345.
set -euo pipefail
cd "$(dirname "$0")/.."
V=build/vmtest
W=$V/mok
DEB=${DEB:-build/os-adapter_0.7-1_amd64.deb}
CODE=/usr/share/OVMF/OVMF_CODE_4M.ms.fd
QEMU_BASE=(qemu-system-x86_64 -enable-kvm -cpu host -m 2G -smp 2 -machine q35,smm=on
           -global driver=cfi.pflash01,property=secure,value=on
           -drive if=pflash,format=raw,unit=0,readonly=on,file="$CODE"
           -drive if=pflash,format=raw,unit=1,file="$W/vars.fd"
           -drive file="$W/disk.qcow2",if=virtio,format=qcow2,cache=unsafe -vga std -display none)

qmp() { python3 - "$W/qmp.sock" "$1" <<'PY'
import json, socket, sys
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); f = s.makefile('rw')
f.readline(); f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n"); f.flush(); f.readline()
f.write(sys.argv[2] + "\n"); f.flush(); print(f.readline().strip())
PY
}
sendkey() {   # one chord: «ctrl-alt-del» · «ret»
    local keys=() k
    IFS=- read -ra ks <<< "$1"
    for k in "${ks[@]}"; do keys+=("{\"type\":\"qcode\",\"data\":\"$k\"}"); done
    qmp "{\"execute\":\"send-key\",\"arguments\":{\"keys\":[$(IFS=,; echo "${keys[*]}")]}}" >/dev/null
}

case "${1:-}" in
boot1)
    rm -rf -- build/vmtest/mok
    mkdir -p "$W/seed" "$W/debfs"
    qemu-img create -q -f qcow2 -b "$(realpath "$V/noble.img")" -F qcow2 "$W/disk.qcow2" 12G
    cp /usr/share/OVMF/OVMF_VARS_4M.ms.fd "$W/vars.fd"
    cp "$DEB" "$W/debfs/os-adapter.deb"
    # a release's payload: the kernel signed with the project key (tools/make-release.sh does the same)
    K=${OSA_RELEASE_KEYS:-$HOME/.config/os-adapter-release}
    if [ -n "${DEB_PAYLOAD:-}" ]; then           # a release's package: its own payload (signed)
        mkdir -p "$W/x"; dpkg-deb -x "$DEB" "$W/x"; mv "$W/x/usr/share/os-adapter/payload" "$W/debfs/payload"; rm -rf "$W/x"
    elif [ -n "${REL:-}" ]; then
        mkdir -p "$W/debfs/payload"; tar -C "$W/debfs/payload" -xf "$REL"/osa-boot-*.tar
    else
        cp -a build/payload "$W/debfs/payload"
        sbsign --key "$K/project-sb.key" --cert "$K/project-sb.pem" --output "$W/debfs/payload/bzImage" build/payload/bzImage >/dev/null
    fi
    cp keys/project-sb.pem "$W/debfs/"
    truncate -s 2G "$W/deb.ext4"
    mkfs.ext4 -q -F -L OSADEB -d "$W/debfs" "$W/deb.ext4"
    printf 'instance-id: osa-moktest\nlocal-hostname: osa-moktest\n' > "$W/seed/meta-data"
    cat > "$W/seed/user-data" <<'EOF'
#cloud-config
write_files:
  - path: /root/moktest.sh
    permissions: '0755'
    content: |
      #!/bin/sh
      say() { echo "MOKTEST: $*" > /dev/ttyS0; }
      run() { say "\$ $*"; "$@" > /tmp/out 2>&1; rc=$?; sed 's/^/MOKTEST|  /' /tmp/out > /dev/ttyS0; say "rc=$rc"; return $rc; }
      mkdir -p /mnt/deb && mount -L OSADEB /mnt/deb
      run mokutil --sb-state
      DEBIAN_FRONTEND=noninteractive apt-get install -y -q sbsigntool > /tmp/apt.log 2>&1; say "apt sbsigntool rc=$?"
      run dpkg -i /mnt/deb/os-adapter.deb
      run osa-install sb-state
      run sh -c 'echo osa12345 | osa-install install --payload /usr/share/os-adapter/payload --dest /var/lib/os-adapter --mok-password-stdin' && say "★unsigned kernel NOT refused"
      run ls /var/lib/os-adapter
      run sh -c 'echo osa12345 | osa-install install --payload /mnt/deb/payload --dest /var/lib/os-adapter --mok-password-stdin'
      run sh -c 'sbverify --cert /mnt/deb/project-sb.pem /boot/efi/EFI/OSAdapter/bzImage-*'      # §boot-place
      run sh -c 'mokutil --list-new | grep -i "subject\|issuer"'
      run sh -c 'od -An -tx1 /sys/firmware/efi/efivars/MokTimeout-605dab50-e046-4300-abb6-3dd810dd8b23'
      run cat /var/lib/os-adapter/manager/MOKTIMEOUT.TXT
      run ls /etc/os-adapter
      sed -i 's/^GRUB_DEFAULT=.*/GRUB_DEFAULT="OS Adapter Manager"/; s/^GRUB_TIMEOUT=.*/GRUB_TIMEOUT=3/' /etc/default/grub
      run update-grub
      say OK
      sync; poweroff
runcmd:
  - [ /root/moktest.sh ]
EOF
    xorriso -as mkisofs -quiet -output "$W/seed.iso" -volid cidata -joliet -rock "$W/seed" 2>/dev/null
    timeout 900 "${QEMU_BASE[@]}" -drive file="$W/seed.iso",media=cdrom -drive file="$W/deb.ext4",if=virtio,format=raw,cache=unsafe \
        -serial file:"$W/boot1.log" -nic user,model=virtio-net-pci -no-reboot >/dev/null 2>&1 || true
    tr -d '\r' < "$W/boot1.log" | grep -a '^MOKTEST' | grep -v "^MOKTEST|  \(Sourcing\|Generating\|Found linux\|Found initrd\|Warning: os\|Systems on\|Check GRUB\|Adding boot\|done\)"
    ;;
boot2)
    rm -f "$W/qmp.sock" "$W/boot2.log"
    "${QEMU_BASE[@]}" -serial file:"$W/boot2.log" -qmp unix:"$W/qmp.sock",server,nowait >/dev/null 2>&1 &
    echo $! > "$W/qemu.pid"
    for _ in $(seq 1 50); do [ -S "$W/qmp.sock" ] && break; sleep 0.1; done
    # MokManager: the installer sets «mokutil --timeout -1» — it waits for a key.  (At shim's default 10 s it boots
    # on and the staged request is gone.)  NOKEY=1: press nothing here (the waiting is what is tested).
    # With -1 shim goes straight to its menu; the «Press any key» prompt (shim's default) needs one key first.
    for _ in $(seq 1 600); do grep -aq "perform MOK management\|Perform MOK management" "$W/boot2.log" 2>/dev/null && break; sleep 0.1; done
    sleep 1
    if grep -aq "Press any key to perform MOK management" "$W/boot2.log"; then [ -n "${NOKEY:-}" ] || sendkey down; fi
    echo "[mok-vm-test] boot2 running (pid $(cat "$W/qemu.pid")) — in MokManager"
    ;;
boot3)
    rm -rf "$W/seed3"; mkdir -p "$W/seed3"
    printf 'instance-id: osa-moktest-3\nlocal-hostname: osa-moktest\n' > "$W/seed3/meta-data"
    cat > "$W/seed3/user-data" <<'EOF'
#cloud-config
runcmd:
  - [ sh, -c, 'echo "MOKCHK: MokTimeout=$(od -An -tx1 /sys/firmware/efi/efivars/MokTimeout-605dab50-e046-4300-abb6-3dd810dd8b23 2>&1 | tr -s " ")" > /dev/ttyS0; echo "MOKCHK: note=$(cat /var/lib/os-adapter/manager/MOKTIMEOUT.TXT 2>&1 | tr "\n" " ")" > /dev/ttyS0; echo "MOKCHK: enrolled=$(osa-install sb-state)" > /dev/ttyS0; echo MOKCHK: DONE > /dev/ttyS0; sync; poweroff' ]
EOF
    xorriso -as mkisofs -quiet -output "$W/seed3.iso" -volid cidata -joliet -rock "$W/seed3" 2>/dev/null
    rm -f "$W/qmp.sock" "$W/boot3.log"
    "${QEMU_BASE[@]}" -drive file="$W/seed3.iso",media=cdrom -serial file:"$W/boot3.log" -qmp unix:"$W/qmp.sock",server,nowait \
        -nic user,model=virtio-net-pci >/dev/null 2>&1 &
    echo $! > "$W/qemu.pid"
    for _ in $(seq 1 50); do [ -S "$W/qmp.sock" ] && break; sleep 0.1; done
    # GRUB's default is the Manager: move to «Ubuntu» (the first entry) while the menu waits
    for _ in $(seq 1 600); do grep -aq "highlighted entry will be executed" "$W/boot3.log" 2>/dev/null && break; sleep 0.1; done
    sendkey home; sleep 0.3; sendkey ret
    for _ in $(seq 1 300); do grep -aq "MOKCHK: DONE" "$W/boot3.log" && break; sleep 1; done
    tr -d '\r\0' < "$W/boot3.log" | grep -a "^MOKCHK"
    ;;
key)  shift; for k in "$@"; do sendkey "$k"; sleep 0.3; done ;;
type) shift; t=$1; for ((i = 0; i < ${#t}; i++)); do sendkey "${t:i:1}"; sleep 0.15; done ;;
shot)
    qmp "{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"$(realpath "$W")/$2.ppm\"}}" >/dev/null
    python3 -c "from PIL import Image; Image.open('$W/$2.ppm').save('$W/$2.png')"
    echo "$W/$2.png"
    ;;
stop) qmp '{"execute":"quit"}' >/dev/null 2>&1 || kill "$(cat "$W/qemu.pid")" 2>/dev/null || true ;;
*) sed -n '2,16p' "$0"; exit 2 ;;
esac
