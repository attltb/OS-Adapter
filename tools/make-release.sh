#!/usr/bin/env bash
# tools/make-release.sh — build a self-update release (docs/platform/DESIGN-SELF-UPDATE.md §구현 순서 2).
#
#   tools/make-release.sh        → build/release/<version>/
#       osa-boot-<version>.tar   the install folder's boot/ (what the self-update puts in place)
#       osa-manifest.txt         «osa-update 1» · version · the bundle's name, size, SHA-512
#       osa-manifest.sig         Ed25519 signature of osa-manifest.txt (the update key)
#   (the GitHub release carries these three; the appliance fetches releases/latest/download/osa-manifest.txt)
#       os-adapter_<version>-1_amd64.deb · os-adapter-<version>-linux-x86_64.tar.gz · os-adapter-<version>-1.x86_64.rpm
#                                the Linux installers, made from THIS release's signed payload (the RPM only where
#                                rpmbuild is — `sudo apt install rpm`) — the wizard from build/setup-gtk (built from HEAD) and the desktop Manager from build/manager-vm (tools/manager-vm-build.sh)
#       osa-source-<version>.tar.gz · osa-source-parts-<version>.tar · osa-source-ubuntu-<version>.tar · SOURCES-<version>.txt
#                                the complete source code of all the above (GPL — tools/make-sources.py).  ★Publish them WITH the
#                                release, always: the licences of what is in it ask for that.  Not made for --as-version (tests).
#
# The Windows setup.exe is built apart (docs/platform/DESIGN-SELF-UPDATE.md §릴리스의 소스 코드); then, for its libraries' source:
#       tools/make-sources.py --version <version> --windows <its /DSrc folder> --out build/release/<version>
#
# Built from the COMMITTED tree (git worktree at HEAD, build/release-tree) with SHIP=1 — no period ROM
# (ship-check) — so the dev box's own build/ (ROMs embedded, maybe in use) is never touched.  Things git
# does not carry are linked in: the kernel + its modules (the main tree's build/appliance-bzImage and
# build/appliance-modules — refused unless the kernel's inputs are HEAD's), the GPU firmware tree and the
# FreeDOS master New Machine offers (experiments/masters/installed/FREEDOS-cirrus-stock.osad).  The 86Box ROM set is NOT linked: nothing from it ships
# (the printer fonts it holds stay out too).
# The kernel is signed with the project Secure Boot key (sbsign) — DESIGN §Secure Boot (A).
# Private keys: $OSA_RELEASE_KEYS (default ~/.config/os-adapter-release — tools/release-keys.sh).
#
#   tools/make-release.sh --as-version V   TESTS ONLY (§구현 순서 9): the same build, but boot/VERSION and the
#                                          manifest say V (→ build/release/V) — an «update» to install over this
#                                          version's folder.  Never publish one.
#
# Pieces (DESIGN §나눠 받기): besides the whole bundle above (the bridge for 0.7, which reads only format 1) the
# release holds one tar per piece of tools/pieces.conf — osa-<piece>-<version>.tar — and osa-manifest-2.txt / .sig
# («osa-update 2» · «piece NAME CONTENT-HASH SIZE SHA512 MEMBER…»).  EVERY piece goes up with every release.
# A piece other than core whose content differs from the PREVIOUS release's (usually: this box's Mesa / FFmpeg
# packages were updated) stops the release unless named:   --accept mesa,ffmpeg
# The previous release: --prev DIR (one holding osa-manifest-2.txt) · else the release site's latest
# osa-manifest-2.txt · else the newest build/release/*/ older than this one · else none (the first piece release).
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$(pwd)
K=${OSA_RELEASE_KEYS:-$HOME/.config/os-adapter-release}
VER=$(tools/osa-version.sh)
AS="" ACCEPT="" PREV="" PV=""
while [ $# -gt 0 ]; do
    case "$1" in
    --as-version) AS=${2:?--as-version V}; shift 2 ;;
    --accept)     ACCEPT=${2:?--accept PIECE,…}; shift 2 ;;
    --prev)       PREV=${2:?--prev DIR}; shift 2 ;;
    *) echo "make-release: unknown $1" >&2; exit 2 ;;
    esac
done
T=build/release-tree
OUT=build/release/$VER
die() { echo "make-release: $*" >&2; exit 1; }

[ -f "$K/update-ed25519.key" ] && [ -f "$K/project-sb.key" ] && [ -f "$K/project-sb.pem" ] || die "no release keys in $K (tools/release-keys.sh)"
command -v sbsign >/dev/null || die "sbsign not found (sbsigntool)"
cmp -s keys/project-sb.pem "$K/project-sb.pem" || die "keys/project-sb.pem is not the key in $K"
[ -z "$(git status --porcelain -- src appliance tools Makefile keys installer)" ] ||
    echo "[release] ★uncommitted changes are NOT in the release (it is built from HEAD $(git rev-parse --short HEAD))"
