#!/usr/bin/env bash
# tools/pieces-update-selftest.sh — fetching by pieces (DESIGN-SELF-UPDATE.md §나눠 받기 · 구현 순서 4), on this box, no root.
# Small fake boot/ trees with the real piece layout (tools/pieces.conf), releases signed with the REAL update key,
# served by a local http server.  OSA_INSTALL_TOOL = the osa-install under test (default build/osa-install).
#   1 only core changed → the check says core's size · the fetch downloads core only · the rest are hard links
#     of boot/ (same inode) · swap → the new version · PIECES = the manifest's
#   2 mesa changed too → core + mesa
#   3 a folder without PIECES (from before) → computed, the same as 1
#   4 a damaged local file (PIECES still says «same») → noticed, that piece downloaded
#   5 a piece's tar altered (manifest untouched) → refused, boot.new gone
#   6 a site with only format 1 (an older release) → the whole bundle, as before
set -euo pipefail
cd "$(dirname "$0")/.."
K=${OSA_RELEASE_KEYS:-$HOME/.config/os-adapter-release}
OI=$(realpath "${OSA_INSTALL_TOOL:-build/osa-install}")
W=$(realpath "$(mktemp -d -p build)"); trap 'kill ${SRV:-} 2>/dev/null || true; rm -rf "$W"' EXIT
fail() { echo "PUPTEST: FAIL — $*"; exit 1; }
ok() { echo "PUPTEST: ok — $*"; }

# a boot/ tree like the payload, small: every member of every piece
fake_boot() {      # fake_boot DIR VERSION
    local b=$1
    mkdir -p "$b/ASSETS" "$b/PRINTER/FONTS" "$b/MESA" "$b/FFMPEG" "$b/MIDI" "$b/FREEDOS"
    echo "$2" > "$b/VERSION"
    head -c 900000 /dev/urandom > "$b/bzImage"; head -c 700000 /dev/urandom > "$b/initramfs.gz"
    echo logo > "$b/ASSETS/LOGO.BMP"; echo font > "$b/PRINTER/FONTS/a.ttf"
    head -c 2000000 /dev/urandom > "$b/OSAGPU.SQF"
    head -c 3000000 /dev/urandom > "$b/MESA/libLLVM.so"; head -c 500000 /dev/urandom > "$b/MESA/libgallium.so"
    head -c 1500000 /dev/urandom > "$b/FFMPEG/libavcodec.so"; head -c 800000 /dev/urandom > "$b/MIDI/GM.sf3"
    head -c 400000 /dev/urandom > "$b/FREEDOS/FDOS.OSAD"
}
# a release from a boot/ tree: pieces + format 2 (and format 1 unless «nof1») — as tools/make-release.sh lays it out
release() {        # release BOOTDIR SITEDIR [nof2]
    local b=$1 s=$2 v; v=$(cat "$1/VERSION")
    mkdir -p "$s"
    OSA_INSTALL_TOOL=$OI tools/write-pieces.sh "$b"
    tar -C "$b" -cf "$s/osa-boot-$v.tar" .
    printf 'osa-update 1\nversion %s\nbundle %s %s %s\n' "$v" "osa-boot-$v.tar" "$(stat -c %s "$s/osa-boot-$v.tar")" \
        "$(sha512sum "$s/osa-boot-$v.tar" | cut -d' ' -f1)" > "$s/osa-manifest.txt"
    openssl pkeyutl -sign -rawin -inkey "$K/update-ed25519.key" -in "$s/osa-manifest.txt" -out "$s/osa-manifest.sig"
    [ "${3:-}" = nof2 ] && return
    printf 'osa-update 2\nversion %s\n' "$v" > "$s/osa-manifest-2.txt"
    while read -r n m; do
        case "$n" in ''|'#'*) continue ;; esac
        local have=() x; for x in $m; do [ -e "$b/$x" ] && have+=("$x"); done
        tar -C "$b" --sort=name -cf "$s/osa-$n-$v.tar" "${have[@]}"
        printf 'piece %s %s %s %s %s\n' "$n" "$(awk -v n="$n" '$1==n {print $2}' "$b/PIECES")" "$(stat -c %s "$s/osa-$n-$v.tar")" \
            "$(sha512sum "$s/osa-$n-$v.tar" | cut -d' ' -f1)" "$m" >> "$s/osa-manifest-2.txt"
    done < tools/pieces.conf
    openssl pkeyutl -sign -rawin -inkey "$K/update-ed25519.key" -in "$s/osa-manifest-2.txt" -out "$s/osa-manifest-2.sig"
}
sz() { stat -c %s "$W/srv/$1/osa-$2-$3.tar"; }
ini() { sed -n "s/^$1 *= *//p" "$2/manager/UPDATE.INI"; }

fake_boot "$W/b0" 1.0
OSA_INSTALL_TOOL=$OI tools/write-pieces.sh "$W/b0"
# 1.1: only core (VERSION + kernel) · 1.2: also mesa · both from 1.0's files (cp -a: same content)
cp -a "$W/b0" "$W/b1"; echo 1.1 > "$W/b1/VERSION"; head -c 900000 /dev/urandom > "$W/b1/bzImage"; release "$W/b1" "$W/srv/r11"
cp -a "$W/b1" "$W/b2"; echo 1.2 > "$W/b2/VERSION"; head -c 3000000 /dev/urandom > "$W/b2/MESA/libLLVM.so"; release "$W/b2" "$W/srv/r12"
cp -a "$W/b1" "$W/b3"; echo 1.3 > "$W/b3/VERSION"; release "$W/b3" "$W/srv/r13" nof2
PORT=$((20000 + RANDOM % 20000))
(cd "$W/srv" && exec python3 -m http.server "$PORT" --bind 127.0.0.1 >/dev/null 2>&1) & SRV=$!
for _ in $(seq 50); do curl -s "http://127.0.0.1:$PORT/" >/dev/null && break; sleep 0.1; done
U=http://127.0.0.1:$PORT

