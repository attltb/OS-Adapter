#!/bin/bash
# stage-mesa.sh — put Mesa's dlopen-only userspace into an image's META partition.
#
# The GPU postfx path (render/gl_postfx.c + host/drm_gl.c) needs Mesa at runtime.
# It splits in two, and the split is not cosmetic:
#
#   DT_NEEDED  libEGL / libgbm / libGLESv2 (+deps, 7.4 MB)
#              The loader resolves these at exec.  They MUST be in the initramfs
#              — if they are missing the VMM does not start at all.  They get
#              there for free via build-initramfs.sh's ldd closure.
#
#   dlopen     the DRI loader shim, libgallium, libLLVM, ICU (~217 MB)
#              Reached only when a GL context is actually created, so they can
#              live on disk.  That keeps the initramfs (which is RAM-resident for
#              the whole session) small, and makes Mesa's absence a graceful
#              degradation: GL init fails -> CPU postfx, which is supported.
#
# Everything lands under META:/MESA, and appliance/appliance-init points
# LD_LIBRARY_PATH + LIBGL_DRIVERS_PATH at it before exec'ing the VMM.
#
# Usage: tools/stage-mesa.sh --dir DIR
#   DIR = an install folder's boot/ (docs/platform/DESIGN-INSTALL-LAYOUT.md) — plain files.
#   (Until 2026-11-13 this wrote into an image's META partition with mtools.)
set -eu
export LC_ALL=C          # sort and comm must order alike (Ubuntu 26.04's do not in ko_KR — the stage stopped there)
# ★제어 터미널을 뗀다 (mtools 를 쓰던 때의 규칙 — 남겨도 해가 없다).  mtools 는 이름 충돌 질문(이미 있는 디렉터리에
#   mmd 등)을 stdin 이 아니라 /dev/tty 로 직접 묻는다.  대화형 `make new-qemu` 에서는 그 질문이 (문구는
#   2>/dev/null 로 버려진 채) 터미널을 붙잡아, q 를 눌러야 넘어갔다 — Mesa·MIDI 가 이미 실린 이미지를
#   다시 스테이징할 때마다 (재현본 마스터가 그렇다).  새 세션 + stdin EOF 면 질문은 그냥 실패하고 넘어간다.
[ -n "${STAGE_SETSID:-}" ] || exec env STAGE_SETSID=1 setsid -w "$0" "$@"
exec </dev/null

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

OUTDIR=""
while [ $# -gt 0 ]; do
    case "$1" in
        --dir)         shift; OUTDIR=$1 ;;
        *)             echo "usage: $0 --dir DIR"; exit 2 ;;
    esac
    shift
done
OUTDIR=${OUTDIR:-}
[ -n "$OUTDIR" ] || { echo "usage: $0 --dir DIR"; exit 2; }
# ★Ask the image where its app partition is.  The default used to be a copy of
# `133120 * 512`; it stayed right only as long as nobody moved the layout, and
# nothing would have told us when someone did.

VMM=build/kvm-vmm-drm
[ -f "$VMM" ] || { echo "[mesa] build $VMM first"; exit 2; }

LIBDIR=/usr/lib/x86_64-linux-gnu
DRIDIR=$LIBDIR/dri
[ -d "$DRIDIR" ] || { echo "[mesa] no Mesa DRI directory ($DRIDIR)"; exit 2; }

STAGE=$(mktemp -d); trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/MESA/dri"

# What the initramfs already carries — do not duplicate it onto META.  (Harmless
# but it would waste ~7 MB and make the two copies drift.)
ldd "$VMM" | awk '/=>/ {print $3}' | grep -v '^$' | sort -u > "$STAGE/init-set"

# The dlopen ROOTS.  Every one of these is loaded by name at runtime, so ldd on
# the VMM will never mention them and forgetting one is invisible until the
# hardware says no.  That is not hypothetical: the first version of this script
# staged only the DRI shim, and real HW came back with "gbm_create_device
# failed" because libgbm dlopens its backend out of a directory of its own.
#
#   dri/libdril_dri.so   the DRI loader, opened via LIBGL_DRIVERS_PATH
#   gbm/dri_gbm.so       the GBM backend, opened via GBM_BACKENDS_PATH
#   libEGL_mesa.so.0     libEGL.so.1 is glvnd's dispatcher, not Mesa; it reads
#                        the vendor JSON and dlopens this by name
#   libgallium-*.so      the megadriver the first two pull in
#
# Their DT_NEEDED closures are unioned (that is where libLLVM -> libxml2 -> ICU
# arrives).  Adding a root here is the ONLY place this list should grow.
DLOPEN_ROOTS="$DRIDIR/libdril_dri.so $LIBDIR/gbm/dri_gbm.so $LIBDIR/libEGL_mesa.so.0"
for g in "$LIBDIR"/libgallium-*.so; do
    [ -e "$g" ] && DLOPEN_ROOTS="$DLOPEN_ROOTS $g"
