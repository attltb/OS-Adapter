#!/usr/bin/env bash
# tools/brun.sh — Bochs launcher for OS Adapter device emulation comparison.
#
# Mirrors tools/qrun.sh: reads the same experiments/*.ini, translates via
# tools/config.py, and launches Bochs (built from tools/bochs/) on
# [boot].image.  Use this when triaging device emulation bugs where Bochs
# is the reference our code was ported from — matching runtime state is
# tighter than a native-BIOS comparison here.
#
# Usage:
#   tools/brun.sh                                  # default session, default.ini
#   tools/brun.sh --config experiments/udvd2.ini   # specific experiment
#   tools/brun.sh --debugger                       # Bochs internal debugger ON
#   tools/brun.sh --name foo                       # named session (parallel runs)
#   tools/brun.sh --no-bg                          # foreground (inherit terminal)
#   tools/brun.sh --log-class pic [--log-class pit82c54 ...]
#       # Enable BX_INFO emission only for the given Bochs modules
#       # (default: all info-level output is suppressed, mirroring our
#       # src/tools/debug/debug_printf.c policy).  Module names are the
#       # lowercased argument to put() in tools/bochs/iodev/<dev>.cc — e.g.
#       # pic, pit82c54, harddrv, cmos, sb16, kbd, dma, pci, vga, ne2k.
#
# Bochs build is auto-triggered (via tools/build-bochs.sh) whenever source
# mtime is newer than the binary, so modifying tools/bochs/ before a
# run is picked up automatically.

set -euo pipefail

PROJECT_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$PROJECT_ROOT"

NAME=default
CONFIG="experiments/ini/freedos/default.ini"
DEBUGGER=0
BACKGROUND=1
HEADLESS=0
LOG_CLASSES=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --config)    CONFIG="$2"; shift 2 ;;
        --name)      NAME="$2"; shift 2 ;;
        --debugger)  DEBUGGER=1; shift ;;
        --no-bg)     BACKGROUND=0; shift ;;
        --headless)  HEADLESS=1; shift ;;
        --log-class) LOG_CLASSES+=("${2,,}"); shift 2 ;;
        -h|--help)   sed -n '2,27p' "$0"; exit 0 ;;
        *) echo "brun: unknown arg: $1" >&2; exit 2 ;;
    esac
done

# Display backend: nogui = blank-stub GUI (no X/Xvfb, no SDL "resolution out of
# display bounds" panic) so Claude can run Bochs as the headless 3-way axis;
# sdl2 = on-screen window for the user's interactive `make new-bochs`.  Both are
# compiled in (build-bochs.sh --with-sdl2 --with-nogui); this picks at runtime.
if [[ "$HEADLESS" == 1 ]]; then DISPLAY_LIB=nogui; else DISPLAY_LIB=sdl2; fi

# Bochs per-module info overrides: 'info: pic=report, pit82c54=report'
if [[ ${#LOG_CLASSES[@]} -gt 0 ]]; then
    LOG_OVERRIDE_LINE="info: $(IFS=, ; printf '%s' "${LOG_CLASSES[*]/%/=report}")"
else
    LOG_OVERRIDE_LINE=""
fi

cfg_get() { tools/config.py --axis bochs get "$CONFIG" "$1"; }

mapfile -t IT < <(tools/config.py instance-target "$CONFIG")
V2_EFI_DISK="${IT[0]}"
V2_TARGET_INST="${IT[1]}"
CFG_HOST_RAM_MB="$(cfg_get host.ram_mb)"
CFG_GUEST_RAM_MB="$(cfg_get "$V2_TARGET_INST.ram_mb")"
CFG_GUEST_CPU="$(cfg_get "$V2_TARGET_INST.cpu")"

# ini bool -> 0/1, mirroring 86run.sh's ini_bool.  $2 = our product default,
# used when the key is absent — the fallback must be what OUR app builds
# (src/config/setup_cfg.c), never what the bochsrc template happens to say.
ini_bool() {
    local raw
    raw="$(cfg_get "$V2_TARGET_INST.$1" 2>/dev/null || true)"
    raw="$(printf '%s' "$raw" | tr -d '[:space:]' | tr 'A-Z' 'a-z')"
    case "$raw" in
        "")            printf '%s' "$2" ;;
        true|1|yes|on) printf '1' ;;
        *)             printf '0' ;;
    esac
}
BOCHS_COM1="$(ini_bool serial_enabled 1)"
BOCHS_COM2="$BOCHS_COM1"
BOCHS_LPT1="$(ini_bool parallel_enabled 1)"