folder() {         # folder NAME → $W/NAME, an install folder of 1.0
    rm -rf "$W/$1"; "$OI" create --payload "$W/b0" --dest "$W/$1" --vol-uuid 1 --vol-rel /x >/dev/null
}
fetchlog() { "$OI" update-fetch --dir "$1" --url "$2" 2>"$W/fetch.err"; }

# ---- 1
folder f1
[ "$("$OI" update-check --dir "$W/f1" --url "$U/r11")" = 1.1 ] || fail "1: check"
[ "$(ini size "$W/f1")" = "$(sz r11 core 1.1)" ] && ok "1: the check counts core only ($(ini size "$W/f1") of $(ini total "$W/f1") bytes)" || fail "1: size $(ini size "$W/f1")"
fetchlog "$W/f1" "$U/r11" >/dev/null || { cat "$W/fetch.err"; fail "1: fetch"; }
[ "$(grep -c '^osa-install: fetching' "$W/fetch.err")" = 1 ] && grep -q "fetching osa-core-1.1.tar" "$W/fetch.err" && ok "1: fetched core only" || { cat "$W/fetch.err"; fail "1: fetched more"; }
[ "$(stat -c %i "$W/f1/boot/MESA/libLLVM.so")" = "$(stat -c %i "$W/f1/boot.new/MESA/libLLVM.so")" ] && ok "1: the rest = hard links of boot/" || fail "1: not linked"
ls "$W/f1/.update"/osa-*.tar >/dev/null 2>&1 && fail "1: tars left in .update" || true
"$OI" update-swap --dir "$W/f1" >/dev/null
[ "$(cat "$W/f1/boot/VERSION")" = 1.1 ] && cmp -s <(awk '{print $1, $2}' "$W/f1/boot/PIECES") <(awk '{print $1, $2}' "$W/b1/PIECES") &&
    ok "1: swapped · PIECES = the release's" || fail "1: after swap"
cmp -s "$W/f1/boot/bzImage" "$W/b1/bzImage" && cmp -s "$W/f1/boot.old/bzImage" "$W/b0/bzImage" && ok "1: new kernel in boot/ · old in boot.old/" || fail "1: kernels"
# ---- 2
"$OI" update-check --dir "$W/f1" --url "$U/r12" >/dev/null
[ "$(ini size "$W/f1")" = "$(( $(sz r12 core 1.2) + $(sz r12 mesa 1.2) ))" ] && ok "2: core + mesa counted" || fail "2: size"
fetchlog "$W/f1" "$U/r12" >/dev/null || { cat "$W/fetch.err"; fail "2: fetch"; }
[ "$(grep -c '^osa-install: fetching' "$W/fetch.err")" = 2 ] && grep -q "osa-mesa-1.2" "$W/fetch.err" && ok "2: fetched core + mesa" || { cat "$W/fetch.err"; fail "2"; }
cmp -s "$W/f1/boot.new/MESA/libLLVM.so" "$W/b2/MESA/libLLVM.so" && ok "2: the new mesa" || fail "2: mesa content"
# ---- 3
folder f3; rm -f "$W/f3/boot/PIECES"
"$OI" update-check --dir "$W/f3" --url "$U/r11" >/dev/null
[ "$(ini size "$W/f3")" = "$(sz r11 core 1.1)" ] && ok "3: no PIECES → computed · core only" || fail "3: size $(ini size "$W/f3")"
fetchlog "$W/f3" "$U/r11" >/dev/null && [ "$(grep -c '^osa-install: fetching' "$W/fetch.err")" = 1 ] && ok "3: fetched core only" || fail "3: fetch"
# ---- 4
folder f4; head -c 800000 /dev/urandom > "$W/f4/boot/MIDI/GM.sf3"     # damaged; PIECES still says the old hash
fetchlog "$W/f4" "$U/r11" >/dev/null || { cat "$W/fetch.err"; fail "4: fetch"; }
grep -q "piece midi: this folder's copy does not match" "$W/fetch.err" && grep -q "osa-midi-1.1" "$W/fetch.err" &&
    cmp -s "$W/f4/boot.new/MIDI/GM.sf3" "$W/b1/MIDI/GM.sf3" && ok "4: a damaged local piece is fetched instead" || { cat "$W/fetch.err"; fail "4"; }
# ---- 5
folder f5; cp -a "$W/srv/r11" "$W/srv/r11x"; printf 'X' | dd of="$W/srv/r11x/osa-core-1.1.tar" bs=1 seek=5000 conv=notrunc 2>/dev/null
fetchlog "$W/f5" "$U/r11x" >/dev/null && fail "5: an altered tar was accepted" || true
grep -q "does not match the signed manifest" "$W/fetch.err" && [ ! -e "$W/f5/boot.new" ] && ok "5: altered tar refused · boot.new gone" || { cat "$W/fetch.err"; fail "5"; }
# ---- 6
folder f6
[ "$("$OI" update-check --dir "$W/f6" --url "$U/r13")" = 1.3 ] && [ "$(ini size "$W/f6")" = "$(stat -c %s "$W/srv/r13/osa-boot-1.3.tar")" ] || fail "6: check"
fetchlog "$W/f6" "$U/r13" >/dev/null && [ "$(cat "$W/f6/boot.new/VERSION")" = 1.3 ] && ok "6: format 1 only → the whole bundle" || { cat "$W/fetch.err"; fail "6"; }
echo "PUPTEST: OK"
