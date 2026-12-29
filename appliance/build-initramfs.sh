#!/bin/sh
# build-initramfs.sh — assemble the thin-appliance initramfs (DESIGN §2.5, 5b.1).
#
# Contents: static busybox + custom /init + the VMM (kvm-vmm-drm) and its shared
# libs + the KVM modules (decompressed, in dep order).  The guest FreeDOS image
# is NOT here — it's a separate disk (QEMU -drive / the guest partition), matching
# the final layout (§2.5: app in initramfs, guest data on its own partition).
# SeaBIOS is already compiled into the VMM (bios_init includes seabios.inc).
#
# Runs entirely as a normal user (modules/zstd are world-readable).
set -e
cd "$(dirname "$0")/.."   # repo root — paths below are root-relative
KREL=$(uname -r)
OUT=build/appliance-initramfs.gz   # generated: lives with the kernel it boots with
S=$(mktemp -d)
trap 'rm -rf "$S"' EXIT

mkdir -p "$S"/bin "$S"/usr/bin "$S"/lib/modules "$S"/lib64 \
         "$S"/lib/x86_64-linux-gnu "$S"/proc "$S"/sys "$S"/dev

make --no-print-directory build/appliance-busybox >/dev/null       # ours, pinned (appliance/busybox) — not this computer's package
cp build/appliance-busybox "$S"/bin/busybox

make --no-print-directory build/kvm-vmm-drm >/dev/null
# §initrd-slim (2026-11-24): debug info stripped — 38 MB of DWARF the appliance never reads,
# on the boot disk read of every boot.  .symtab stays (the crash handler's backtrace names).
# build/kvm-vmm-drm itself keeps it, for gdb / addr2line on the dev box.
strip --strip-debug -o "$S"/usr/bin/kvm-vmm-drm build/kvm-vmm-drm
# appliance-init's installer helper (mok-timeout-restore · the self-update · §win-boot-order checks).
# glibc only — already in the VMM's closure below.
make --no-print-directory build/osa-install >/dev/null
strip -o "$S"/usr/bin/osa-install build/osa-install

# §bm-install (2026-12-18): what osa-install asks about this computer's disks and firmware when the boot USB's Manager
# installs onto it.  Run through popen/system, so a /bin/sh too.  ~2.4 MB with libraries, before compression.
ln -s busybox "$S"/bin/sh
TOOLS=
for t in lsblk efibootmgr; do
    p=$(PATH="$PATH:/usr/sbin:/sbin" command -v $t) || { echo "[tools] ★no $t on this computer (util-linux · efibootmgr) - the appliance needs it" >&2; exit 1; }
    cp -L "$p" "$S"/usr/bin/$t; TOOLS="$TOOLS $p"
done
# no udev here: without this lsblk leaves the file systems, UUIDs and partition types empty (measured 2026-12-18)
lsblk --help | grep -q -- --properties-by || { echo "[tools] ★this lsblk has no --properties-by (util-linux 2.40 or newer)" >&2; exit 1; }
mv "$S"/usr/bin/lsblk "$S"/usr/bin/lsblk.bin
printf '#!/bin/sh\nexec /usr/bin/lsblk.bin --properties-by blkid "$@"\n' > "$S"/usr/bin/lsblk; chmod +x "$S"/usr/bin/lsblk

# VMM shared-lib closure (libdrm/libasound/libm/libc + ld-linux, and since the
# GPU postfx path landed, libEGL/libgbm/libGLESv2 too — those are DT_NEEDED, so
# the loader resolves them at exec and the VMM will not start without them).
#
# Mesa's BULK (libgallium/libLLVM/ICU, ~217 MB) is deliberately NOT here: it is
# only ever reached by dlopen, so it lives on the META partition instead
# (tools/stage-mesa.sh) and costs disk rather than RAM for every boot.  This
# closure stays ~7 MB.  If META has no Mesa, GL init fails and the CPU postfx
# path runs — supported, just slower.
for lib in $(ldd build/kvm-vmm-drm $TOOLS | awk '/=>/ {print $3} /ld-linux/ {print $1}' | sort -u); do
    [ -f "$lib" ] || continue
    case "$lib" in
        /lib64/*|*/ld-linux*) cp "$lib" "$S"/lib64/ ;;
        *)                    cp "$lib" "$S"/lib/x86_64-linux-gnu/ ;;
    esac
done

# No boot-splash cover: the kernel's own boot console (console=tty0) fills the
# pre-VMM gap instead of a splash image (see tools/make-install-dir.sh + host_drm.c).