git diff --quiet HEAD -- appliance/kernel/ || die "appliance/kernel/ differs from HEAD — commit it, then rebuild the kernel"
[ -f build/appliance-bzImage ] && [ build/appliance-bzImage -nt appliance/kernel/config-fragment ] ||
    die "build/appliance-bzImage is missing or older than config-fragment (make build/appliance-bzImage)"

# the wizard (GTK4) is built in a VM (tools/setup-gtk-vm-test.sh — this box has no GTK4 headers): the packages
# take it only when it was built from HEAD's src/install + po (no change since, and newer than their last commit)
SETUP_BIN=build/setup-gtk/osa-setup
[ -x "$SETUP_BIN" ] && [ -x build/setup-gtk/osa-disks ] && git diff --quiet HEAD -- src/install po &&
    [ "$(stat -c %Y "$SETUP_BIN")" -ge "$(git log -1 --format=%ct -- src/install po)" ] ||
    die "$SETUP_BIN is missing or older than HEAD's src/install · po — run tools/setup-gtk-vm-test.sh first"
# §remote — the desktop Manager's VMM, built on Ubuntu 24.04 from HEAD (tools/manager-vm-build.sh)
MGR_BIN=build/manager-vm/osa-vmm
MGR_SRC="src third_party Makefile vmm.mk osa-paths.conf"
[ -x "$MGR_BIN" ] && git diff --quiet HEAD -- $MGR_SRC &&
    [ "$(stat -c %Y "$MGR_BIN")" -ge "$(git log -1 --format=%ct -- $MGR_SRC)" ] ||
    die "$MGR_BIN is missing or older than HEAD's VMM sources — run tools/manager-vm-build.sh first"

echo "[release] $VER from HEAD $(git rev-parse --short HEAD) → $OUT"
git worktree remove --force "$T" 2>/dev/null || rm -rf -- build/release-tree
git worktree add -q --detach "$T" HEAD >/dev/null
mkdir -p "$T/build"
cp build/appliance-bzImage "$T/build/appliance-bzImage"
touch "$T/build/appliance-bzImage"
for d in appliance/busybox/busybox-*.tar.bz2; do [ -f "$d" ] && ln -s "$ROOT/$d" "$T/$d"; done       # (built there from the pinned source)
# its modules (GPU drivers — the same kernel build: appliance/kernel/build.sh writes both)
[ -d build/appliance-modules/lib/modules ] || die "no build/appliance-modules (appliance/kernel/build.sh)"
cp -a build/appliance-modules "$T/build/appliance-modules"
for d in appliance/firmware/linux-firmware-*; do [ -d "$d" ] && ln -s "$ROOT/$d" "$T/$d"; done
[ -d appliance/kernel/linux-6.12.93 ] && ln -s "$ROOT/appliance/kernel/linux-6.12.93" "$T/appliance/kernel/linux-6.12.93"
# OS Adapter's own Secure Boot GRUB kit (built in a VM — tools/grub-sb-vm-build.sh): the payload's grubx64-sb.efi
[ -x build/grub-osa/grub-mkimage ] || die "no build/grub-osa (tools/grub-sb-vm-build.sh)"
ln -s "$ROOT/build/grub-osa" "$T/build/grub-osa"
# New Machine's ready-to-use FreeDOS (GPL · tools/stage-freedos.sh): its master image lives outside git
F=experiments/masters/installed/FREEDOS-cirrus-stock.osad
[ -e "$F" ] || die "no $F (the FreeDOS that New Machine offers — is the data drive mounted?)"
mkdir -p "$T/$(dirname "$F")"; ln -s "$(realpath "$F")" "$T/$F"
(cd "$T" && make --no-print-directory SHIP=1 install-payload > ../release-build.log 2>&1) ||
    { tail -30 build/release-build.log; die "the SHIP=1 build failed (build/release-build.log)"; }
(cd "$T" && make --no-print-directory SHIP=1 ship-check) || die "ship-check failed — a period ROM is embedded"
(cd "$T" && tools/ship-names.py build/payload) || die "this computer's names are in the payload"

