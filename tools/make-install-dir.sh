#!/usr/bin/env bash
# tools/make-install-dir.sh — an OS Adapter INSTALL FOLDER (docs/platform/DESIGN-INSTALL-LAYOUT.md)
#
#   tools/make-install-dir.sh DIR [--machine NAME=INI]... [options]
#
#   DIR/boot/bzImage · initramfs.gz      the appliance (kernel + the VMM's initramfs)
#   DIR/boot/MESA/ · MIDI/ · PRINTER/ · OSAGPU.SQF  shared assets (tools/stage-*.sh --dir)
#   DIR/boot/grub/machines.cfg           one GRUB menu entry per machine
#   DIR/boot/grub/loader.cfg             what a GRUB elsewhere puts in its own config to
#                                        reach this folder (search + source machines.cfg)
#   DIR/machines/NAME/                   a machine folder (tools/make-machine-dir.sh) — settings only
#   DIR/disks/NAME-C.IMG …               the shared disk pool: each machine's hard disk images,
#                                        moved out of its folder and renamed NAME-<file>
#                                        (TOPOLOGY.INI `image =` follows — DESIGN-INSTALL-LAYOUT.md
#                                        §머신 = 설정 · 디스크 = 공유 풀)
#
# Options:
#   --machine NAME=INI   add / remake machine NAME from INI (repeatable; existing
#                        machines not named are kept, and listed in machines.cfg)
#   --machine-dir NAME=PATH  add machine NAME as a hard-linked copy of an existing machine
#                        folder (the appliance axes reuse the run's own — Makefile machine-dir)
#   --keep               remake named machines with --keep (disks · CMOS · snapshots stay)
#   --default NAME       machines.cfg boots machine NAME by default instead of the first entry —
#                        for TEST images (qrun · new-qemu · new-install boot one machine).
#                        ★The installer never passes it: machines.cfg is sourced into the
#                        HOST's GRUB, where a `set default` would steal the host's default.
#   --default-manager    the same for the Manager entry (last in the list, §grub-order) —
#                        test images with [install] boot = manager.
#   --vol-uuid UUID      the filesystem UUID of the volume DIR will live on, and
#   --vol-dir PATH       DIR's path on that volume ("/OS Adapter"; "/" = DIR is the volume) — both go into
#                        loader.cfg.  Leave out when not known yet (make-install-disk.sh
#                        rewrites loader.cfg once it has formatted the volume).
#   --bare-metal         no console=ttyS0 (real hardware has no UART — the old mkimage.sh BARE_METAL)
#   --kernel-args "..."  extra kernel cmdline tokens for every entry (osaenv.X=Y · kvm_run_secs=N)
#   --no-assets          skip MESA · MIDI · PRINTER · OSAGPU.SQF (faster; CPU postfx, silent MIDI, no printer)
#   --no-mesa · --no-gpu · --no-midi · --no-ffmpeg · --no-glide   skip just that one (FFMPEG = video capture · §avlib ·
#                                    GLIDE = the Glide pass-through host library · X2)
#   --no-kernel          no boot/bzImage · initramfs.gz — a dev-box install folder (make new · prun
#                        run the VMM in it directly; [install] boot = manager)
#   --no-freedos         skip boot/FREEDOS (New Machine's ready-to-use FreeDOS — staged even with --no-assets)
#   --boot-only          only kernel · initramfs · machines.cfg (a KEEP refresh of an image)
#   --loader-only        only (re)write boot/grub/loader.cfg (with --vol-uuid / --vol-dir)
#
# The machines.cfg entries expect three GRUB variables, exported by loader.cfg:
#   osa_root (the volume's GRUB device) · osa_vol (its fs UUID) · osa_dir (DIR's path on it).
set -euo pipefail
cd "$(dirname "$0")/.."
DIR="" KEEP="" DEFAULT="" DEFAULT_MGR=0 BARE=0 KARGS="" NO_ASSETS=0 VOL_UUID="" VOL_DIR="" LOADER_ONLY=0 BOOT_ONLY=0
NO_MESA=0 NO_GPU=0 NO_MIDI=0 NO_FFMPEG=0 NO_GLIDE=0 NO_FREEDOS=0 NO_KERNEL=0
MACHINES=() MDIRS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --machine)     MACHINES+=("$2"); shift 2 ;;
        --machine-dir) MDIRS+=("$2"); shift 2 ;;
        --boot-only)   BOOT_ONLY=1; shift ;;
        --no-mesa)     NO_MESA=1; shift ;;
        --no-gpu)      NO_GPU=1; shift ;;
        --no-midi)     NO_MIDI=1; shift ;;
        --no-ffmpeg)   NO_FFMPEG=1; shift ;;
        --no-glide)    NO_GLIDE=1; shift ;;
        --no-freedos)  NO_FREEDOS=1; shift ;;
        --no-kernel)   NO_KERNEL=1; shift ;;
        --keep)        KEEP=--keep; shift ;;
        --default)     DEFAULT="$2"; shift 2 ;;
        --default-manager) DEFAULT_MGR=1; shift ;;
        --bare-metal)  BARE=1; shift ;;
        --kernel-args) KARGS="$2"; shift 2 ;;
        --no-assets)   NO_ASSETS=1; shift ;;
        --loader-only) LOADER_ONLY=1; shift ;;
        --vol-uuid)    VOL_UUID="$2"; shift 2 ;;
        --vol-dir)     VOL_DIR="$2"; shift 2 ;;
        -*) echo "make-install-dir: unknown option $1" >&2; exit 1 ;;
        *)  DIR="${1%/}"; shift ;;
    esac
