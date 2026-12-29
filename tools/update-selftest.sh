#!/usr/bin/env bash
# tools/update-selftest.sh — the self-update's three steps on this box, no root (DESIGN-SELF-UPDATE.md §구현 순서 3).
# A throw-away install folder (from build/payload), fake releases served by a local http server, signed with the
# REAL update key (~/.config/os-adapter-release — what build/osa-install trusts; tools/update-test-key.sh: without it).  Checks:
#   newer → check finds it · fetch stages boot.new (grub/ carried) · swap → boot = new, boot.old = old, marker
#   same version → none · older (replayed) → none · tampered bundle → fetch refuses · foreign signature → refused
set -euo pipefail
cd "$(dirname "$0")/.."
K=${OSA_RELEASE_KEYS:-$HOME/.config/os-adapter-release}
OI=$(realpath "${OSA_INSTALL_TOOL:-build/osa-install}")
W=$(realpath "$(mktemp -d -p build)"); trap 'kill ${SRV:-} 2>/dev/null || true; rm -rf "$W"' EXIT
fail() { echo "UPDTEST: FAIL — $*"; exit 1; }
ok() { echo "UPDTEST: ok — $*"; }

"$OI" create --payload build/payload --dest "$W/inst" >/dev/null
[ "$(cat "$W/inst/boot/VERSION")" = "$("$OI" version)" ] || fail "fresh folder version"
# release R(version, dir, [key]) — a bundle = the payload's boot/ with that VERSION
release() {
    local v=$1 d=$W/srv/$2 key=${3:-$K/update-ed25519.key}
    mkdir -p "$d" "$W/b-$v"
    tar -C build/payload --exclude=./EFI -cf - . | tar -C "$W/b-$v" -xf -
    echo "$v" > "$W/b-$v/VERSION"
    tar -C "$W/b-$v" -cf "$d/osa-boot-$v.tar" .
    printf 'osa-update 1\nversion %s\nbundle %s %s %s\n' "$v" "osa-boot-$v.tar" "$(stat -c %s "$d/osa-boot-$v.tar")" \
        "$(sha512sum "$d/osa-boot-$v.tar" | cut -d' ' -f1)" > "$d/osa-manifest.txt"
    openssl pkeyutl -sign -rawin -inkey "$key" -in "$d/osa-manifest.txt" -out "$d/osa-manifest.sig"
}
V=$("$OI" version)                    # the releases below are named after this tree's version
release $V.99 new
release $V same
release 0.6 old
release $V.100 tamper; printf 'X' | dd of="$W/srv/tamper/osa-boot-$V.100.tar" bs=1 seek=5000 conv=notrunc 2>/dev/null
openssl genpkey -algorithm ed25519 -out "$W/other.key" 2>/dev/null; release $V.98 foreign "$W/other.key"
PORT=$((20000 + RANDOM % 20000))
(cd "$W/srv" && exec python3 -m http.server "$PORT" --bind 127.0.0.1 >/dev/null 2>&1) & SRV=$!
for _ in $(seq 1 50); do curl -s "http://127.0.0.1:$PORT/" >/dev/null && break; sleep 0.1; done
U=http://127.0.0.1:$PORT

[ "$("$OI" update-check --dir "$W/inst" --url "$U/same")" = none ] && ok "same version → none" || fail "same"
[ "$("$OI" update-check --dir "$W/inst" --url "$U/old")" = none ] && ok "older (replayed) → none" || fail "old"
"$OI" update-check --dir "$W/inst" --url "$U/foreign" 2>"$W/e" && fail "foreign signature accepted"
grep -q "NOT OS Adapter" "$W/e" && ok "foreign signature → refused ($(cat "$W/e"))" || fail "foreign: $(cat "$W/e")"
[ "$("$OI" update-check --dir "$W/inst" --url "$U/new")" = $V.99 ] && ok "newer → $V.99" || fail "check new"
grep -q "^available = $V.99" "$W/inst/manager/UPDATE.INI" && ok "UPDATE.INI noted" || fail "UPDATE.INI"
"$OI" update-fetch --dir "$W/inst" --url "$U/tamper" 2>"$W/e" && fail "tampered bundle accepted"
grep -q "does not match" "$W/e" && [ ! -d "$W/inst/boot.new" ] && ok "tampered bundle → refused, nothing staged" || fail "tamper: $(cat "$W/e")"
[ "$("$OI" update-fetch --dir "$W/inst" --url "$U/new")" = "staged $V.99" ] && ok "fetch → staged" || fail "fetch"
[ -f "$W/inst/boot.new/grub/machines.cfg" ] && [ -f "$W/inst/boot.new/grub/loader.cfg" ] && ok "boot.new carries grub/" || fail "grub not carried"
[ "$(cat "$W/inst/boot/VERSION")" = $V ] && ok "boot/ untouched until the swap" || fail "boot changed early"
[ "$("$OI" update-swap --dir "$W/inst")" = $V.99 ] && ok "swap" || fail "swap"
[ "$(cat "$W/inst/boot/VERSION")" = $V.99 ] && [ "$(cat "$W/inst/boot.old/VERSION")" = $V ] && [ ! -e "$W/inst/boot.new" ] &&
    [ ! -e "$W/inst/boot/.staged" ] && ok "boot = $V.99 · boot.old = $V" || fail "after swap"
grep -q "^version = $V.99" "$W/inst/OSADAPTER.INI" && ok "marker version = $V.99" || fail "marker"
grep -q 'menuentry "OS Adapter Manager (previous version)"' "$W/inst/boot/grub/machines.cfg" &&
    grep -q '$osa_dir/boot.old/bzImage".* osa.bootdir=boot.old' "$W/inst/boot/grub/machines.cfg" &&
    ok "machines.cfg: «previous version» entry (boot.old)" || fail "no previous-version entry"
cp "$W/inst/boot/grub/machines.cfg" "$W/m1"; "$OI" grub-cfg --dest "$W/inst" >/dev/null 2>&1 || true
[ "$("$OI" update-swap --dir "$W/inst")" = "nothing staged" ] && ok "second swap → nothing" || fail "swap twice"
[ "$("$OI" update-check --dir "$W/inst" --url "$U/new")" = none ] && ok "after the update: $V.99 is not newer" || fail "recheck"
echo "UPDTEST: OK"
