#!/usr/bin/env bash
# tools/tpm-luks-vm-test.sh — does installing OS Adapter on a Linux host break a TPM-sealed LUKS key?
# (the LUKS counterpart of §win-boot-order / §bl-guard — DESIGN-INSTALL-LAYOUT.md · 사용자 12-10)
#
# Ubuntu 24.04 cloud image (build/vmtest/noble.img — tools/deb-vm-test.sh) · OVMF with Microsoft's keys,
# Secure Boot ON · a TPM 2.0 (swtpm, state in build/vmtest/tpmluks/tpm).  A LUKS2 volume on its own disk (vdc)
# gets three TPM2 keys (systemd-cryptenroll), one per PCR policy people use:
#   token 0  PCR 7          systemd's default (Secure Boot policy)
#   token 1  PCR 0+2+4+7    firmware + boot loader chain (BitLocker-like)
#   token 2  PCR 7+14       + shim's MOK list
#   + a clevis TPM2 binding (pcr_ids 7,14) — for §luks-tpm's warning only (not opened)
# (vdc = the disk with serial osaluks — /dev/disk/by-id/virtio-osaluks; the vdX letters move with the seed disks)
# Each token is opened ALONE (cryptsetup --token-id N --token-only) — opens = the TPM unsealed under that policy.
#
#   tools/tpm-luks-vm-test.sh boot1   the image's first boot: packages · LUKS (passphrase only) · power off
#   tools/tpm-luks-vm-test.sh boot1b  the three enrolments · open each token · PCRs · off
#   tools/tpm-luks-vm-test.sh boot1c  CONTROL: a plain next boot — PCRs · open each token; then the OS Adapter
#                                     install as a user does it (signed payload · MOK request · update-grub) · off
#   tools/tpm-luks-vm-test.sh boot2   MokManager (background · QMP) — enrol with `key` / `type` / `shot`
#   tools/tpm-luks-vm-test.sh boot3   after the enrolment: Ubuntu again — PCRs · open each token · then the warning's
#                                     re-seal commands (systemd-cryptenroll --wipe-slot=tpm2 … · clevis luks regen) · off
#   tools/tpm-luks-vm-test.sh boot4   the re-sealed keys open with the TPM alone?
#   tools/tpm-luks-vm-test.sh cmd 'SHELL'   one more boot running SHELL ($LUKS = the LUKS disk) — for poking
#   tools/tpm-luks-vm-test.sh key K… · type TEXT · shot NAME · stop      (as tools/mok-vm-test.sh)
# Logs + shots: build/vmtest/tpmluks/.  MOK password osa12345 · LUKS passphrase luks12345.
set -euo pipefail
cd "$(dirname "$0")/.."
V=build/vmtest
W=$V/tpmluks
DEB=${DEB:-build/os-adapter_0.7-1_amd64.deb}
CODE=/usr/share/OVMF/OVMF_CODE_4M.ms.fd

tpm_up() {
    mkdir -p "$W/tpm"
    if ! [ -S "$W/tpm.sock" ] || ! pgrep -u "$USER" -x swtpm >/dev/null; then
        rm -f "$W/tpm.sock"
        swtpm socket --tpmstate dir="$(realpath "$W")/tpm" --ctrl type=unixio,path="$(realpath "$W")/tpm.sock" \
              --tpm2 --daemon --pid file="$(realpath "$W")/swtpm.pid"
        for _ in $(seq 1 50); do [ -S "$W/tpm.sock" ] && break; sleep 0.1; done
    fi
}
QEMU_BASE=(qemu-system-x86_64 -enable-kvm -cpu host -m 2G -smp 2 -machine q35,smm=on
           -global driver=cfi.pflash01,property=secure,value=on
           -drive if=pflash,format=raw,unit=0,readonly=on,file="$CODE"
           -drive if=pflash,format=raw,unit=1,file="$W/vars.fd"
           -chardev socket,id=chrtpm,path="$W/tpm.sock" -tpmdev emulator,id=tpm0,chardev=chrtpm -device tpm-tis,tpmdev=tpm0
           -drive file="$W/disk.qcow2",if=none,id=d0,format=qcow2,cache=unsafe -device virtio-blk-pci,drive=d0,bootindex=0
           -drive file="$W/luks.img",if=none,id=d1,format=raw,cache=unsafe -device virtio-blk-pci,drive=d1,serial=osaluks
           -drive file="$W/deb.ext4",if=none,id=d2,format=raw,cache=unsafe -device virtio-blk-pci,drive=d2,serial=osadeb
           -nic user,model=virtio-net-pci
           -vga std -display none)