done
#   libvirglrenderer.so.1  §v3 — virtio-gpu's 3D mode (host/virgl.c dlopens it by SONAME;
#                          absent = the card stays 2D).  Its closure brings libepoxy.
[ -e "$LIBDIR/libvirglrenderer.so.1" ] && DLOPEN_ROOTS="$DLOPEN_ROOTS $LIBDIR/libvirglrenderer.so.1"

{
    for r in $DLOPEN_ROOTS; do
        [ -e "$r" ] || { echo "[mesa] MISSING dlopen root: $r" >&2; continue; }
        echo "$r"
        ldd "$r" | awk '/=>/ {print $3}'
    done
} | grep -v '^$' | sort -u > "$STAGE/mesa-raw"

comm -23 "$STAGE/mesa-raw" "$STAGE/init-set" > "$STAGE/mesa-set"

n=0
while read -r lib; do
    [ -f "$lib" ] || continue
    cp -L "$lib" "$STAGE/MESA/"
    n=$((n + 1))
done < "$STAGE/mesa-set"

# Mesa dlopens "<driver>_dri.so" out of LIBGL_DRIVERS_PATH.  On disk those names
# are symlinks to the one loader shim, but META is FAT and has no symlinks, so
# each wanted name becomes its own copy (117 KB each).  Only the drivers that can
# appear on x86 hardware we target are staged — the full set is ~50 names, most
# of them ARM display controllers.
for d in iris crocus i915 radeonsi r600 r300 nouveau zink swrast kms_swrast virtio_gpu vmwgfx; do
    [ -e "$DRIDIR/${d}_dri.so" ] || continue
    cp -L "$DRIDIR/${d}_dri.so" "$STAGE/MESA/dri/${d}_dri.so"
done

# libgbm looks for its backend in a directory of its own (GBM_BACKENDS_PATH).
mkdir -p "$STAGE/MESA/gbm"
[ -e "$LIBDIR/gbm/dri_gbm.so" ] && cp -L "$LIBDIR/gbm/dri_gbm.so" "$STAGE/MESA/gbm/"

# Mesa reads per-application driver config from a data dir whose default is
# /usr/share/drirc.d -- a path the thin appliance does not have.  It honours
# DRIRC_CONFIGDIR, so stage it here and point that at it.
mkdir -p "$STAGE/MESA/drirc.d"
for c in /usr/share/drirc.d/*.conf; do
    [ -e "$c" ] && cp -L "$c" "$STAGE/MESA/drirc.d/"
done

# glvnd picks its EGL vendor by reading these JSON files
# (__EGL_VENDOR_LIBRARY_DIRS); the JSON names libEGL_mesa.so.0, which is
# resolved through LD_LIBRARY_PATH from MESA/ above.
mkdir -p "$STAGE/MESA/glvnd/egl_vendor.d"
for j in /usr/share/glvnd/egl_vendor.d/*.json; do
    [ -e "$j" ] && cp -L "$j" "$STAGE/MESA/glvnd/egl_vendor.d/"
done

echo "[mesa] staging $n libs + $(ls "$STAGE/MESA/dri" | wc -l) DRI names"
echo "[mesa] size: $(du -sh "$STAGE/MESA" | cut -f1)"

# FAT needs the long names intact (libgallium-25.2.8-0ubuntu0.24.04.2.so is the
# SONAME libdril_dri.so asks for; an 8.3-mangled name would simply not be found).
# The install volume (NTFS · ext4 · exFAT) keeps long names as they are.
mkdir -p "$OUTDIR" && rm -rf "$OUTDIR/MESA" && cp -a "$STAGE/MESA" "$OUTDIR/" \
    || { echo "[mesa] FAIL: copy into $OUTDIR failed"; exit 3; }
echo "[mesa] staged $OUTDIR/MESA ($(du -sh "$OUTDIR/MESA" | cut -f1))"