# NIC backend — same opt-in as tools/86run.sh's `nic_net`, and DEFAULT none for
# the same reason: a live NAT on one axis only would put traffic on ONE side of
# a diff that the L0/L1 register-surface scenarios (S11/S43) take as identical.
# Only the sustained-traffic round (S61 ne2klive) turns it on.
#
# ★Bochs's builtin SLiRP defaults are BYTE-IDENTICAL to ours (eth_slirp.cc:279
# 10.0.2.0/24, vhost 10.0.2.2, dhcp 10.0.2.15, dns 10.0.2.3 — the same values
# src/host/net_slirp.c pins), so no address override is needed here.  86Box is
# the one that needs `net_01_addr` pinned; it derives the range from the card
# index instead.  Do not "helpfully" add a config script — the defaults ARE the
# agreement, and a script file would be one more thing that can drift.
BOCHS_NIC_NET="$(cfg_get "$V2_TARGET_INST.nic_net" 2>/dev/null || true)"
BOCHS_NIC_NET="$(printf '%s' "$BOCHS_NIC_NET" | tr -d '[:space:]' | tr 'A-Z' 'a-z')"
[[ -z "$BOCHS_NIC_NET" ]] && BOCHS_NIC_NET=none
[[ -n "${OSA_BOCHS_NET:-}" ]] && \
    BOCHS_NIC_NET="$(printf '%s' "$OSA_BOCHS_NET" | tr -d '[:space:]' | tr 'A-Z' 'a-z')"
case "$BOCHS_NIC_NET" in
    none)  BOCHS_ETHMOD=null ;;
    slirp) BOCHS_ETHMOD=slirp ;;
    *) echo "brun: nic_net='$BOCHS_NIC_NET' is not none|slirp — refusing" >&2; exit 2 ;;
esac
echo "brun: ne2k ethmod <- $BOCHS_ETHMOD [ini nic_net]" >&2
# The guest's C: — the ini's `primary_master = hdd x` (docs/platform/
# DESIGN-GUEST-DISK.md): already a flat disk, MBR first, so Bochs (SeaBIOS) boots it as
# is.  A blank C: (`size_mb`) is an install scenario — the Bochs baseline exists to run
# an already-installed guest for §7.6 fidelity comparison, so it bails.
C_SEC="$(cfg_get "$V2_TARGET_INST.primary_master_target" 2>/dev/null || true)"
[[ "$C_SEC" == IMG.* ]] || { echo "brun: $CONFIG: primary_master is not \`hdd <a [disk.*] of the ini>\` — no C: image" >&2; exit 1; }
CFG_BOOT_IMAGE="$(cfg_get "$C_SEC.image" 2>/dev/null || true)"
if [[ -z "$CFG_HOST_RAM_MB" || -z "$CFG_GUEST_RAM_MB" ]]; then
    echo "brun: $CONFIG missing host.ram_mb / guest.ram_mb" >&2
    exit 1
fi
if [[ -z "$CFG_BOOT_IMAGE" ]]; then
    echo "brun: $CONFIG is an install scenario ([$C_SEC] is a blank disk)." >&2
    echo "      Bochs baseline exists to run an already-installed guest for" >&2
    echo "      §7.6 fidelity comparison — it cannot drive an installer." >&2
    exit 1
fi
if [[ ! -f "$CFG_BOOT_IMAGE" ]]; then
    echo "brun: C: image not found: $CFG_BOOT_IMAGE" >&2
    exit 1
fi
# §master-delta: an .osad master is expanded (cached) into a plain image first.  The
# cache is shared — ata0-master below is mode=volatile, so Bochs never writes it.
CFG_BOOT_IMAGE="$(tools/osad.py path "$CFG_BOOT_IMAGE")"

# Bochs resolves relative paths oddly when launched via nohup (and also
# relative to bochsrc directory in some builds), so force an absolute path.
CFG_BOOT_IMAGE="$(realpath "$CFG_BOOT_IMAGE")"