# ★the SAME devices on every boot: an option ROM (the NIC's iPXE) is PCR 2, the disks' GPTs PCR 5 — a boot with a
# different set is not the same machine to the TPM.  And the image's FIRST boot is not a reference either (shim's
# fallback writes the boot entries and resets) — the keys are enrolled on the second boot (boot1b).

qmp() { python3 - "$W/qmp.sock" "$1" <<'PY'
import json, socket, sys
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); f = s.makefile('rw')
f.readline(); f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n"); f.flush(); f.readline()
f.write(sys.argv[2] + "\n"); f.flush(); print(f.readline().strip())
PY
}
sendkey() {
    local keys=() k
    IFS=- read -ra ks <<< "$1"
    for k in "${ks[@]}"; do keys+=("{\"type\":\"qcode\",\"data\":\"$k\"}"); done
    qmp "{\"execute\":\"send-key\",\"arguments\":{\"keys\":[$(IFS=,; echo "${keys[*]}")]}}" >/dev/null
}

# the check every boot runs: PCRs + each token alone
CHECK='
      pcrs() { tpm2_pcrread sha256:0,1,2,3,4,5,7,8,9,14 2>&1 | grep -E "^ +[0-9]+ *:" | sed "s/^ */TPMT: pcr $1 /" > /dev/ttyS0; }
      opens() { for t in 0 1 2; do
          LUKS=/dev/disk/by-id/virtio-osaluks
          if cryptsetup open --token-id $t --token-only $LUKS tchk$t > /tmp/o 2>&1; then echo "TPMT: $1 token $t OPENS" > /dev/ttyS0; cryptsetup close tchk$t
          else echo "TPMT: $1 token $t FAILS ($(tr "\n" " " < /tmp/o))" > /dev/ttyS0; fi; done; }'

seed() {   # seed NAME INSTANCE BODY
    rm -rf "$W/$1"; mkdir -p "$W/$1"
    printf 'instance-id: %s\nlocal-hostname: osa-tpm\n' "$2" > "$W/$1/meta-data"
    { printf '#cloud-config\nwrite_files:\n  - path: /root/t.sh\n    permissions: %s\n    content: |\n      #!/bin/sh\n' "'0755'"
      printf '%s\n' "$CHECK"; printf '%s\n' "$3"
      printf 'runcmd:\n  - [ /root/t.sh ]\n'; } > "$W/$1/user-data"
    xorriso -as mkisofs -quiet -output "$W/$1.iso" -volid cidata -joliet -rock "$W/$1" 2>/dev/null
}
show() { tr -d '\r\0' < "$1" | grep -a '^TPMT' | grep -v "^TPMT|  \(Sourcing\|Generating\|Found linux\|Found initrd\|Warning: os\|Systems on\|Check GRUB\|Adding boot\|done\)" || true; }

