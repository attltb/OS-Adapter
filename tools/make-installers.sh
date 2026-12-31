#!/usr/bin/env bash
# tools/make-installers.sh — every installer for HEAD in one go: .deb · .rpm · .tar.gz · the Windows setup.exe.
#
#   tools/make-installers.sh             → build/linux/{os-adapter_V-1_amd64.deb,os-adapter-V-1.x86_64.rpm,…tar.gz} · build/win/os-adapter-V-setup.exe
#   tools/make-installers.sh --linux     only the Linux three        --windows   only the setup.exe
#
# For trying and handing round: the payload is NOT signed.  A published release is tools/make-release.sh (signed · update manifests).
# About 10 minutes: the parts that do not wait for each other run together (at most two VMs + two compiles — 14 GB is enough).
#
#   payload ─┬─ gtk (the setup wizard, in a VM) ─┬─ packages (.deb · .rpm · .tar.gz)
#   manager ─┼───────────────────────────────────┘        manager = the desktop Manager, in a VM
#   win ─────┴─ iscc (setup.exe)                           win = the Windows programs, cross-built
#
# Built from the COMMITTED tree, in two worktrees kept between runs (the next one is quicker): build/setup-linux · build/setup-win —
# Windows apart, because OS=Windows_NT changes generated sources (build/jem_*.inc).  Logs: build/setup-log/<part>.log.
#
# Needs, besides what `make pivot` does:
#   both     build/appliance-bzImage + build/appliance-modules (appliance/kernel/build.sh) · build/grub-osa (tools/grub-sb-vm-build.sh) ·
#            appliance/firmware/linux-firmware-* (appliance/firmware/fetch.sh) · the FreeDOS master
#   Linux    build/vmtest/noble.img (tools/deb-vm-test.sh header) · rpmbuild (apt install rpm)
#   Windows  llvm-mingw · sdl2-win · msys2 · win-packages · inno of tools/tools.conf (tools/osa-tool.sh shows what is
#            here) · wine
# A part that carries this computer's account or host name stops it (tools/ship-names.py).
# Then try them: tools/pkg-vm-test.sh (deb · rpm) · tools/deb-vm-test.sh · tools/tar-vm-test.sh · tools/win10-vm.sh.
set -euo pipefail
cd -P "$(dirname "$0")/.."
R=$PWD
LIN=1 WIN=1
case "${1:-}" in '') ;; --linux) WIN=0 ;; --windows) LIN=0 ;; *) sed -n '2,/^set -/{/^set -/d;p}' "$0" >&2; exit 2 ;; esac
die() { echo "make-installers: $*" >&2; exit 1; }
V=$(git show HEAD:src/ui/version.h | sed -n 's/^#define OSA_VERSION[[:space:]]*"\(.*\)".*/\1/p'); [ -n "$V" ] || die "no version in HEAD's src/ui/version.h"
L=$R/build/setup-log WL=$R/build/setup-linux WW=$R/build/setup-win
FREEDOS=experiments/masters/installed/FREEDOS-cirrus-stock.osad

# ---- everything that must be there, before anything is built ----
exec 9> build/.setup-lock; flock -n 9 || die "already running"
[ -z "$(git status --porcelain -uno)" ] || echo "[installers] ★uncommitted changes are NOT in these installers (built from HEAD)"
K=build/appliance-bzImage
[ -f $K ] && [ -d build/appliance-modules/lib/modules ] || die "no kernel (appliance/kernel/build.sh)"
[ $K -nt appliance/kernel/config-fragment ] ||
    die "$K is older than config-fragment — appliance/kernel/build.sh (only comments changed? touch $K)"
# the kernel must have every ATA driver the configuration names (2026-12-28: an older one was nearly shipped)
for c in $(sed -n 's/^CONFIG_\(PATA_[A-Z0-9_]*\|ATA_GENERIC\)=m.*/\1/p' appliance/kernel/config-fragment); do
    m=${c,,}; [ "$m" = pata_pdc_old ] && m=pata_pdc202xx_old
    [ -n "$(find build/appliance-modules -name "$m.ko*")" ] || die "the kernel has no $m.ko — appliance/kernel/build.sh"