done
[ -n "$DIR" ] || { sed -n '2,30p' "$0"; exit 1; }
# writes loader.cfg · machines.cfg (src/install).  OSA_INSTALL_TOOL = a ready one instead of the Linux build
#   (Windows: build/win/osa-install.exe — tools/wbox.sh · tools/write-pieces.sh reads the same variable)
OSAI=${OSA_INSTALL_TOOL:-build/osa-install}
[ -n "${OSA_INSTALL_TOOL:-}" ] || make --no-print-directory build/osa-install >/dev/null
write_loader() {   # <uuid> <dir>  ("/" = the install folder is the volume itself)
    # The text is the installer core's (src/install · osa-install loader-cfg) — one copy.
    "$OSAI" loader-cfg --dest "$DIR" --vol-uuid "$1" --vol-rel "$( [ "$2" = / ] && echo "" || echo "$2" )"
}
if [ "$LOADER_ONLY" = 1 ]; then
    [ -n "$VOL_UUID" ] || { echo "make-install-dir: --loader-only needs --vol-uuid" >&2; exit 1; }
    mkdir -p "$DIR/boot/grub"; write_loader "$VOL_UUID" "${VOL_DIR:-/OS Adapter}"
    echo "[install] loader.cfg: vol=$VOL_UUID dir=${VOL_DIR:-/OS Adapter}"; exit 0
fi
KERNEL=build/appliance-bzImage INITRD=build/appliance-initramfs.gz
mkdir -p "$DIR/boot/grub" "$DIR/machines"
# the version this boot/ is (DESIGN-SELF-UPDATE.md — the self-update compares against it)
tools/osa-version.sh > "$DIR/boot/VERSION"
if [ "$NO_KERNEL" = 1 ]; then
    rm -f "$DIR/boot/bzImage" "$DIR/boot/initramfs.gz"
    echo "[install] $DIR/boot: no kernel (--no-kernel — a dev-box install folder the VMM runs in directly)"
else
    [ -f "$KERNEL" ] && [ -f "$INITRD" ] || { echo "make-install-dir: build the appliance first (make appliance-kernel appliance-initramfs)" >&2; exit 1; }
    cp "$KERNEL" "$DIR/boot/bzImage"
    cp "$INITRD" "$DIR/boot/initramfs.gz"
    echo "[install] $DIR/boot: kernel + initramfs"
fi

