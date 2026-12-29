#!/usr/bin/env bash
# tools/update-vm-test.sh — the self-update in the appliance, QEMU + OVMF (DESIGN-SELF-UPDATE.md §구현 순서 4).
#
# A test install folder (boots the Manager · serial console) on an ext4 image; a fake release V.99
# (this folder's own boot/ with VERSION V.99, signed with the REAL update key) on a local http server
# the guest reaches at 10.0.2.2.  The Manager's OSAENV points the check there and sets the test knob
# OSA_UPDATE_TEST_FETCH=1 (what the user's «yes» will do, step 5).
#   boot 1: online → update-check finds V.99 → fetch (boot.new) → Manager «Power Off» (QMP keys) → swap
#   boot 2: «OS Adapter V.99» · the check finds nothing newer · Power Off
#   then the image: boot/VERSION V.99 · boot.old/VERSION = the old one · no boot.new
#
#   tools/update-vm-test.sh ui   — the same through the Manager (step 5), no test knob:
#   boot 1: the check notes V.99 (nothing else) · Power Off
#   boot 2: the Manager opens on «OS Adapter Update» (shot) → Enter = update → progress (shot) → ready →
#           Esc → the list says ready (shot) → Power Off → swap
#   boot 3: «OS Adapter V.99»
#   boot 4: GRUB «OS Adapter Manager (previous version)» → the old one from boot.old/
#
#   REL=build/release/V.99 tools/update-vm-test.sh ui   — §구현 순서 9: the same with a REAL release
#   (tools/make-release.sh --as-version V.99: SHIP build · signed kernel · the full bundle), then
#   boot 5: a tampered manifest (one byte) → «signature is NOT OS Adapter's», nothing noted
#   boot 6: an OLDER release, properly signed (version 0.7.50) → «none», nothing noted
#
#   BASE=build/release/A REL=build/release/B tools/update-vm-test.sh ui   — §나눠 받기 6: the folder's boot/ IS
#   release A (its bundle) and B is the update → only the pieces that differ are downloaded (core, ≈ 31 MB) ·
#   ext4: the rest are hard links (debugfs: «Links: 2») · FS=exfat: copies (no links there — the log is the check)
set -euo pipefail
MODE=${1:-}
cd "$(dirname "$0")/.."
K=${OSA_RELEASE_KEYS:-$HOME/.config/os-adapter-release}
W=build/vmtest/upd
rm -rf -- build/vmtest/upd
mkdir -p "$W"
D=$W/inst
tools/make-install-dir.sh "$D" --default-manager --no-mesa --no-gpu --no-midi --no-ffmpeg --no-freedos >/dev/null
if [ -n "${BASE:-}" ]; then           # the folder = release BASE (its boot/ · the folder's own grub/ kept)
    find "$D/boot" -mindepth 1 -maxdepth 1 ! -name grub -exec rm -rf {} +
    tar -C "$D/boot" -xf "$BASE"/osa-boot-*.tar