done
[ -x build/grub-osa/grub-mkimage ] || die "no build/grub-osa (tools/grub-sb-vm-build.sh)"
[ -e "$FREEDOS" ] || die "no $FREEDOS"
ls -d appliance/firmware/linux-firmware-* > /dev/null 2>&1 || die "no appliance/firmware/linux-firmware-* (appliance/firmware/fetch.sh)"
if [ $LIN = 1 ]; then
    [ -f build/vmtest/noble.img ] || die "no build/vmtest/noble.img (tools/deb-vm-test.sh header)"
    command -v rpmbuild > /dev/null || die "no rpmbuild (apt install rpm)"
fi
if [ $WIN = 1 ]; then
    command -v wine > /dev/null || die "no wine"
    # found here once and handed on: the build trees have no osa-paths.local.conf
    INNO=$(tools/osa-tool.sh inno)          # (one a line: set -e sees only the last $() of a line)
    OSA_MSYS2=$(tools/osa-tool.sh msys2)
    OSA_MINGW=$(tools/osa-tool.sh llvm-mingw)
    OSA_SDL2=$(tools/osa-tool.sh sdl2-win)
    OSA_WIN_PACKAGES=$(tools/osa-tool.sh win-packages); export OSA_MSYS2 OSA_MINGW OSA_SDL2 OSA_WIN_PACKAGES
    OSA_VIRGL=$(tools/osa-tool.sh virgl-win 2>/dev/null) && export OSA_VIRGL
fi

tree() {   # <dir> — a worktree at HEAD, its build/ kept
    git worktree prune
    [ -e "$1/.git" ] || git worktree add -q --detach "$1" HEAD
    [ -z "$(git -C "$1" status --porcelain -uno)" ] || die "$1 has changes of its own — it is only for building"
    git -C "$1" checkout -q --detach "$(git rev-parse HEAD)"
    mkdir -p "$1/build"
}
tree "$WL"; [ $WIN = 0 ] || tree "$WW"
rm -rf -- build/setup-log; mkdir -p "$L"

