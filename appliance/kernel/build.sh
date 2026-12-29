#!/bin/sh
# build.sh — build the pinned thin-appliance kernel (DESIGN §2.5 / 5b.2).
# Output: build/appliance-bzImage (a file WE own → readable, no sudo to boot).
# Needs: gcc make bc flex bison libelf-dev libssl-dev.
set -e
cd "$(dirname "$0")"
. ./VERSION
SRC="linux-$KVER"

[ -d "$SRC" ] || ./fetch.sh
cd "$SRC"

# Our KVM patches (patches/*.patch, -p1 against the pinned tree) — applied once; a tree that
# already has one is left alone, one that takes neither way stops the build.
for p in ../patches/*.patch; do
  [ -f "$p" ] || continue
  if patch -p1 -R --dry-run -s -f < "$p" >/dev/null 2>&1; then echo "  [patch] $(basename "$p") already applied"
  else patch -p1 -N -s < "$p" && echo "  [patch] $(basename "$p") applied"; fi
done

# the kernel's banner names who built it — not this computer's account and host name (tools/ship-names.py)
export KBUILD_BUILD_USER=os-adapter KBUILD_BUILD_HOST=os-adapter

make x86_64_defconfig
scripts/kconfig/merge_config.sh -m .config ../config-fragment
make olddefconfig
make -j"$(nproc)" bzImage
make -j"$(nproc)" modules

OUT=../../../build/appliance-bzImage
mkdir -p ../../../build
cp arch/x86/boot/bzImage "$OUT"

# Module tree -> build/appliance-modules/lib/modules/<kver>.  The real-HW GPU
# drivers are =m (config-fragment), so this tree is what appliance/build-initramfs.sh
# puts in the initramfs and what PID 1 modprobes from.  depmod runs here (INSTALL_MOD_PATH
# makes modules_install do it against the staging root) so modules.dep ships with
# the tree — busybox modprobe reads it to resolve amdgpu's helper chain, which is
# a dozen deep and not something /init should hardcode an order for.
MODS=../../../build/appliance-modules
rm -rf "$MODS"
make INSTALL_MOD_PATH="$(cd ../../.. && pwd)/build/appliance-modules" \
     INSTALL_MOD_STRIP=1 modules_install >/dev/null
# modules_install symlinks build/ and source/ back into this source tree; they are
# absolute paths into a gitignored directory and would be dangling on the target.
rm -f "$MODS"/lib/modules/*/build "$MODS"/lib/modules/*/source

echo "=== built $(cd ../../.. && realpath build/appliance-bzImage) ($(du -h "$OUT" | cut -f1)) ==="
echo "=== modules: $(find "$MODS" -name '*.ko*' | wc -l) .ko ($(du -sh "$MODS" | cut -f1)) ==="
echo "=== key config (want =y) ==="
grep -E "^CONFIG_KVM=|^CONFIG_KVM_AMD=|^CONFIG_DRM_BOCHS=|^CONFIG_DRM_VIRTIO_GPU=|^CONFIG_INPUT_EVDEV=|^CONFIG_VIRTIO_BLK=|^CONFIG_EXT4_FS=|^CONFIG_DRM_SIMPLEDRM=" .config
echo "=== GPU drivers (want =m, loaded off META) ==="
grep -E "^CONFIG_DRM_(AMDGPU|I915|NOUVEAU|RADEON)=" .config