# A skipped asset is ABSENT, not stale: a folder reused across builds must not keep
# last time's Mesa when this build says --no-mesa.
if [ "$BOOT_ONLY" = 0 ]; then
    { [ "$NO_ASSETS" = 1 ] || [ "$NO_MESA" = 1 ]; } && rm -rf -- "$DIR/boot/MESA"
    { [ "$NO_ASSETS" = 1 ] || [ "$NO_GPU"  = 1 ]; } && rm -f  -- "$DIR/boot/OSAGPU.SQF"
    { [ "$NO_ASSETS" = 1 ] || [ "$NO_MIDI" = 1 ]; } && rm -rf -- "$DIR/boot/MIDI"
    { [ "$NO_ASSETS" = 1 ] || [ "$NO_FFMPEG" = 1 ]; } && rm -rf -- "$DIR/boot/FFMPEG"
    { [ "$NO_ASSETS" = 1 ] || [ "$NO_GLIDE" = 1 ]; } && rm -rf -- "$DIR/boot/GLIDE"
    [ "$NO_ASSETS" = 1 ] && rm -rf -- "$DIR/boot/PRINTER"
fi
if [ "$NO_ASSETS" = 0 ] && [ "$BOOT_ONLY" = 0 ]; then
    [ "$NO_MESA" = 1 ] || tools/stage-mesa.sh --dir "$DIR/boot" || echo "[install] (Mesa not staged — CPU postfx)"
    [ "$NO_GPU"  = 1 ] || tools/stage-gpu.sh  --dir "$DIR/boot" || echo "[install] (GPU firmware not staged)"
    [ "$NO_MIDI" = 1 ] || tools/stage-midi.sh --dir "$DIR/boot" || echo "[install] (MIDI not staged)"
    [ "$NO_FFMPEG" = 1 ] || tools/stage-ffmpeg.sh --dir "$DIR/boot" || echo "[install] (FFmpeg not staged — no video capture)"
    [ "$NO_GLIDE" = 1 ] || tools/stage-glide.sh --dir "$DIR/boot" || echo "[install] (Glide host library not staged — no Glide pass-through)"
    # The ESC/P 2 printer's fonts (guest/port/prt_escp.c looks in <assets>/PRINTER/FONTS) —
    # resources/printer-fonts: GNU FreeFont (roman · sansserif · courier) + FX Matrix · OCR-A ·
    # script, all free (README.md there — they ship, licences alongside).  Without them a
    # printer in Setup is not plugged in (the log says so); ~6 MB.
    rm -rf -- "$DIR/boot/PRINTER" && mkdir -p "$DIR/boot/PRINTER/FONTS/LICENSES" &&
        cp resources/printer-fonts/*.ttf resources/printer-fonts/*.otf resources/printer-fonts/README.md "$DIR/boot/PRINTER/FONTS/" &&
        cp resources/printer-fonts/LICENSES/* "$DIR/boot/PRINTER/FONTS/LICENSES/"
fi

# The POST logo: every machine whose Logo is (auto) reads it from here (no copy per machine
# — 2026-12-20).  A few KB; staged even with --no-assets.
if [ "$BOOT_ONLY" = 0 ]; then
    mkdir -p "$DIR/boot/ASSETS"
    [ -f resources/logo.bmp ]      && cp resources/logo.bmp      "$DIR/boot/ASSETS/LOGO.BMP"
    rm -f -- "$DIR/boot/ASSETS/MARK.BMP"     # our old default mark (gone 2026-12-20) in a reused folder
fi

# FreeDOS for New Machine (tools/stage-freedos.sh, 15 MB) — staged even with --no-assets:
# it is what a fresh install's first machine is made from, not an optional speed-up.
if [ "$BOOT_ONLY" = 0 ]; then
    rm -rf -- "$DIR/boot/FREEDOS"
    [ "$NO_FREEDOS" = 1 ] || tools/stage-freedos.sh --dir "$DIR/boot" || echo "[install] (FreeDOS not staged — New Machine offers an empty disk only)"
fi

check_name() { case "$1" in ""|*/*|*\"*|*" "*) echo "make-install-dir: bad machine name '$1'" >&2; exit 1 ;; esac; }