fi
OLD=$(cat "$D/boot/VERSION")
FS=${FS:-ext4}
mkdir -p "$W/srv/new"
if [ -n "${REL:-}" ]; then
    # a real release (make-release): its three files as they would sit on GitHub
    NEW=$(sed -n 's/^version //p' "$REL/osa-manifest.txt")
    for f in "$REL"/*; do ln "$f" "$W/srv/new/" 2>/dev/null || cp "$f" "$W/srv/new/"; done
    # room: the folder + a whole boot.new (FAT/exFAT copies · a release without pieces) + the downloads
    SIZE=(--size-mb $(( $(du -sm "$D" | cut -f1) + 2 * $(du -sm "$REL"/osa-boot-*.tar | cut -f1) + 400 )))
else
NEW=$OLD.99
SIZE=()
# the release: boot/ minus the folder's own grub/, VERSION = V.99
mkdir -p "$W/b"
tar -C "$D/boot" --exclude=./grub -cf - . | tar -C "$W/b" -xf -
echo "$NEW" > "$W/b/VERSION"
tar -C "$W/b" -cf "$W/srv/new/osa-boot-$NEW.tar" .
printf 'osa-update 1\nversion %s\nbundle %s %s %s\n' "$NEW" "osa-boot-$NEW.tar" "$(stat -c %s "$W/srv/new/osa-boot-$NEW.tar")" \
    "$(sha512sum "$W/srv/new/osa-boot-$NEW.tar" | cut -d' ' -f1)" > "$W/srv/new/osa-manifest.txt"
openssl pkeyutl -sign -rawin -inkey "$K/update-ed25519.key" -in "$W/srv/new/osa-manifest.txt" -out "$W/srv/new/osa-manifest.sig"
fi
PORT=$((20000 + RANDOM % 20000))
mkdir -p "$D/manager"
if [ "$MODE" = ui ]; then printf 'OSA_UPDATE_URL=http://10.0.2.2:%s/new\n' "$PORT" > "$D/manager/OSAENV"
else printf 'OSA_UPDATE_URL=http://10.0.2.2:%s/new\nOSA_UPDATE_TEST_FETCH=1\n' "$PORT" > "$D/manager/OSAENV"; fi
tools/make-install-disk.sh --install "$D" --out "$W/upd.img" --fs "$FS" --vol-dir / --part-name "OS Adapter" "${SIZE[@]}" >/dev/null
(cd "$W/srv" && exec python3 -m http.server "$PORT" --bind 127.0.0.1 >/dev/null 2>&1) & SRV=$!
trap 'kill $SRV 2>/dev/null || true' EXIT

qmp_shot() {      # QMP: screendump → $W/$1.png
    python3 - "$W/qmp.sock" "$(realpath "$W")/$1.ppm" <<'PY'
import json, socket, sys
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); f = s.makefile('rw')
f.readline(); f.write('{"execute":"qmp_capabilities"}\n'); f.flush(); f.readline()
f.write(json.dumps({"execute": "screendump", "arguments": {"filename": sys.argv[2]}}) + "\n"); f.flush(); f.readline()
PY
    python3 -c "from PIL import Image; Image.open('$W/$1.ppm').save('$W/$1.png')"
}
qmp_keys() {      # QMP: send each qcode
    python3 - "$W/qmp.sock" "$@" <<'PY'
import json, socket, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); f = s.makefile('rw')
f.readline(); f.write('{"execute":"qmp_capabilities"}\n'); f.flush(); f.readline()
for k in sys.argv[2:]:
    f.write(json.dumps({"execute": "send-key", "arguments": {"keys": [{"type": "qcode", "data": k}]}}) + "\n"); f.flush()
    f.readline(); time.sleep(0.4)
PY
}
boot() {          # boot N — run until the log shows $2, then Power Off in the Manager
    local n=$1 want=$2 log=$W/boot$1.log
    rm -f "$W/qmp.sock"
    QMP_SOCK=$W/qmp.sock IMG=$W/upd.img appliance/run-disk-qemu.sh > "$log" 2>&1 &
    local q=$!
    for _ in $(seq 1 120); do grep -aq "$want" "$log" && break; sleep 1; done
    grep -aq "$want" "$log" || { echo "[update-vm-test] boot $n: no «$want» after 120 s"; kill $q; return 1; }
    for _ in $(seq 1 30); do grep -aq "BOOT -> MANAGER" "$log" && break; sleep 1; done
    sleep 3
    qmp_keys end ret                       # the Manager's last row = Power Off
    for _ in $(seq 1 60); do kill -0 $q 2>/dev/null || break; sleep 1; done
    kill -0 $q 2>/dev/null && { echo "[update-vm-test] boot $n: still running after Power Off"; kill $q; return 1; }
    tr -d '\r' < "$log" | grep -a "OS Adapter [0-9]\|update-check\|update-fetch\|update-swap" | sed 's/^/    /' | cut -c1-200
}
if [ "$MODE" = ui ]; then
    echo "[update-vm-test] ui · boot 1 ($OLD): the check only notes it"
    boot 1 "update-check"
    echo "[update-vm-test] ui · boot 2: the Manager asks"
    rm -f "$W/qmp.sock"
    QMP_SOCK=$W/qmp.sock IMG=$W/upd.img appliance/run-disk-qemu.sh > "$W/boot2.log" 2>&1 &
    q=$!
    for _ in $(seq 1 60); do grep -aq "BOOT -> MANAGER" "$W/boot2.log" && break; sleep 1; done
    sleep 3; qmp_shot ask
    qmp_keys ret; sleep 1; qmp_shot downloading
    for _ in $(seq 1 900); do grep -aq "self-update: state 2 -> [34]" "$W/boot2.log" && break; sleep 1; done
    sleep 2; qmp_shot ready
    qmp_keys esc; sleep 1; qmp_shot list
    qmp_keys end ret
    for _ in $(seq 1 60); do kill -0 $q 2>/dev/null || break; sleep 1; done
    kill -0 $q 2>/dev/null && { echo "still running"; kill $q; exit 1; }
    tr -d '\r' < "$W/boot2.log" | grep -a "self-update\|update-swap" | sed 's/^/    /' | cut -c1-200
    echo "[update-vm-test] ui · boot 3"
    boot 3 "update-check"
    cp "$W/boot3.log" "$W/boot2.log"          # (the checks below read boot2.log)
    echo "    shots: $W/ask.png $W/downloading.png $W/ready.png $W/list.png"
else
echo "[update-vm-test] boot 1 ($OLD): check → fetch → Power Off → swap"
boot 1 "update-fetch"
echo "[update-vm-test] boot 2: the new version"
boot 2 "update-check"
fi
if [ "$MODE" = ui ]; then
    echo "[update-vm-test] ui · boot 4: GRUB «OS Adapter Manager (previous version)» → boot.old"
    rm -f "$W/qmp.sock"
    QMP_SOCK=$W/qmp.sock IMG=$W/upd.img appliance/run-disk-qemu.sh > "$W/boot4.log" 2>&1 &
    q=$!
    # the test image's GRUB hides its menu (1 s): Esc until it shows (serial terminal), then the entry
    for _ in $(seq 1 30); do [ -S "$W/qmp.sock" ] && break; sleep 0.2; done
    # not before GRUB runs — an Esc at the firmware screen opens OVMF's own setup
    for _ in $(seq 1 100); do grep -aq "BdsDxe: starting" "$W/boot4.log" && break; sleep 0.1; done
    for _ in $(seq 1 100); do grep -aq "previous version" "$W/boot4.log" && break; qmp_keys esc 2>/dev/null || true; sleep 0.2; done
    sleep 0.5; qmp_keys down ret
    for _ in $(seq 1 60); do grep -aq "BOOT -> MANAGER" "$W/boot4.log" && break; sleep 1; done
    sleep 3; qmp_shot prev; qmp_keys end ret
    for _ in $(seq 1 60); do kill -0 $q 2>/dev/null || break; sleep 1; done
    tr -d '\r' < "$W/boot4.log" | grep -a "\[init\].*OS Adapter [0-9]" | sed 's/^/    /' | cut -c1-200
    grep -aq "OS Adapter $OLD (install folder boot.old/)" "$W/boot4.log" || { echo "UPDVM: FAIL (previous version)"; exit 1; }
fi
if [ -n "${REL:-}" ]; then
    # nothing must be noted: UPDATE.INI says available = (empty) after each
    neg() {       # neg N «want in the log»
        boot "$1" "update-check"
        grep -aq "$2" "$W/boot$1.log" || { echo "UPDVM: FAIL (boot $1: no «$2»)"; exit 1; }
        tools/vol-file.sh "$W/upd.img" get /manager/UPDATE.INI "$W/ini" >/dev/null 2>&1 || : > "$W/ini"
        grep -q "^available *= *[0-9]" "$W/ini" && { echo "UPDVM: FAIL (boot $1 noted an update)"; cat "$W/ini"; exit 1; }
        echo "    boot $1: «$2» · nothing noted"
    }
    # the manifest the appliance reads first: format 2 when the release has one
    MF=osa-manifest; [ -f "$W/srv/new/osa-manifest-2.txt" ] && MF=osa-manifest-2
    echo "[update-vm-test] boot 5: a tampered manifest ($MF)"
    cp "$W/srv/new/$MF.txt" "$W/manifest.good"
    rm -f "$W/srv/new/$MF.txt"; sed 's/^version .*/version 9.9.9/' "$W/manifest.good" > "$W/srv/new/$MF.txt"
    neg 5 "signature is NOT OS Adapter"
    echo "[update-vm-test] boot 6: an older release, properly signed"
    rm -f "$W/srv/new/$MF.txt" "$W/srv/new/$MF.sig"
    sed 's/^version .*/version 0.7.50/' "$W/manifest.good" > "$W/srv/new/$MF.txt"
    openssl pkeyutl -sign -rawin -inkey "$K/update-ed25519.key" -in "$W/srv/new/$MF.txt" -out "$W/srv/new/$MF.sig"
    neg 6 "update-check:.*none"
    # the checks below read boot2.log for the new version (boot 3)