case "${1:-}" in
boot1)
    pkill -u "$USER" -x swtpm 2>/dev/null || true
    rm -rf -- "$W"; mkdir -p "$W/debfs"
    qemu-img create -q -f qcow2 -b "$(realpath "$V/noble.img")" -F qcow2 "$W/disk.qcow2" 12G
    cp /usr/share/OVMF/OVMF_VARS_4M.ms.fd "$W/vars.fd"
    truncate -s 256M "$W/luks.img"
    cp "$DEB" "$W/debfs/os-adapter.deb"
    K=${OSA_RELEASE_KEYS:-$HOME/.config/os-adapter-release}
    cp -a build/payload "$W/debfs/payload"
    sbsign --key "$K/project-sb.key" --cert "$K/project-sb.pem" --output "$W/debfs/payload/bzImage" build/payload/bzImage >/dev/null
    truncate -s 2G "$W/deb.ext4"
    mkfs.ext4 -q -F -L OSADEB -d "$W/debfs" "$W/deb.ext4"
    tpm_up
    seed seed1 osa-tpm-1 '      say() { echo "TPMT: $*" > /dev/ttyS0; }
      LUKS=/dev/disk/by-id/virtio-osaluks; say "luks dev: $(readlink -f $LUKS)"
      apt-get update -q > /tmp/apt0.log 2>&1
      for pk in tpm2-tools cryptsetup clevis-luks clevis-tpm2; do DEBIAN_FRONTEND=noninteractive apt-get install -y -q $pk > /tmp/apt.log 2>&1; say "apt $pk rc=$? $(tail -1 /tmp/apt.log)"; done
      say "sb: $(mokutil --sb-state 2>&1)"
      echo -n luks12345 | cryptsetup luksFormat --type luks2 -q $LUKS - ; say "luksFormat rc=$?"
      pcrs boot1
      say DONE; sync; poweroff'
    timeout 900 "${QEMU_BASE[@]}" -drive file="$W/seed1.iso",media=cdrom -serial file:"$W/boot1.log" \
        >/dev/null 2>&1 || true   # no -no-reboot: shim's fallback resets once (it writes Boot0002)
    show "$W/boot1.log"
    ;;
boot1b)
    tpm_up
    seed seed1b osa-tpm-1b '      say() { echo "TPMT: $*" > /dev/ttyS0; }
      LUKS=/dev/disk/by-id/virtio-osaluks
      for p in 7 0+2+4+7 7+14; do PASSWORD=luks12345 systemd-cryptenroll --tpm2-device=auto --tpm2-pcrs=$p $LUKS > /tmp/e 2>&1; say "enrol pcrs=$p rc=$? $(tail -1 /tmp/e)"; done
      echo -n luks12345 | clevis luks bind -y -k - -d $LUKS tpm2 "{\"pcr_ids\":\"7,14\"}" > /tmp/c 2>&1; say "clevis bind pcr_ids=7,14 rc=$? $(tail -1 /tmp/c)"
      cryptsetup luksDump $LUKS | grep "tpm2-hash-pcrs" | sed "s/^/TPMT: dump /" > /dev/ttyS0
      opens boot1b
      pcrs boot1b
      say DONE; sync; poweroff'
    timeout 900 "${QEMU_BASE[@]}" -drive file="$W/seed1b.iso",media=cdrom -serial file:"$W/boot1b.log" -no-reboot >/dev/null 2>&1 || true
    show "$W/boot1b.log"
    ;;
boot1c)
    tpm_up
    seed seed1c osa-tpm-1c '      say() { echo "TPMT: $*" > /dev/ttyS0; }
      run() { say "\$ $*"; "$@" > /tmp/out 2>&1; rc=$?; sed "s/^/TPMT|  /" /tmp/out > /dev/ttyS0; say "rc=$rc"; return $rc; }
      pcrs boot1c
      opens boot1c
      mkdir -p /mnt/deb && mount -L OSADEB /mnt/deb
      run dpkg -i /mnt/deb/os-adapter.deb
      run osa-install luks-tpm
      osa-install luks-tpm > /root/warn.txt
      run sh -c "echo osa12345 | osa-install install --payload /mnt/deb/payload --dest /var/lib/os-adapter --mok-password-stdin"
      run sh -c "mokutil --list-new | grep -i subject"
      run sh -c "grep -c menuentry /boot/grub/grub.cfg"
      say DONE; sync; poweroff'
    timeout 900 "${QEMU_BASE[@]}" -drive file="$W/seed1c.iso",media=cdrom -serial file:"$W/boot1c.log" -no-reboot >/dev/null 2>&1 || true
    show "$W/boot1c.log"
    ;;
boot2)
    tpm_up
    rm -f "$W/qmp.sock" "$W/boot2.log"
    "${QEMU_BASE[@]}" -serial file:"$W/boot2.log" -qmp unix:"$W/qmp.sock",server,nowait -no-reboot >/dev/null 2>&1 &
    echo $! > "$W/qemu.pid"
    for _ in $(seq 1 50); do [ -S "$W/qmp.sock" ] && break; sleep 0.1; done
    for _ in $(seq 1 600); do grep -aq "perform MOK management\|Perform MOK management" "$W/boot2.log" 2>/dev/null && break; sleep 0.1; done
    sleep 1
    if grep -aq "Press any key to perform MOK management" "$W/boot2.log"; then sendkey down; fi
    echo "[tpm-luks-vm-test] boot2 running (pid $(cat "$W/qemu.pid")) — in MokManager"
    ;;