# Bochs has no KVM passthrough — map guest.cpu='host' to a 90s-era pre-defined
# model matching the project's target hardware generation.  Other values pass
# through verbatim; must match Bochs cpudb.h names (pentium, pentium_mmx,
# p2_klamath, p3_katmai, p4_willamette, core2_penryn_t9600, ...).
case "$CFG_GUEST_CPU" in
    host|"") BOCHS_CPU="pentium" ;;
    *)       BOCHS_CPU="$CFG_GUEST_CPU" ;;
esac

# ── Build Bochs (auto-rebuild on source change) ────────────────────────
BUILD_ARGS=()
[[ "$DEBUGGER" == 1 ]] && BUILD_ARGS+=(--debugger)
tools/build-bochs.sh "${BUILD_ARGS[@]}"
BOCHS_BIN="$PROJECT_ROOT/build/bochs/bochs"

# ── Session directory (parallels qrun.sh's build/qsession/<name>/) ─────
SESSION_DIR="$PROJECT_ROOT/build/bsession/$NAME"
mkdir -p "$SESSION_DIR"
BOCHSRC="$SESSION_DIR/bochsrc"
LOG="$SESSION_DIR/bochs.log"
STDOUT="$SESSION_DIR/bochs.stdout"
PID_FILE="$SESSION_DIR/bochs.pid"
META_FILE="$SESSION_DIR/session.json"

# Kill any prior session with this name.
if [[ -f "$PID_FILE" ]]; then
    OLD_PID="$(cat "$PID_FILE" 2>/dev/null || true)"
    if [[ -n "$OLD_PID" ]] && kill -0 "$OLD_PID" 2>/dev/null; then
        echo "brun: terminating prior session '$NAME' (pid $OLD_PID)" >&2
        kill "$OLD_PID" 2>/dev/null || true
        for _ in 1 2 3 4 5; do
            kill -0 "$OLD_PID" 2>/dev/null || break
            sleep 0.2
        done
        kill -KILL "$OLD_PID" 2>/dev/null || true
    fi
fi
rm -f "$PID_FILE" "$LOG" "$STDOUT"

# Clear stale Bochs image-lock files (<image>.lock is left behind on kill -9).
# Covers the boot image + any [device.*] sources with a path.
rm -f "${CFG_BOOT_IMAGE}.lock"
while IFS= read -r dev_src; do
    [[ -n "$dev_src" ]] && rm -f "${dev_src}.lock"
done < <(tools/config.py bochs-devices "$CONFIG" | sed -n 's/.* path=\([^,]*\).*/\1/p; s/.* image=\([^,]*\).*/\1/p')

# ── HDD geometry for [boot].image (flat mode) ──────────────────────────
IMG_BYTES=$(stat -c '%s' "$CFG_BOOT_IMAGE")
IMG_SECTORS=$((IMG_BYTES / 512))
HDD_HEADS=16
HDD_SPT=63
HDD_CYLS=$((IMG_SECTORS / HDD_HEADS / HDD_SPT))
if [[ "$HDD_CYLS" -lt 1 ]]; then
    echo "brun: boot image too small ($IMG_BYTES bytes) for CHS geometry" >&2
    exit 1
fi

# ── Per-experiment [device.*] bochsrc lines ────────────────────────────
DEVICE_LINES="$(tools/config.py bochs-devices "$CONFIG")"

# ── Write bochsrc ──────────────────────────────────────────────────────
BIOS_ROM="$PROJECT_ROOT/tools/bochs/bios/BIOS-bochs-latest"
# Cirrus VGABIOS: OS Adapter exposes a Cirrus GD5446, so the 3-way baseline
# must too — paired with `vga: extension=cirrus` below and build-bochs.sh's
# --enable-clgd54xx.  Was VGABIOS-lgpl-latest.bin (std VGA) before the pivot.
VGA_ROM="$PROJECT_ROOT/tools/bochs/bios/VGABIOS-lgpl-latest-cirrus.bin"