payload() {   # the install folder's boot/, no period ROM in it.  What git does not carry is linked in.
    cd "$R"
    cp build/appliance-bzImage "$WL/build/"; touch "$WL/build/appliance-bzImage"
    rsync -a --delete build/appliance-modules "$WL/build/"      # (only what changed: §disk-wear)
    local d; for d in appliance/busybox/busybox-*.tar.bz2 appliance/firmware/linux-firmware-*; do
        [ ! -e "$d" ] || [ -e "$WL/$d" ] || ln -s "$R/$d" "$WL/$d"
    done
    ln -sfn "$R/build/grub-osa" "$WL/build/grub-osa"
    mkdir -p "$WL/$(dirname $FREEDOS)"; ln -sfn "$(realpath $FREEDOS)" "$WL/$FREEDOS"
    cd "$WL"
    nice make --no-print-directory -j6 SHIP=1 install-payload
    make --no-print-directory SHIP=1 ship-check
    [ "$(cat build/payload/VERSION)" = "$V" ]
    tools/ship-names.py build/payload
}
manager() { cd "$R"; tools/manager-vm-build.sh; }
gtk() {       # builds the wizard and walks it, on a package without itself.  The 520 MB of driver and codec libraries, which the wizard
              # only copies and the VM never starts, are zeros of the same size: it installs and moves the folder some twenty times,
              # and QEMU writes no zeros (§disk-wear: 14 GB a run).  Not left out: «cancel» needs a copy that takes its time.
              # The whole package = tools/pkg-vm-test.sh.
    cd "$WL"; rm -rf -- build/payload-slim; cp -al build/payload build/payload-slim
    local f n; find build/payload-slim/{MESA,FFMPEG,OSAGPU.SQF} -type f -size +100k -printf '%s %p\n' |
        while read -r n f; do rm -f -- "$f"; truncate -s "$n" "$f"; done
    tools/make-deb.sh --payload build/payload-slim --tool build/osa-install --out "$L/wizardless.deb"; rm -rf -- build/payload-slim
    cd "$R"; tools/setup-gtk-vm-test.sh "$L/wizardless.deb"
    rm -f -- "$L/wizardless.deb"
}
packages() {
    cd "$WL"
    local out=$L/linux p r=0 pids=()
    local a=(--payload build/payload --tool build/osa-install --setup "$R/build/setup-gtk/osa-setup" --manager "$R/build/manager-vm/osa-vmm")
    mkdir -p "$out"; rm -rf -- build/rpmsrc; mkdir -p build/rpmsrc
    tools/make-deb.sh --tree build/rpmsrc/stage "${a[@]}"
    sed "s/^Version:.*/Version:        $V/" installer/linux/os-adapter.spec > build/rpmsrc/os-adapter.spec
    tools/make-deb.sh "${a[@]}" --out "$out/os-adapter_$V-1_amd64.deb" & pids+=($!)
    tools/make-tarball.sh "${a[@]}" --out "$out/os-adapter-$V-linux-x86_64.tar.gz" & pids+=($!)
    rpmbuild -bb --quiet --with manager --define "_sourcedir $PWD/build/rpmsrc" --define "_rpmdir $PWD/build/rpmsrc/out" \
        build/rpmsrc/os-adapter.spec & pids+=($!)
    for p in "${pids[@]}"; do wait "$p" || r=1; done
    [ $r = 0 ]
    mv build/rpmsrc/out/x86_64/os-adapter-"$V"-1.x86_64.rpm "$out/"
    rm -rf -- build/rpmsrc
    tools/ship-names.py "$out"
    (cd "$out" && sha256sum os-adapter* > SHA256SUMS)
    mkdir -p "$R/build/linux"; mv -f "$out"/* "$R/build/linux/"
}
win() {
    cd "$WW"
    # our FFmpeg and UsbDk's installer are fetched / built once and kept in the main build/
    [ -d build/ffmpeg-win ] || [ ! -d "$R/build/ffmpeg-win" ] || cp -a "$R/build/ffmpeg-win" build/
    . tools/usbdk/VERSION; local dk=UsbDk_${DKVER}_x64.msi
    [ -f "build/usbdk/$dk" ] || [ ! -f "$R/build/win/$dk" ] || { mkdir -p build/usbdk; cp "$R/build/win/$dk" build/usbdk/; }
    rm -rf -- build/win
    export OS=Windows_NT SHIP=1
    bash tools/glide-host/build-win.sh
    nice tools/win-vmm-build.sh
    tools/win-build.sh
    tools/ship-names.py $(ls -d build/win/* | grep -v -- -debug)     # what goes into the setup.exe (compressed: not to be looked into)
}
iscc() {      # build/isrc is also what tools/make-sources.py --windows takes
    cd "$WW"
    rm -rf -- build/isrc; mkdir -p build/isrc; cp -rl build/win build/isrc/win; ln -s "$WL/build/payload" build/isrc/payload
    local p=$PWD/build/isrc
    # C.UTF-8: under a Korean locale Inno stops in Wine with «Runtime error 217»
    WINEPREFIX=$INNO LC_ALL=C.UTF-8 WINEDEBUG=-all wine 'C:\Inno7\ISCC.exe' "/DSrc=Z:${p//\//\\}" installer/windows/os-adapter.iss
    mkdir -p "$R/build/win"; cp "build/isrc/win/os-adapter-$V-setup.exe" "$R/build/win/"
}

# job <part> [the parts it waits for …] — a part whose need failed is skipped
NAMES=() T0=$SECONDS
job() {
    local n=$1 d r; shift; NAMES+=("$n")
    (   for d in "$@"; do
            while [ ! -f "$L/$d.rc" ]; do sleep 1; done
            [ "$(cat "$L/$d.rc")" = 0 ] || { echo skipped > "$L/$n.rc"; echo "[installers] $n skipped ($d failed)"; exit 0; }
        done
        s=$SECONDS
        ( set -e; "$n" ) > "$L/$n.log" 2>&1 9>&-; r=$?
        echo $r > "$L/$n.tmp"; mv "$L/$n.tmp" "$L/$n.rc"
        if [ $r = 0 ]; then echo "[installers] $n ok ($((SECONDS - s)) s)"
        else echo "[installers] ★$n FAILED — $L/$n.log:"; tail -8 "$L/$n.log"; fi
    ) &
}
set +e
echo "[installers] $V from HEAD $(git rev-parse --short HEAD)"
job payload
if [ $LIN = 1 ]; then job manager; job gtk payload; job packages gtk manager; fi
if [ $WIN = 1 ]; then job win; job iscc win payload; fi
wait
for n in "${NAMES[@]}"; do [ "$(cat "$L/$n.rc" 2>/dev/null)" = 0 ] || exit 1; done
echo "[installers] done in $((SECONDS - T0)) s:"
[ $LIN = 0 ] || ls -la build/linux/*"$V"*
[ $WIN = 0 ] || ls -la "build/win/os-adapter-$V-setup.exe"