P=$T/build/payload
sbsign --key "$K/project-sb.key" --cert "$K/project-sb.pem" --output "$P/bzImage.signed" "$P/bzImage" >/dev/null
mv -f "$P/bzImage.signed" "$P/bzImage"
sbverify --cert keys/project-sb.pem "$P/bzImage" >/dev/null || die "sbverify failed"
# the Secure Boot GRUB (the payload's signed shim starts it — DESIGN-INSTALL-LAYOUT.md §mok-win)
sbsign --key "$K/project-sb.key" --cert "$K/project-sb.pem" --output "$P/EFI/grubx64-sb.efi.signed" "$P/EFI/grubx64-sb.efi" >/dev/null
mv -f "$P/EFI/grubx64-sb.efi.signed" "$P/EFI/grubx64-sb.efi"
sbverify --cert keys/project-sb.pem "$P/EFI/grubx64-sb.efi" >/dev/null || die "sbverify failed (grubx64-sb.efi)"
cp "$P/EFI/grubx64-sb.efi" "$P/GRUBX64.EFI"                 # the same, signed: the install folder's (§own-grub)
[ "$(cat "$P/VERSION")" = "$VER" ] || die "payload VERSION $(cat "$P/VERSION") ≠ $VER"
if [ -n "$AS" ]; then echo "[release] ★TEST release: VERSION $VER → $AS"; echo "$AS" > "$P/VERSION"; VER=$AS; OUT=build/release/$VER; fi
# boot/PIECES after the last change to the tree (the signed kernel · VERSION) — DESIGN §나눠 받기
(cd "$T" && OSA_INSTALL_TOOL=build/osa-install tools/write-pieces.sh build/payload)

rm -rf -- "build/release/$VER"
mkdir -p "$OUT"
B=osa-boot-$VER.tar
# boot/ = the payload without EFI/ (that is the installers' — the USB / Windows GRUB)
tar -C "$P" --exclude=./EFI --owner=0 --group=0 --numeric-owner -cf "$OUT/$B" .
printf 'osa-update 1\nversion %s\nbundle %s %s %s\n' "$VER" "$B" "$(stat -c %s "$OUT/$B")" \
    "$(sha512sum "$OUT/$B" | cut -d' ' -f1)" > "$OUT/osa-manifest.txt"
openssl pkeyutl -sign -rawin -inkey "$K/update-ed25519.key" -in "$OUT/osa-manifest.txt" -out "$OUT/osa-manifest.sig"
# check it the way a verifier holding only keys/update-ed25519.pub would
PUBDER=$(mktemp); trap 'rm -f "$PUBDER"' EXIT
{ printf '302a300506032b6570032100'; head -c 64 keys/update-ed25519.pub; } | xxd -r -p > "$PUBDER"
openssl pkeyutl -verify -rawin -pubin -keyform DER -inkey "$PUBDER" -in "$OUT/osa-manifest.txt" \
    -sigfile "$OUT/osa-manifest.sig" >/dev/null || die "the manifest signature does not verify with keys/update-ed25519.pub"

# ---- pieces (format 2) ----
declare -A HASH=() MEMB=()
while read -r n h; do HASH[$n]=$h; done < "$P/PIECES"
ORDER=()
declare -A OWN=()
while read -r n m; do
    case "$n" in ''|'#'*) continue ;; esac
    ORDER+=("$n"); MEMB[$n]=$m
    for x in $m; do OWN[$x]=$n; done
done < tools/pieces.conf
for e in "$P"/*; do                       # every top-level name in exactly one piece
    b=${e##*/}; case "$b" in EFI|PIECES) continue ;; esac
    [ -n "${OWN[$b]:-}" ] || die "boot/$b is in no piece — add it to tools/pieces.conf"
done
M2=$OUT/osa-manifest-2.txt
printf 'osa-update 2\nversion %s\n' "$VER" > "$M2"
for n in "${ORDER[@]}"; do
    f=osa-$n-$VER.tar
    # members that exist (an absent one is part of the content hash, not of the tar)
    have=(); for x in ${MEMB[$n]}; do [ -e "$P/$x" ] && have+=("$x"); done
    tar -C "$P" --sort=name --owner=0 --group=0 --numeric-owner -cf "$OUT/$f" "${have[@]}"
    printf 'piece %s %s %s %s %s\n' "$n" "${HASH[$n]}" "$(stat -c %s "$OUT/$f")" "$(sha512sum "$OUT/$f" | cut -d' ' -f1)" \
        "${MEMB[$n]}" >> "$M2"
done
openssl pkeyutl -sign -rawin -inkey "$K/update-ed25519.key" -in "$M2" -out "$OUT/osa-manifest-2.sig"
openssl pkeyutl -verify -rawin -pubin -keyform DER -inkey "$PUBDER" -in "$M2" -sigfile "$OUT/osa-manifest-2.sig" >/dev/null ||
    die "osa-manifest-2 does not verify with keys/update-ed25519.pub"