cat > "$BOCHSRC" <<EOF
# Auto-generated from $CONFIG by tools/brun.sh — do not edit directly.
romimage: file=$BIOS_ROM
vgaromimage: file=$VGA_ROM
# PCI Cirrus GD5446 (CLGD54xx extension), mirroring our guest video card.
# pci: enabled=1 (below) makes it the PCI variant (4MB, 1013:00b8) rather
# than the ISA CLGD5430.  Requires build-bochs.sh --enable-clgd54xx.
vga: extension=cirrus
cpu: model=$BOCHS_CPU, count=1, ips=50000000
memory: guest=$CFG_GUEST_RAM_MB, host=$CFG_HOST_RAM_MB
# ips=50M: the emulated CPU throughput.  The old 15M throttled the guest
# to ~22% of this host's measured Bochs ceiling (~68 MIPS unthrottled,
# sync=none, 12s → ~818M cycles), starving the sim thread of CPU headroom
# so SB16 wave-gen + VGA render (both run on the sim thread — only the
# resampler/mixer moved to worker threads in 3.0) couldn't keep up under
# load = in-game stutter.  50M is period-correct (Pentium-class) AND
# sustained under sync=both (measured: 12s → ~606M ≈ 50M×12, i.e. Bochs
# keeps up with margin below the 68M ceiling).  Does NOT change game speed:
# sync=both keeps the PIT at wall-clock (below), so PIT-paced games run at
# the same real rate — ips only adds CPU headroom between timer ticks.
# (CPU-busy-wait-paced games could run faster, but those already break on
# any fast CPU incl. our native app; period titles are PIT-paced.)
# sync=both: Bochs throttles its internal IPS-scheduled timers to
# wall-clock (realtime) AND adds proportional slowdown for tighter
# bound.  Without this, compute-heavy DOS game in-game scenes see PIT
# IRQ0 fire faster than the programmed wall-clock rate (Bochs IPS-
# aligned scheduling speeds up under load), leading to "Bochs in-game
# music too fast" symptom observed across Prince of Persia / Tyrian /
# Cosmo / Keen 1 etc.  sync=realtime alone leaves slight over-run;
# sync=both is the tightest sync mode.
clock: sync=both, time0=local
display_library: $DISPLAY_LIB
ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14
ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15
ata0-master: type=disk, path=$CFG_BOOT_IMAGE, mode=volatile, cylinders=$HDD_CYLS, heads=$HDD_HEADS, spt=$HDD_SPT
# Match OS Adapter's classic Award/AMI-style CMOS boot order (floppy→CD→HDD).
# Without this, Bochs defaults to HDD-only and skips floppy INT 13h probe,
# while our side still tries the full sequence — 3-way BDA[0x441] diverges.
boot: floppy, cdrom, disk
log: $LOG
# BX_DEBUG and BX_INFO output are *not* globally enabled by default.
# 'debug: action=report' floods the log (~35 MB/s of per-tick pit.cc /
# timer.cc / clock_all chatter).  BX_INFO is quieter but under
# IRQ-heavy workloads (Second Reality, Tyrian in-game) still floods —
# PIC EOI alone is ~19K lines/session, and the per-line fwrite is enough
# to make Bochs stutter on heavy demos.
#
# Our side mirrors this policy: src/tools/debug/debug_printf.c defaults
# all DBG_CLS_* classes OFF, opt-in per session via
# 'qctl --name <sess> chk-cmd log-class <X> on'.  Bochs matches symmetrically:
# global default below is 'info: action=ignore', and per-module overrides
# (parsed by tools/bochs/config.cc:parse_log_options as 'info: <module>=report')
# are emitted from --log-class flags so we can enable exactly the same
# classes on both sides for a fair wire-format diff (S39 / pit_cadence).
# Module names are the lowercased put() arg in tools/bochs/iodev/<dev>.cc —
# pic, pit82c54, harddrv, cmos, sb16, kbd, dma, pci, vga, ne2k, etc.
# BX_INFO call sites stay intact: see tools/bochs/iodev/pic.cc:360,562, pit82c54.cc.
info: action=ignore
${LOG_OVERRIDE_LINE}
mouse: enabled=0
port_e9_hack: enabled=1
# COM / LPT: the ini names the chassis, both axes translate.
# The chassis comes from serial_enabled / parallel_enabled
# (docs/device/DESIGN-SERIAL-LPT.md §4.1).  An absent key means ON, matching
# our product default (setup_cfg.c and tools/86run.sh agree).  An ini that says
# 'off' gets a portless machine on every axis.
com1:     enabled=${BOCHS_COM1}, mode=null
com2:     enabled=${BOCHS_COM2}, mode=null
parport1: enabled=${BOCHS_LPT1}
# OS Adapter always exposes SB16 (ISA, base 0x220/IRQ5/DMA1+5) and NE2000
# (RTL8029AS PCI) to the guest — see experiments/README.md §"고정 세트".
# Bochs baseline mirrors the same device set so 3-way comparison is honest.
# ne2k is an ISA+PCI-combined device in Bochs (iodev/network/ne2k.cc); a PCI
# slot must be explicitly assigned — it is not auto-assigned.
# ethmod comes from the ini nic_net key (see above).  The default "null" keeps
# the NIC register-visible but silent on the wire, which is what every
# register-surface scenario wants; "slirp" is the opt-in for sustained traffic.
# NOTE: no backticks in this heredoc -- it is UNQUOTED, so a backtick pair runs
# as a command substitution.  That is exactly what happened on the first try
# here: three "command not found" lines, and the bochsrc still got written.
pci:  enabled=1, chipset=i440fx, slot1=ne2k
ne2k: mac=52:54:00:12:34:56, ethmod=${BOCHS_ETHMOD}
# Sound subsystem: explicit sdl driver so guest SB16 wave output actually
# reaches the host audio device.  wavemode=1 keeps DSP.outputinit=1 so the
# DMA-completion → IRQ5 chain stays live (wavemode=0 sets outputinit=0 and
# Tyrian SETUP reports "Sound Effects disabled" even though SB16 ports
# respond).  Side effect: Bochs grabs the host audio device for the life
# of the process, which can degrade other host audio (e.g. YouTube) —
# accepted tradeoff per user, see project_bochs_audio_host_interference.
sound: waveoutdrv=sdl, waveindrv=sdl, midioutdrv=sdl
sb16: enabled=1, midimode=0, wavemode=1, dmatimer=600000, loglevel=0
$DEVICE_LINES
EOF