# The shared disk pool: a machine folder made by make-machine-dir.sh carries its run copies in
# disks/ (the harness's own pool) — here they move to DIR/disks as NAME-<file> and the machine's
# TOPOLOGY.INI · TOPOLOGY.DEFAULTS.INI `image = <file>` lines follow.  sed -i writes a new file,
# so a hard-linked copy (--machine-dir) never edits the run's own TOPOLOGY.INI.
pool_out() {
    local name=$1 md="$DIR/machines/$1" f
    [ -d "$md/disks" ] || return 0
    mkdir -p "$DIR/disks"
    for f in "$md"/disks/*; do
        [ -f "$f" ] || continue
        f=${f##*/}
        mv -f -- "$md/disks/$f" "$DIR/disks/$name-$f"
        local re; re=$(printf '%s' "$f" | sed 's/[.[\*^$/]/\\&/g')
        for t in "$md/TOPOLOGY.INI" "$md/TOPOLOGY.DEFAULTS.INI"; do
            [ -f "$t" ] && sed -i -E "s/^([[:space:]]*image[[:space:]]*=[[:space:]]*)$re[[:space:]]*$/\\1$name-$f/I" "$t"
        done
        echo "[install] disk pool: $name-$f (machine $name)"
    done
    rmdir -- "$md/disks" 2>/dev/null || true
}
# --keep: the machine's pool images go back under their own names first, so make-machine-dir.sh
# --keep finds them where it keeps disks (and pool_out moves them out again).
pool_in() {
    local name=$1 md="$DIR/machines/$1" f
    [ -d "$DIR/disks" ] && [ -d "$md" ] || return 0
    for f in "$DIR/disks/$name-"*; do
        [ -f "$f" ] || continue
        mkdir -p "$md/disks"
        f=${f##*/}
        mv -f -- "$DIR/disks/$f" "$md/disks/${f#"$name-"}"
    done
}
# Delete the machine's pool files — not those of another machine whose name begins with «NAME-»
# (a · a-b: a-b-C.IMG matches a-* too).  Whose a file is = the machine folders beside it.
pool_rm() {
    local name=$1 f o
    for f in "$DIR/disks/$name-"*; do
        [ -f "$f" ] || continue
        for o in "$DIR/machines/$name-"*/; do
            [ -d "$o" ] || continue
            o=${o%/}; o=${o##*/}
            case "${f##*/}" in "$o-"*) continue 2 ;; esac
        done
        rm -f -- "$f"
    done
}

for m in ${MACHINES[@]+"${MACHINES[@]}"}; do
    name=${m%%=*} ini=${m#*=}; check_name "$name"
    # remade (not --keep): the machine's old pool files go — a COW overlay or .cowbase left there would be picked up by the
    #   new machine's disk of the same name (disk.c §run-cow reads <image>.cowbase · tools/wbox.sh §wbox-cow)
    if [ -n "$KEEP" ]; then pool_in "$name"; else pool_rm "$name"; fi
    tools/make-machine-dir.sh --config "$ini" $KEEP "$DIR/machines/$name"
    rm -f -- "$DIR/machines/$name/ASSETS/LOGO.BMP"     # a lone machine folder's; here boot/ASSETS has it
    pool_out "$name"
done
for m in ${MDIRS[@]+"${MDIRS[@]}"}; do
    name=${m%%=*} src=${m#*=}; check_name "$name"
    [ -f "$src/.ini-stamp" ] || { echo "make-install-dir: $src is not a machine folder" >&2; exit 1; }
    rm -rf -- "${DIR:?}/machines/$name"
    pool_rm "$name"
    cp -al "$src" "$DIR/machines/$name" 2>/dev/null || cp -a "$src" "$DIR/machines/$name"
    echo "[install] machine $name <- $src (hard links)"
    pool_out "$name"
done

# ---- boot/grub/machines.cfg -------------------------------------------------
# The kernel cmdline — written by the installer core now (src/install/osi_core.c kernel_common;
# these notes stay here, with the test images that use most of the knobs):
#  · §no-linux-screen (2026-11-24): NO console on the screen (CLAUDE.md: Linux is never
#    seen) — with the kernel's FRAMEBUFFER_CONSOLE_DEFERRED_TAKEOVER, fbcon never takes the
#    screen, so the firmware's / GRUB's picture stays until the VMM draws.  (It was
#    console=tty0: /init's «[init] …» lines showed, and fbcon lit every connected output
#    with them.)  console=ttyS0 (= /dev/console) routes PID-1 /init's stdout — and so the
#    VMM's serial_printf — to the QEMU serial, for capture.  ★Bare-metal HW has no UART:
#    ttyS0 as /dev/console wedges the boot there (per-char 8250 timeouts), so
#    --bare-metal uses console=ttynull (CONFIG_NULL_TTY) — output goes nowhere.
#  · vt.global_cursor_default=0 — no blinking text cursor if a VT is ever drawn anyway.
#  · video=efifb:auto — the kernel's EFI stub switches the firmware screen to its largest GOP
#    mode (= the lit monitor's native size, from its EDID) before boot, as a distro GRUB's
#    gfxmode=auto does.  The Manager finds the firmware's monitor by that size (§mgr-fw-monitor);
#    our own GRUB leaves the firmware default (1024x768 on the dev PC, 11-24) — no output has it.
#  · §vcpu-isol — the last core (N) is the vCPU's: nohz_full / rcu_nocbs push kernel
#    threads, unbound workqueues and timers to the housekeeping cores (cpu_pin.c puts
#    the vCPU there).  ★isolcpus= is NOT used — its flag parser skips `N` as an unknown
#    flag and the CPU list comes out empty (6.12 kernel/sched/isolation.c).
#  · tsc=nowatchdog — the clocksource watchdog misjudges the TSC as unstable on the busy
#    isolated core, falls back to hpet and nohz_full can no longer stop the tick.  The
#    target hardware has an invariant TSC.
#  · hugepages=32 — 64 MB of 2 MB pages reserved at boot for the JIT block table (§tab-huge).
#  · quiet; GRUB's 1 s hidden timeout (loader side) is the window to press ESC and edit
#    the cmdline — osaenv.NAME=VALUE tokens become exported knobs (appliance-init).
# Plus the three osa.* that tell appliance-init where the install folder is.  GRUB
# quotes an argument with a space in it, so "osa.dir=$osa_dir" survives «/OS Adapter».
# §no-linux-screen: no console on the screen — real hardware ttynull, test images the serial
# port only (the harness reads it; the screen stays what real hardware shows).
CFG="$DIR/boot/grub/machines.cfg"
# The kernel line (above) and the entries are the installer core's (src/install/osi_core.c
# kernel_common · osi_machines_cfg_text) — the test images and the installer write one text.
"$OSAI" grub-cfg --dest "$DIR" $( [ "$BARE" = 1 ] && echo --bare-metal ) \
    ${KARGS:+--kernel-args "$KARGS"} ${DEFAULT:+--default "$DEFAULT"} $( [ "$DEFAULT_MGR" = 1 ] && echo --default-manager )
echo "[install] $CFG: Manager + $(( $(grep -c '^menuentry' "$CFG") - 1 )) machine(s)${DEFAULT:+ (default: $DEFAULT)}$([ "$DEFAULT_MGR" = 1 ] && echo " (default: Manager)")"

# ---- boot/grub/loader.cfg ---------------------------------------------------
# The few lines a GRUB OUTSIDE this folder needs (the host's /etc/grub.d snippet, or
# the ESP GRUB of a test disk / USB): find the volume by fs UUID — every GRUB reads
# NTFS · ext4 · exFAT · FAT, read-only, which is all booting needs — and source the
# machine list from here, so it is read at boot and never baked into the host config.
if [ -n "$VOL_UUID" ]; then
    write_loader "$VOL_UUID" "${VOL_DIR:-/OS Adapter}"
    echo "[install] loader.cfg: vol=$VOL_UUID dir=${VOL_DIR:-/OS Adapter}"
fi
# ---- boot/PIECES — each piece's content hash (the self-update's «what I have» · DESIGN-SELF-UPDATE.md §나눠 받기)
tools/write-pieces.sh "$DIR/boot"
echo "[install] $DIR ready ($(du -sh "$DIR" | cut -f1))"
