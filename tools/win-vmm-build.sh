#!/usr/bin/env bash
# tools/win-vmm-build.sh — the VMM for Windows (build/win/osa-vmm.exe), cross-built here with llvm-mingw.
# DESIGN: docs/platform/DESIGN-WINDOWS-PORT.md (사용자 11-25: 원격 관리자 = VMM 윈도우 이식의 1 단계 · 박스 러너가 잇는다).
#
#   tools/win-vmm-build.sh [-k]        -k = keep going (list every object that fails, then stop before the link)
#
# The compile commands are the Linux build's own (`make -B -n pivot` — every flag, define and per-object include),
# rewritten: the compiler → x86_64-w64-mingw32-gcc/g++, objects → build/win-obj/, plus the Windows layer
# (-include src/host/win/compat.h · -Isrc/host/win/include · SDL2 · MSYS2 freetype/zlib/x264 headers).
# The Linux host backends (WIN_DROP) are not built; src/host/win/*.c stand in (unported.c = their symbols).
# Generated sources (DSL · fonts · BIOS images · DSDTs) are made here first (below — no Linux genpack since 12-01).
# Tools (no root): places in tools/tools.conf — llvm-mingw · sdl2-win · msys2 (MSYS2 ucrt64
# packages freetype zlib x264 libpng bzip2 brotli harfbuzz graphite2 egl-headers, unpacked — egl-headers: host/virgl.c's
# types only; virglrenderer itself = tools/virgl-win/build.sh → ~/opt/virglrenderer-win, its DLLs copied below when there).
set -euo pipefail
cd "$(dirname "$0")/.."
KEEP=0; [ "${1:-}" = -k ] && KEEP=1
B=$(tools/osa-tool.sh llvm-mingw); SDL=$(tools/osa-tool.sh sdl2-win); MS=$(tools/osa-tool.sh msys2)
# video capture (§win-vidcap · loaded at run time — tools/avlib.c): FFmpeg = our own small build (tools/ffmpeg-win/build.sh ·
# 2026-12-25) · x264 · FLAC · libogg = MSYS2 ucrt64.  On Windows, where that script does not run, BtbN's ready-made one still does for
# trying things out — but a setup.exe with it cannot be given out: tools/make-sources.py --windows refuses its DLLs.
FF=${OSA_FFMPEG:-}
[ -n "$FF" ] || [ "$(uname -s)" != Linux ] || { OSA_MINGW=$B tools/ffmpeg-win/build.sh; FF=$PWD/build/ffmpeg-win/out; }
[ -n "$FF" ] || [ ! -d build/ffmpeg-win/out ] || FF=$PWD/build/ffmpeg-win/out
[ -n "$FF" ] || FF=$(ls -d "$HOME"/opt/ffmpeg-n*/ffmpeg-n*-win64-lgpl-shared* 2>/dev/null | tail -1)
command -v cygpath >/dev/null && [ -n "$FF" ] && FF=$(cygpath -m "$FF")   # native tools want C:/ paths
for x in "$B/x86_64-w64-mingw32-gcc" "$SDL/include/SDL2/SDL.h" "$MS/include/zlib.h" "$FF/include/libavcodec/avcodec.h" "$MS/include/x264.h"; do
    [ -e "$x" ] || { echo "win-vmm-build: missing $x (see the header)" >&2; exit 1; }
done
O=build/win-obj
mkdir -p "$O" build/win

# the Linux host backends — the box runner replaces them (src/host/win/unported.c holds their symbols meanwhile)
WIN_DROP="kvm host/ring0 host/alsa host/audio_mix host/pcspkr host/input_enum host/mouse_cpi
          host/cpu_pin host/hugepage host/net_bridge
          host/optical_dev_linux host/shmem host/vhost_user host/gl_dmabuf
          fs/posix_host guest/port/prt_usb guest/port/prt_host host/com_host"