# ── Session metadata ───────────────────────────────────────────────────
cat > "$META_FILE" <<EOF
{
  "name":        "$NAME",
  "config":      "$CONFIG",
  "debugger":    $DEBUGGER,
  "session_dir": "$SESSION_DIR",
  "bochsrc":     "$BOCHSRC",
  "log":         "$LOG",
  "stdout":      "$STDOUT",
  "pid_file":    "$PID_FILE"
}
EOF

# ── Launch ─────────────────────────────────────────────────────────────
# With --debugger (magic-break build), Bochs halts at t=0 waiting for 'c'.
# Foreground mode hands the debugger prompt to the user's terminal.
# Background mode without --debugger is silent/noninteractive.
if [[ "$BACKGROUND" == 1 ]]; then
    if [[ "$DEBUGGER" == 1 ]]; then
        echo "brun: --debugger requires --no-bg (interactive prompt)" >&2
        exit 2
    fi
    # setsid → new session/process-group so the run survives the launching
    # shell exiting (matters when Claude starts it from a one-shot tool call:
    # a plain `&`/nohup child is killed with the caller's process group; a
    # setsid leader is not).  Mirrors tools/osa-runlib.sh's lifecycle.
    setsid "$BOCHS_BIN" -q -f "$BOCHSRC" </dev/null > "$STDOUT" 2>&1 &
    PID=$!
    echo "$PID" > "$PID_FILE"
    disown 2>/dev/null || true

    # Wait briefly to catch immediate-exit crashes.
    for _ in 1 2 3 4 5; do
        sleep 0.2
        if ! kill -0 "$PID" 2>/dev/null; then
            echo "brun: Bochs died during startup. stdout:" >&2
            tail -20 "$STDOUT" >&2
            echo "--- bochs.log ---" >&2
            tail -20 "$LOG" >&2 2>/dev/null || true
            exit 1
        fi
    done

    echo "bochs session '$NAME' started (pid $PID)"
    echo "  config:  $CONFIG"
    echo "  bochsrc: $BOCHSRC"
    echo "  log:     $LOG"
    echo "  stdout:  $STDOUT"
else
    exec "$BOCHS_BIN" -q -f "$BOCHSRC"
fi