fi
if [ "$FS" != ext4 ]; then             # (vol-file reads ext4 only) — the logs say it
    grep -aq "OS Adapter $NEW (install folder boot/)" "$W/boot2.log" && grep -aqE "update-check:(.* )?none" "$W/boot2.log" &&
        echo "UPDVM: OK ($FS)" || { echo "UPDVM: FAIL ($FS)"; exit 1; }
    exit 0
fi
if [ -n "${BASE:-}" ]; then            # pieces: what the check counted · links
    tools/vol-file.sh "$W/upd.img" get /manager/UPDATE.INI "$W/ini" >/dev/null 2>&1 || true
    tools/vol-file.sh "$W/upd.img" get /boot/PIECES "$W/pieces" >/dev/null 2>&1 || true
    L=$(tools/vol-file.sh "$W/upd.img" ls /boot/MESA 2>/dev/null | awk '{print $NF}' | grep -m1 '^libLLVM' || true)
    links=$(tools/vol-file.sh "$W/upd.img" stat "/boot/MESA/$L" 2>/dev/null | sed -n 's/.*Links: \([0-9]*\).*/\1/p' | head -1)
    echo "    boot/PIECES: $(awk '{printf "%s ", $1}' "$W/pieces") · MESA/$L links: ${links:-?}"
fi
for p in /boot/VERSION /boot.old/VERSION; do
    tools/vol-file.sh "$W/upd.img" get "$p" "$W/v" >/dev/null 2>&1 && echo "    $p = $(cat "$W/v")" || echo "    $p: none"
done
tools/vol-file.sh "$W/upd.img" test /boot.new 2>/dev/null && echo "    ★boot.new still there" || echo "    boot.new: gone"
tools/vol-file.sh "$W/upd.img" get /boot/VERSION "$W/v" >/dev/null 2>&1
[ "$(cat "$W/v")" = "$NEW" ] && grep -aq "OS Adapter $NEW" "$W/boot2.log" && grep -aqE "update-check:(.* )?none" "$W/boot2.log" &&
    echo "UPDVM: OK" || { echo "UPDVM: FAIL"; exit 1; }