# The generated sources (PIVOT_GEN_DEPS — DSL · jem · devspec · fonts · SeaBIOS/VBIOS ROMs · DSDTs · kvmvapic) are made
# here first, so a pull is all a Windows checkout needs (12-01 · 사용자: 리눅스 genpack 왕복 없이).  On Windows the
# i386 ELF side is ~/opt/i686-elf-* (CROSS_PREFIX — SeaBIOS · kvmvapic), iasl = ~/opt/acpica-* (osa-win-env.sh), and
# SeaBIOS's kconfig host tool gets tools/win-hostinc (mkdir · regex · uname stubs).  On Linux this is plain `make`.
GENVARS=()
if command -v i686-elf-gcc >/dev/null; then
    GENVARS=(CROSS_PREFIX=i686-elf- "HOSTCFLAGS=-I$PWD/tools/win-hostinc -include osa-host.h")
fi
# ★리눅스에서 돌리면 jem 이 리눅스 꼴 (창 세그먼트 = gs:) 로 생긴다 — 그 exe 의 JIT 은 윈도우에서 깨진다 (Makefile §win-fs 의 --winseg 는
#   OS=Windows_NT 일 때만 · build/jem_*.inc 는 리눅스 빌드와 같은 파일이라 여기서 바꾸지 않는다).  12-21: 그 exe 로 JIT · HYBRID 가 멈춰 헛조사.
[ "${OS:-}" = Windows_NT ] || echo "[win-vmm] ★리눅스 교차 빌드 — JIT (JIT_ONLY · HYBRID) 은 이 exe 로 못 쓴다 (jem 창 세그먼트 · §win-fs) · HV_ONLY 만 · 윈도우에서 빌드할 것" >&2
echo "[win-vmm] generated sources (make PIVOT_GEN_DEPS)"
make -s "${GENVARS[@]}" $(make -s --eval='osa-gen-deps: ; @echo $(PIVOT_GEN_DEPS)' osa-gen-deps 2>/dev/null | tail -1) \
    > build/win-gen.log 2>&1 || { tail -20 build/win-gen.log; echo "win-vmm-build: generated sources failed (build/win-gen.log)" >&2; exit 1; }

echo "[win-vmm] compile commands (make -n pivot)"
# The generated sources are taken as they are (-o): under `-n` a `$(MAKE) -C` recipe still runs, so the SeaBIOS
# sub-makes would build — and on Windows (no i386 ELF gcc) fail and cut the listing short.
GEN_OLD=""
for x in $(make -s --eval='osa-gen-deps: ; @echo $(PIVOT_GEN_DEPS)' osa-gen-deps 2>/dev/null | tail -1) \
         seabios-build seabios-isa-build seavgabios-build s3vbios-build stdvbios-build; do GEN_OLD="$GEN_OLD -o $x"; done
make -B -n $GEN_OLD pivot 2>/dev/null | grep -E "^(gcc|g\+\+) .* -c .*-o build/vmm-obj/" | grep -v "vmm-obj/harness/" > "$O/cmds.txt"
[ -s "$O/cmds.txt" ] || { echo "win-vmm-build: no compile commands from make -n pivot" >&2; exit 1; }

WINFLAGS="-include src/host/win/compat.h -Isrc/host/win/include -I$SDL/include -I$SDL/include/SDL2 -DSDL_MAIN_HANDLED
          -I$MS/include -I$MS/include/freetype2 -I$FF/include -D_FILE_OFFSET_BITS=64 -ferror-limit=0 -Wno-unused-command-line-argument
          -DZYCORE_STATIC_BUILD -DZYDIS_STATIC_BUILD -DLIBSLIRP_STATIC -Wno-error=implicit-function-declaration -Wno-error=int-conversion"
python3 - "$B" "$O" "$KEEP" "$WIN_DROP" "$WINFLAGS" <<'PY'
import sys, shlex, subprocess, os, concurrent.futures as cf
B, O, KEEP, DROP, WF = sys.argv[1], sys.argv[2], sys.argv[3] == '1', set(sys.argv[4].split()), shlex.split(sys.argv[5])
# the files that wait on eventfd/timerfd «fds» (host/win/fdemu.h — not global: r->read(…) device calls)
FDEMU = {'host/timer_timerfd', 'host/kvm_wait', 'host/sdl_input', 'host/vmm_test', 'host/virgl', 'guest/usb/usb_host'}
jobs = []
for c in open(f'{O}/cmds.txt'):
    a = shlex.split(c)
    out = a[a.index('-o') + 1]
    rel = out[len('build/vmm-obj/'):-2]
    if rel in DROP: continue
    src = [x for x in a[1:] if x.endswith(('.c', '.cpp', '.cc'))][-1]
    cxx = a[0] in ('g++', 'c++')
    a[0] = f"{B}/x86_64-w64-mingw32-{'g++' if cxx else 'gcc'}"
    a = [x for x in a if x not in ('-no-pie', '-D_REENTRANT') and not x.startswith('-I/usr/include')]
    a[a.index('-o') + 1] = f'{O}/{rel}.o'
    a[1:1] = WF + (['-include', 'src/host/win/fdemu.h'] if rel in FDEMU else [])
    jobs.append((src, f'{O}/{rel}.o', a))