# --- GPU driver MODULES (not their firmware) ---------------------------------
#
# The kernel builds KVM / DRM core / simpledrm / bochs / virtio-gpu / evdev /
# USB-HID / virtio-blk / nvme / ahci / ext4 / HDA builtin, so the boot needs no
# insmod.  The four real-HW GPU drivers are =m, and the modules ride HERE while
# their firmware rides META.
#
# Splitting them that way is what puts the GPU probe back in front of the
# boot-disk poll.  A driver's probe is slow (1.4 s for i915 on Coffee Lake) and
# the display is not ours until it finishes, so whether the POST is visible comes
# down to whether that probe starts before or after the VMM.  Builtin, it ran
# during kernel init and was always done first.  Put on META, it queued behind the
# 1.35 s USB poll and finished 1.4 s too late.  In the initramfs, /init can start
# it immediately and the poll runs alongside it (appliance-init phase A).
#
# The firmware cannot follow: ~300 MB across four vendors, RAM-resident for the
# whole session to use one machine's worth.  It stays on META, which is why only
# i915 can be probed early — see the phase A comment in appliance-init.
MODSRC=build/appliance-modules/lib/modules
if [ -d "$MODSRC" ]; then
    mkdir -p "$S"/lib/modules
    cp -a "$MODSRC"/* "$S"/lib/modules/
    echo "[modules] $(find "$S"/lib/modules -name '*.ko*' | wc -l) .ko bundled ($(du -sh "$S"/lib/modules | cut -f1))"
else
    echo "[modules] WARN: no $MODSRC — run appliance/kernel/build.sh (GPU will not come up)"
fi

# i915's DMC firmware, and ONLY that.  It is what lets the one early-probed driver
# be probed early with nothing missing: 1.2 MB against the 28 MB of the full i915
# tree and the ~300 MB of all four.  i915 tolerates its absence (intel_dmc_init
# returns void and its caller ignores the result, 6.12.93) but losing it costs the
# display's power-management states for the session, and 1.2 MB is not worth that.
#
# Everything else — including the rest of i915's tree — stays on META.
FWSRC=$(. appliance/firmware/VERSION && echo "appliance/firmware/linux-firmware-$FWVER")
if [ -d "$FWSRC/i915" ]; then
    mkdir -p "$S"/lib/firmware/i915
    cp "$FWSRC"/i915/*dmc* "$S"/lib/firmware/i915/ 2>/dev/null || true
    echo "[firmware] i915 DMC: $(ls "$S"/lib/firmware/i915 | wc -l) files ($(du -sh "$S"/lib/firmware/i915 | cut -f1))"
else
    echo "[firmware] WARN: no $FWSRC/i915 — run appliance/firmware/fetch.sh"
fi

# ── NIC 펌웨어 — GPU 와 달리 **initramfs 에 실어야 한다** ─────────────────────
# 유선 NIC 드라이버는 빌트인(=y)이라 META 가 마운트되기 **전에** probe 하고,
# r8169 는 인터페이스를 여는 시점에 `rtl_nic/<칩>.fw` 를 요청한다.  META 위의
# firmware_class path 는 그때 아직 없다.  316 KB 41개라 RAM 에 실어도 싸다.
#
# ★2026-08-22 실기에서 물린 자리다.  「NIC 은 펌웨어 안 쓴다」고 생각했는데
#   Intel(e1000/e1000e/igb)만 그렇고 **Realtek 은 쓴다** — 이 개발기의 온보드
#   `10ec:8168` 이 호스트에서 `ethtool -i` 로 `rtl8168h-2_0.0.2` 를 답한다.
if [ -d "$FWSRC/rtl_nic" ]; then
    mkdir -p "$S"/lib/firmware/rtl_nic
    cp "$FWSRC"/rtl_nic/*.fw "$S"/lib/firmware/rtl_nic/ 2>/dev/null || true
    echo "[firmware] rtl_nic: $(ls "$S"/lib/firmware/rtl_nic | wc -l) files ($(du -sh "$S"/lib/firmware/rtl_nic | cut -f1))"
else
    echo "[firmware] WARN: no $FWSRC/rtl_nic — Realtek NIC 이 펌웨어 없이 뜬다 (fetch.sh 재실행)"
fi
#
# Note what is NOT here: the developer's own /lib/firmware.  This used to copy
# /lib/firmware/amdgpu/{raven,raven2,picasso}* out of the build host's distro
# packages, so AMD support was limited to one GPU family and a build was only
# reproducible on a machine with the same packages installed.  Every blob now
# comes from a pinned linux-firmware release (appliance/firmware).

# libdrm reads GPU marketing names from /usr/share/libdrm/amdgpu.ids, and unlike
# Mesa's drirc (DRIRC_CONFIGDIR) and the GBM/glvnd search paths, that one is
# compiled in with no environment override -- so it cannot live on META with the
# rest of the Mesa userspace and has to sit at its absolute path here.  24 KB.
# Missing is not fatal (libdrm just logs "Cannot parse ASIC IDs" and reports an
# unknown name), but it is cheap to remove the unknown.
if [ -f /usr/share/libdrm/amdgpu.ids ]; then
    mkdir -p "$S"/usr/share/libdrm
    cp /usr/share/libdrm/amdgpu.ids "$S"/usr/share/libdrm/
    echo "[libdrm] amdgpu.ids bundled"
fi

# ALSA config tree: libasound's snd_config_update() reads /usr/share/alsa/
# alsa.conf at snd_pcm_open(); without it audio init fails outright ("Cannot
# access .../alsa.conf").  The VMM opens "default" and falls back to plughw:N
# (host_alsa), so we ship the config tree but NOT the pulse/pipewire plugin
# .so's — there is no user audio session here, so falling back to the raw card
# (the QEMU intel-hda → host audiodev, see run-disk-qemu.sh) is exactly right.
if [ -d /usr/share/alsa ]; then
    mkdir -p "$S"/usr/share
    cp -a /usr/share/alsa "$S"/usr/share/
    echo "[alsa] config tree bundled ($(du -sh "$S"/usr/share/alsa | cut -f1))"
fi

cp appliance/appliance-init "$S"/init
mkdir -p "$S"/etc
cp appliance/osa-drivers.sh "$S"/usr/bin/osa-drivers; chmod +x "$S"/usr/bin/osa-drivers      # §host-drivers
cp appliance/osa-gpu.sh "$S"/etc/osa-gpu.sh     # GPU bring-up, shared by /init and the VMM (§mgr-no-gpu)
# /etc/udhcpc.script — busybox udhcpc 의 임대 적용 훅.  udhcpc 는 주소를 «받기만»
# 하고 적용은 전적으로 이 스크립트가 한다(없으면 리스를 받고도 인터페이스가 그대로다).
# appliance-init 의 net_bringup 이 -s 로 이 경로를 준다.  ip/route 대신 ifconfig/route
# 를 쓰는 이유: udhcpc 가 넘겨주는 $subnet 은 점표기 넷마스크라 CIDR 변환이 필요 없다.
mkdir -p "$S"/etc
cat > "$S"/etc/udhcpc.script <<'UDHCPC'
#!/bin/busybox sh
# ★`#!/bin/sh` 로 쓰지 마라 — 이 initramfs 에는 /bin/sh 가 없다(PID 1 도
#   `#!/bin/busybox sh` 를 쓴다).  없으면 exec 이 ENOENT 로 죽는데, **udhcpc 는
#   임대를 받았으니 0 을 반환한다** — 그래서 「DHCP 성공, 그런데 주소가 안 붙음」이라는
#   조용한 실패가 된다.  실제로 그 모양으로 한 번 나왔고, 잡아 준 것은 반환코드가
#   아니라 net_bringup 이 **관측한 주소를 찍은 줄**(`ip=` 이 비어 있었다)이었다.
BB=/bin/busybox
case "$1" in
    deconfig)
        $BB ifconfig "$interface" 0.0.0.0 up 2>/dev/null
        ;;
    bound|renew)
        $BB ifconfig "$interface" "$ip" netmask "${subnet:-255.255.255.0}" up
        if [ -n "$router" ]; then
            $BB route del default gw 0.0.0.0 dev "$interface" 2>/dev/null
            for _r in $router; do $BB route add default gw "$_r" dev "$interface" 2>/dev/null; break; done
        fi
        # ★libslirp 은 게스트 DNS(10.0.2.3)로 온 질의를 여기 적힌 서버로 넘긴다.
        #   이 파일이 없으면 게스트의 이름 해석만 조용히 죽는다.
        : > /etc/resolv.conf
        for _d in $dns; do echo "nameserver $_d" >> /etc/resolv.conf; done
        ;;
esac
UDHCPC

chmod +x "$S"/init "$S"/bin/busybox "$S"/etc/udhcpc.script

# zstd, not gzip (§initrd-slim): smaller to read off the boot disk and faster for the kernel to
# unpack (CONFIG_RD_ZSTD).  The file keeps its .gz name — every install's machines.cfg names it,
# and the kernel picks the decompressor by magic, not by name.
( cd "$S" && find . -print0 | cpio --null -o -H newc 2>/dev/null | zstd -q -19 -T0 ) > "$OUT"
echo "built $OUT ($(du -h "$OUT" | cut -f1))"
