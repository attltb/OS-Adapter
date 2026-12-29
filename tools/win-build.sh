#!/usr/bin/env bash
# tools/win-build.sh — the Windows programs, cross-built here (llvm-mingw · no root): build/win/
#   osa-install.exe   the installer core's helper (Inno runs it; also the CLI)
#   osa-disks.exe     «OS Adapter Disks» — the image mount bundle (Win32 · DESIGN-INSTALL-LAYOUT.md §이미지 마운트)
#   osa-manager.exe   «OS Adapter Manager» — starts osa-vmm.exe (tools/win-vmm-build.sh) as the remote Manager
# The toolchain: llvm-mingw (tools/tools.conf), else a mingw-w64 on PATH.
set -euo pipefail
cd "$(dirname "$0")/.."
B=$(tools/osa-tool.sh llvm-mingw 2>/dev/null) || B=
CC=${B:+$B/}x86_64-w64-mingw32-gcc
RC=${B:+$B/}x86_64-w64-mingw32-windres
command -v "$CC" >/dev/null || { echo "win-build: no $CC (tools/osa-tool.sh llvm-mingw)" >&2; exit 1; }
mkdir -p build/win
CORE="src/install/osi_core.c src/install/osi_disks.c src/install/osi_win.c src/install/osi_ext4.c src/install/osi_posix_win.c src/install/osi_import.c"
LIBS="-lole32 -lbcrypt -lvirtdisk -lrstrtmgr"
# §win-selfupdate: the update fetch (osi_update.c) checks releases with the update key's public half, as vmm.mk does
PUBKEY=$(head -c 64 keys/update-ed25519.pub)
for p in DISKS MANAGER INSTALL; do "$RC" -I resources/icons -DOSA_P_$p installer/windows/osa-ver.rc -O coff -o build/win/osa-ver-$p.res; done
"$CC" -O2 -w -c -o build/win/tweetnacl.o src/third_party/tweetnacl/tweetnacl.c        # third-party: as vmm.mk (-w)
"$CC" -O2 -Wall -Wextra -Isrc -static -DOSA_UPDATE_PUBKEY="\"$PUBKEY\"" -o build/win/osa-install.exe src/install/osa_install.c $CORE src/install/osi_pkg.c \
    src/install/osi_update.c build/win/tweetnacl.o build/win/osa-ver-INSTALL.res $LIBS
"$RC" -I installer/windows installer/windows/osa-disks.rc -O coff -o build/win/osa-disks.res
"$CC" -municode -mwindows -O2 -Wall -Wextra -Isrc -static -o build/win/osa-disks.exe src/install/osa_disks_win.c $CORE \
    build/win/osa-disks.res build/win/osa-ver-DISKS.res $LIBS -lcomctl32 -lshell32
# «OS Adapter Manager»: the launcher of the VMM (build/win/osa-vmm.exe — tools/win-vmm-build.sh) as the Manager
"$CC" -municode -mwindows -O2 -Wall -Wextra -Isrc -static -o build/win/osa-manager.exe src/install/osa_manager_win.c $CORE \
    build/win/osa-ver-MANAGER.res $LIBS -lshell32
ls -la build/win/osa-install.exe build/win/osa-disks.exe build/win/osa-manager.exe