for f in sorted(os.listdir('src/host/win')):
    if f.endswith('.c'):
        rel = 'host/win/' + f[:-2]
        jobs.append((f'src/host/win/{f}', f'{O}/{rel}.o',
                     [f'{B}/x86_64-w64-mingw32-gcc', '-O2', '-g', '-Wall', '-Wextra', '-Wno-missing-field-initializers',
                      '-MMD', '-MP', '-Isrc/host/shim', '-Itools/kvm-harness', '-Isrc', '-Ibuild', '-Ithird_party/zydis/include',
                      '-Ithird_party/zydis/dependencies/zycore/include'] + WF + ['-c', '-o', f'{O}/{rel}.o', f'src/host/win/{f}']))
def stale(src, obj):
    if not os.path.exists(obj): return True
    t = os.path.getmtime(obj)
    d = obj[:-2] + '.d'
    deps = [src, 'src/host/win/compat.h']
    if os.path.exists(d):
        deps += [x for x in open(d).read().replace('\\\n', ' ').split()[1:] if not x.endswith(':')]
    return any(os.path.exists(x) and os.path.getmtime(x) > t for x in deps)
todo = [j for j in jobs if stale(j[0], j[1])]
print(f"[win-vmm] {len(jobs)} objects · {len(todo)} to build", flush=True)
def run(j):
    os.makedirs(os.path.dirname(j[1]), exist_ok=True)
    r = subprocess.run(j[2], capture_output=True, text=True)
    return j, r
bad = []
with cf.ThreadPoolExecutor(4) as ex:
    for j, r in ex.map(run, todo):
        if r.returncode:
            bad.append(j[0]); open(j[1] + ".err", "w").write(r.stderr)   # the whole stderr (the console gets a few lines)
            errs = [l for l in r.stderr.split('\n') if 'error' in l]
            print(f"FAIL {j[0]}: {len(errs)} errors"); print('\n'.join(errs[:4 if KEEP else 30]))
            if not KEEP: break
open(f'{O}/objs.txt', 'w').write('\n'.join(j[1] for j in jobs) + '\n')
if bad:
    print(f"[win-vmm] {len(bad)} failed: " + ' '.join(bad)); sys.exit(1)
PY