boot3)
    tpm_up
    seed seed3 osa-tpm-3 '      say() { echo "TPMT: $*" > /dev/ttyS0; }
      say "enrolled: $(osa-install sb-state 2>&1 | tr "\n" " ")"
      pcrs boot3
      opens boot3
      LUKS=/dev/disk/by-id/virtio-osaluks
      # §luks-tpm — the commands the warning gave (boot1c), as a user runs them (the passphrase typed)
      grep -o "seal it again: sudo .*" /root/warn.txt | sed "s/^seal it again: sudo //" > /root/reseal.txt
      while read -r c; do
        case "$c" in
          clevis*) echo -n luks12345 | $c -q -k - > /tmp/r 2>&1 ;;
          *)       PASSWORD=luks12345 $c > /tmp/r 2>&1 ;;
        esac
        say "reseal rc=$? \$ $c · $(tail -1 /tmp/r)"
      done < /root/reseal.txt
      cryptsetup luksDump $LUKS | grep "tpm2-hash-pcrs" | sed "s/^/TPMT: dump /" > /dev/ttyS0
      say DONE; sync; poweroff'
    timeout 900 "${QEMU_BASE[@]}" -drive file="$W/seed3.iso",media=cdrom -serial file:"$W/boot3.log" -no-reboot >/dev/null 2>&1 || true
    show "$W/boot3.log"
    ;;
boot4)
    tpm_up
    seed seed4 osa-tpm-4 '      say() { echo "TPMT: $*" > /dev/ttyS0; }
      LUKS=/dev/disk/by-id/virtio-osaluks
      say "TPM only (any systemd token): $(cryptsetup open --token-only $LUKS tany > /tmp/o 2>&1 && echo OPENS && cryptsetup close tany || echo "FAILS $(cat /tmp/o)")"
      say "clevis unlock: $(clevis luks unlock -d $LUKS -n tcl > /tmp/u 2>&1 && echo OPENS && cryptsetup close tcl || echo "FAILS $(cat /tmp/u)")"
      say DONE; sync; poweroff'
    timeout 900 "${QEMU_BASE[@]}" -drive file="$W/seed4.iso",media=cdrom -serial file:"$W/boot4.log" -no-reboot >/dev/null 2>&1 || true
    show "$W/boot4.log"
    ;;
cmd)   # cmd 'SHELL LINES' — one more boot running them (output → TPMT|), for poking at the state
    tpm_up
    N=$(date +%s)
    body=$(printf '%s\n' "$2" | sed 's/^/        /')   # the YAML block's indent on every line
    seed seedc "osa-tpm-c$N" "      LUKS=/dev/disk/by-id/virtio-osaluks
      (
$body
      ) 2>&1 | sed 's/^/TPMT| /' > /dev/ttyS0
      echo 'TPMT: DONE' > /dev/ttyS0; sync; poweroff"
    timeout 900 "${QEMU_BASE[@]}" -drive file="$W/seedc.iso",media=cdrom -serial file:"$W/cmd.log" -no-reboot >/dev/null 2>&1 || true
    show "$W/cmd.log"
    ;;
key)  shift; for k in "$@"; do sendkey "$k"; sleep 0.3; done ;;
type) shift; t=$1; for ((i = 0; i < ${#t}; i++)); do sendkey "${t:i:1}"; sleep 0.15; done ;;
shot)
    qmp "{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"$(realpath "$W")/$2.ppm\"}}" >/dev/null
    python3 -c "from PIL import Image; Image.open('$W/$2.ppm').save('$W/$2.png')"
    echo "$W/$2.png"
    ;;
stop) qmp '{"execute":"quit"}' >/dev/null 2>&1 || kill "$(cat "$W/qemu.pid")" 2>/dev/null || true ;;
*) sed -n '2,22p' "$0"; exit 2 ;;
esac
