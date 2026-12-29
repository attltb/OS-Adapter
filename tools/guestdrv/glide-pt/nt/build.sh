#!/bin/bash
# nt/build.sh <out-dir> — osapt.sys (X2 G6 · the NT-family half · osapt.c) + osasetup.exe (its installer).  Toolchain = llvm-mingw (i686 · ddk headers ·
# ntoskrnl import lib) — OSA_LLVM_MINGW or ~/opt/llvm-mingw-* (as tools/guestdrv/nt-bochs/build.sh).
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd); O=$1; mkdir -p "$O/nt"
LM=${OSA_LLVM_MINGW:-$(ls -d "$HOME"/opt/llvm-mingw-* 2>/dev/null | tail -1)}
CC=$LM/bin/i686-w64-mingw32-gcc
[ -x "$CC" ] || { echo "nt/build.sh: no llvm-mingw i686 compiler (OSA_LLVM_MINGW)" >&2; exit 1; }
$CC -O2 -Wall -Wno-pragma-pack -fno-builtin -fno-stack-protector -mno-stack-arg-probe -I"$LM/i686-w64-mingw32/include/ddk" \
    -c "$H/osapt.c" -o "$O/nt/osapt.o"
$CC -nostdlib -shared -Wl,--entry,_DriverEntry@8 -Wl,--subsystem,native -o "$O/osapt.sys" "$O/nt/osapt.o" -lntoskrnl
python3 "$H/../../nt-bochs/pefix.py" "$O/osapt.sys"          # XP subsystem version · checksum
# OSASETUP.EXE — the NT installer on the CD (XP binds the function with machine.inf's NO_DRV first · osasetup.c)
# msvcrt mingw (as GLIDE2X.DLL) — llvm-mingw here is the UCRT flavour, whose api-ms-win-crt-* DLLs XP does not have
i686-w64-mingw32-gcc -O2 -Wall -mwindows -static-libgcc -o "$O/osasetup.exe" "$H/osasetup.c"
python3 "$H/../../nt-bochs/pefix.py" "$O/osasetup.exe"