# ---- against the previous release: what would an updating user download? ----
PM=""
if [ -n "$PREV" ]; then PM=$PREV/osa-manifest-2.txt; [ -f "$PM" ] || die "no $PM"
else
    tmpm=$(mktemp); trap 'rm -f "$PUBDER" "$tmpm"' EXIT
    if curl -fsSL --max-time 20 -o "$tmpm" "$(sed -n 's/^#define OSI_UPDATE_URL "\(.*\)"/\1/p' src/install/osi.h)osa-manifest-2.txt" 2>/dev/null &&
       head -1 "$tmpm" | grep -q '^osa-update 2'; then PM=$tmpm; echo "[release] previous = the release site's latest"
    else
        for d in $(ls -d build/release/*/ 2>/dev/null); do
            v=$(basename "$d"); [ -f "$d/osa-manifest-2.txt" ] || continue
            [ "$(build/osa-install version-cmp "$v" "$VER" 2>/dev/null)" = -1 ] || continue
            if [ -z "$PM" ] || [ "$(build/osa-install version-cmp "$v" "$PV")" = 1 ]; then PM=$d/osa-manifest-2.txt; PV=$v; fi
        done
        [ -n "$PM" ] && echo "[release] previous = build/release/$PV (local)"
    fi
fi
if [ -z "$PM" ]; then
    echo "[release] no previous piece release to compare with — the first one"
else
    pv=$(sed -n 's/^version //p' "$PM")
    total=0; refuse=()
    for n in "${ORDER[@]}"; do
        old=$(awk -v n="$n" '$1=="piece" && $2==n {print $3}' "$PM")
        sz=$(awk -v n="$n" '$1=="piece" && $2==n {print $4}' "$M2")
        if [ "$old" = "${HASH[$n]}" ]; then printf '[release]   %-8s same\n' "$n"; continue; fi
        total=$((total + sz))
        printf '[release]   %-8s CHANGED  (+%d MB)\n' "$n" $(( (sz + 1048575) / 1048576 ))
        [ "$n" = core ] && continue
        case ",$ACCEPT," in *",$n,"*) ;; *) refuse+=("$n") ;; esac
    done
    echo "[release] $pv → $VER: an updating user downloads $(( (total + 1048575) / 1048576 )) MB"
    if [ ${#refuse[@]} -gt 0 ]; then
        rm -rf -- "$OUT"; git worktree remove --force "$T"
        die "piece(s) ${refuse[*]} changed since $pv — on purpose?  (this box's packages?)  Then: --accept $(IFS=,; echo "${refuse[*]}")"
    fi
fi
# ---- the Linux installers, from THIS release's payload (signed kernel + Secure Boot GRUB · SHIP=1) and tool ----
(cd "$T" && tools/make-deb.sh --version "$VER-1" --payload build/payload --tool build/osa-install --setup "$ROOT/$SETUP_BIN" \
    --manager "$ROOT/$MGR_BIN" --out "$ROOT/$OUT/os-adapter_${VER}-1_amd64.deb") || die "make-deb failed"
(cd "$T" && tools/make-tarball.sh --version "$VER" --payload build/payload --tool build/osa-install --setup "$ROOT/$SETUP_BIN" \
    --manager "$ROOT/$MGR_BIN" --out "$ROOT/$OUT/os-adapter-$VER-linux-x86_64.tar.gz") || die "make-tarball failed"
if command -v rpmbuild >/dev/null; then
    (cd "$T" && rm -rf build/rpmsrc && mkdir -p build/rpmsrc &&
     tools/make-deb.sh --tree build/rpmsrc/stage --payload build/payload --tool build/osa-install --setup "$ROOT/$SETUP_BIN" \
         --manager "$ROOT/$MGR_BIN" &&
     sed "s/^Version:.*/Version:        $VER/" installer/linux/os-adapter.spec > build/rpmsrc/os-adapter.spec &&
     rpmbuild -bb --quiet --with manager --define "_sourcedir $PWD/build/rpmsrc" --define "_rpmdir $PWD/build/rpmsrc/out" build/rpmsrc/os-adapter.spec &&
     cp build/rpmsrc/out/x86_64/os-adapter-"$VER"-*.rpm "$ROOT/$OUT/") || die "the RPM failed"
else
    echo "[release] ★no rpmbuild here — the RPM is not in this release (sudo apt install rpm · or tools/rpm-vm-test.sh)"
fi
tools/ship-names.py "$OUT"/os-adapter[_-]"$VER"* || { rm -rf -- "$OUT"; git worktree remove --force "$T"; die "this computer's names are in the installers"; }
# ---- the source code of everything in it (GPL · LGPL) ----
if [ -z "$AS" ]; then
    python3 tools/make-sources.py --version "$VER" --payload "$P" --out "$OUT" --rev "$(git -C "$T" rev-parse HEAD)" ||
        { rm -rf -- "$OUT"; git worktree remove --force "$T"; die "no complete source code — nothing to publish without it"; }
else
    echo "[release] ★TEST release: no source code beside it — never publish it"
fi
git worktree remove --force "$T"
echo "[release] $OUT:"; ls -la "$OUT"; cat "$OUT/osa-manifest.txt"; cut -c1-60 "$M2"