# §dual-head: the second card = the same sources again with every global they define prefixed «c1_» (the Linux build:
# ld -r + objcopy --redefine-syms on the merged object).  COFF has no partial link here, so the same map is applied
# to each part — definitions and the parts' references to each other are renamed alike.
V1=$(grep '^build/win-obj/vga1/' "$O/objs.txt" || true)
if [ -n "$V1" ]; then
    mkdir -p "$O/vga1r"
    "$B/llvm-nm" --defined-only -g $V1 2>/dev/null | awk 'NF == 3 { print $3 " c1_" $3 }' | sort -u > "$O/vga1.syms"
    for f in $V1; do "$B/llvm-objcopy" --redefine-syms="$O/vga1.syms" "$f" "$O/vga1r/$(basename "$f")"; done
    grep -v '^build/win-obj/vga1/' "$O/objs.txt" > "$O/objs.link"; ls "$O"/vga1r/*.o >> "$O/objs.link"
else cp "$O/objs.txt" "$O/objs.link"; fi

echo "[win-vmm] link"
ROOT_O=$(cd "$O" && pwd)
# the manifest (src/host/win/osa-vmm.manifest — ANSI code page = UTF-8, which host/win/compat.c relies on)
( cd src/host/win && "$B/x86_64-w64-mingw32-windres" -O coff -o "$ROOT_O/res.o" osa-vmm.rc )
# §abs32: the JIT bakes C globals' addresses as abs32 (Linux = -no-pie).  An ASLR image sits at 0x7ff7… — so a fixed low base.
"$B/x86_64-w64-mingw32-g++" -O2 -g -o build/win/osa-vmm-debug.exe $(cat "$O/objs.link") "$O/res.o" \
    -Wl,--image-base=0x400000 -Wl,--disable-dynamicbase -Wl,--disable-high-entropy-va \
    -L"$SDL/lib" -lSDL2 -L"$MS/lib" -Wl,-Bstatic -lslirp -lglib-2.0 -lintl -liconv -lpcre2-8 -lfreetype -lharfbuzz -lgraphite2 -lpng16 -lbz2 -lbrotlidec -lbrotlicommon -lz \
    -Wl,-Bdynamic -lws2_32 -liphlpapi -lshlwapi -luuid -lwinmm -lole32 -lshell32 -luser32 -lgdi32 -lsetupapi -lcfgmgr32 -lsynchronization -ldwrite -lrpcrt4 -lusp10 -lwinspool -Wl,-Bstatic -lc++ -lc++abi -lunwind -lpthread -Wl,-Bdynamic -static-libgcc
"$B/llvm-strip" -o build/win/osa-vmm.exe build/win/osa-vmm-debug.exe     # the shipped one · -debug keeps the symbols
cp -f "$SDL/bin/SDL2.dll" build/win/
# §v3 virgl (DESIGN-WINDOWS-PORT 할 일 14) — optional: without the DLL virtio-gpu stays 2D
VG=$(tools/osa-tool.sh virgl-win 2>/dev/null) && cp -f "$VG/bin/libvirglrenderer-1.dll" "$VG/bin/libepoxy-0.dll" build/win/
# Glide PT (DESIGN-WINDOWS-PORT 할 일 12) — optional: tools/glide-host/build-win.sh; without it Glide programs do not start
[ -f build/glide/libglide2x.dll ] && cp -f build/glide/libglide2x.dll build/win/
# §usb-pass: UsbDk's installer, as released (tools/usbdk/VERSION) — the app offers it when a USB device is to go to a guest
. tools/usbdk/VERSION
DK=build/usbdk/UsbDk_${DKVER}_x64.msi
if ! echo "$DKSHA256  $DK" | sha256sum -c --quiet 2>/dev/null; then
    mkdir -p build/usbdk; curl -fsSL -o "$DK" "$DKURL"
    echo "$DKSHA256  $DK" | sha256sum -c --quiet || { rm -f "$DK"; echo "win-vmm-build: UsbDk is not the file it should be ($DKURL)" >&2; exit 1; }
fi
cp -f "$DK" build/win/
# §win-vidcap: the libraries recording loads (avlib.c) — next to the exe
rm -f build/win/swresample-*.dll                # (BtbN's avcodec needs it; ours does not)
cp -f "$FF"/bin/avutil-*.dll "$FF"/bin/avcodec-*.dll "$FF"/bin/avformat-*.dll \
      "$MS"/bin/libx264-*.dll "$MS"/bin/libFLAC.dll "$MS"/bin/libogg-0.dll "$B"/../x86_64-w64-mingw32/bin/libwinpthread-1.dll build/win/
[ ! -f "$FF/bin/swresample-6.dll" ] || cp -f "$FF"/bin/swresample-*.dll build/win/
cp -f "$FF/COPYING.LGPLv2.1" build/win/COPYING.LGPLv2.1.txt 2>/dev/null || cp -f "$FF/LICENSE.txt" build/win/COPYING.LGPLv2.1.txt
# what the libraries linked INTO the exe were (tools/make-sources.py --windows finds the MSYS2 packages they came from)
( cd "$MS/lib" && sha256sum libslirp.a libglib-2.0.a libintl.a libiconv.a libpcre2-8.a libfreetype.a libharfbuzz.a libgraphite2.a libpng16.a libbz2.a \
    libbrotlidec.a libbrotlicommon.a libz.a ) > build/win/STATIC-LIBS.txt
{ git rev-parse HEAD; git diff --quiet HEAD -- src third_party tools Makefile vmm.mk || echo "with uncommitted changes"; } > build/win/COMMIT.txt
ls -la build/win/osa-vmm.exe build/win/osa-vmm-debug.exe
