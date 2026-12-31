#!/bin/bash
#
# tools/make-machine-dir.sh — a MACHINE FOLDER from an experiment ini
# (docs/platform/DESIGN-INSTALL-LAYOUT.md): what the VMM reads and writes as its
# META (`META_MOUNT` = this folder) — SETUP/TOPOLOGY/BOOT .INI and their
# .DEFAULTS, CMOS.DEFAULTS.INI, README, SNAPSHOT/ (initial_state), ASSETS/,
# meta_seed files — plus disks/ (the guest disk images — the run's disk pool, handed over as `$OSA_POOL`;
# make-install-dir.sh moves them into an install folder's pool)
# and the master's NVRAM (CMOS.BIN · CMOSREAL.BIN from <master>.nvram/).
#
#   tools/make-machine-dir.sh --config INI [--keep] [--no-disks] DIR
#
#   (default)   DIR is made fresh: everything in it is replaced («reset at open»).
#   --keep      DIR as it stands: guest disks, CMOS, snapshots and captures stay; the
#               ini-derived files are rewritten only when the ini changed since the
#               folder was made (Setup UI edits survive a KEEP run of the same ini).
#   --no-disks  skip disks/ (only the settings are wanted).
#
# The appliance axes copy this folder into their image's install
# volume (tools/make-install-dir.sh · make-install-disk.sh — the machine folder goes in as is).
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$PROJECT_DIR"
CONFIG_INI="" DIR="" KEEP=0 NO_DISKS=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --config)   CONFIG_INI="$2"; shift 2 ;;
        --keep)     KEEP=1; shift ;;
        --no-disks) NO_DISKS=1; shift ;;
        -*)         echo "make-machine-dir: unknown option $1" >&2; exit 1 ;;
        *)          DIR="$1"; shift ;;
    esac
done
[ -n "$CONFIG_INI" ] && [ -f "$CONFIG_INI" ] && [ -n "$DIR" ] \
    || { echo "usage: $0 --config INI [--keep] [--no-disks] DIR" >&2; exit 1; }

STAMP="$DIR/.ini-stamp"
WANT=$(sha256sum "$CONFIG_INI" | cut -c1-16)
if [ "$KEEP" = 1 ] && [ -d "$DIR" ] && [ "$(cat "$STAMP" 2>/dev/null)" = "$WANT" ]; then
    echo "  [machine] $DIR kept (KEEP · ini unchanged)"
    [ "$NO_DISKS" = 1 ] || tools/run-guest-images.sh "$CONFIG_INI" "$DIR/disks" keep
    exit 0
fi
if [ "$KEEP" = 1 ] && [ -d "$DIR" ]; then
    echo "  [machine] $DIR: KEEP but the ini changed — ini-derived files rewritten (disks · CMOS · snapshots kept)"
    rm -f "$DIR"/*.INI "$DIR"/README.TXT "$DIR"/SNAPSHOT/SNAPINIT.BIN
    rm -rf "$DIR"/ASSETS
else
    # «reset at open» — but never a folder that is not ours (a typo'd path, /, $HOME).
    # Under the project's build/ everything is disposable, so a half-made machine
    # folder (an earlier run stopped before the stamp) is simply rebuilt.
    ABS_DIR="$(realpath -m -- "$DIR")"
    case "$ABS_DIR/" in "$PROJECT_DIR/build/"?*) IN_BUILD=1 ;; *) IN_BUILD=0 ;; esac
    if [ "$IN_BUILD" = 0 ] && [ -d "$DIR" ] && [ -n "$(ls -A "$DIR" 2>/dev/null)" ] && [ ! -f "$STAMP" ]; then
        echo "make-machine-dir: $DIR exists and is not a machine folder (no .ini-stamp) — refusing to wipe it" >&2
        exit 1
    fi
    # disks/ keeps the images this ini has: run-guest-images.sh makes them the master's again, writing only what differs (§disk-wear)
    if [ -d "$DIR/disks" ] && [ ! -L "$DIR" ] && [ ! -L "$DIR/disks" ] && [ "$NO_DISKS" = 0 ]; then
        rm -f -- "$STAMP"
        find "$DIR" -mindepth 1 -maxdepth 1 ! -name disks -exec rm -rf -- {} +
        keep=(); while IFS=$'\t' read -r n _; do keep+=(! -name "$n"); done < <(tools/config.py guest-images "$CONFIG_INI")
        find "$DIR/disks" -mindepth 1 -maxdepth 1 "${keep[@]}" -exec rm -rf -- {} +
    else
        rm -rf -- "$DIR"
    fi
fi
mkdir -p "$DIR"

TARGET_INST=""
if [ -n "$CONFIG_INI" ] && [ -f "$CONFIG_INI" ]; then
    mapfile -t IT < <("$PROJECT_DIR/tools/config.py" instance-target "$CONFIG_INI")
    TARGET_INST="${IT[1]:-}"
    if [ -z "$TARGET_INST" ]; then
        echo "ERROR: $CONFIG_INI: instance-target returned no target"
        exit 1
    fi
fi


CMOS_DEFAULTS_INI=$(mktemp)
BOOT_INI=$(mktemp)
TOPO_INI=$(mktemp)
README_TMP=$(mktemp)

# ── /CMOS.BIN is deliberately NOT staged ──────────────────────────────
# It used to be written here with a hand-copied duplicate of cmos_init()'s
# defaults ("byte layout must match src/guest/cmos/cmos.c" — a confession that
# the same table lived in two places).  Worse than duplication: its presence
# made cmos_load_from_disk() SUCCEED on a brand-new image, so g_cmos_restored —
# whose entire meaning is "a saved NVRAM was loaded, this is NOT a first boot"
# — was true from the very first boot of every image ever built.  Every
# ini-driven CMOS seeder stands down on that flag, so floppy types, HDD
# geometry and the Award boot order were silently never applied to anything.
# SeaBIOS hid it completely (it takes all of that from fw_cfg); the period-BIOS
# axis is where it surfaced, as a `priority = 0xE0` install scenario that could
# not boot its CD without hand-driving BIOS Setup.
#
# So the file is now created on demand by cmos_save_to_disk() the first time the
# guest's own firmware writes NVRAM — which is exactly what a battery-backed
# RTC does, and the same shape /SETUP.INI already had ("omitted — first-boot
# setup_cfg_init writes defaults").  cmos_load_from_disk() handles the absence.
#
# ── The period-BIOS axis DOES get an authored seed — but not from here ──
# `system_bios = real` hands the whole NVRAM to a foreign BIOS, and that BIOS
# does not trust an NVRAM it did not author: a virgin one always yields "CMOS
# checksum error - Defaults loaded" + F1 before it writes its own layout.  That
# is CORRECT — the same ROM on the pure 86Box axis with its nvr file deleted
# prints the identical screen (measured 2026-08-04) — but it costs a boot, so
# we hand it the blob that ROM itself authored on our devices.
#
# ★That seeding used to happen HERE, and keying it on the ini was the bug.  The
# seed was staged when the ini that BUILT the image said system_bios = real —
# but a real-BIOS ini and its SeaBIOS twin deliberately share one disk
# (installed-cirrus.ini / -realbios.ini differ by a single line), so the axis
# that boots an image is not the axis that built it.  Build the disk from the
# SeaBIOS ini, boot it with the real one, and the Award ROM was handed our
# SeaBIOS-axis CMOS.  Measured 2026-08-10 on exactly that pair: /CMOS.BIN held
# 0x40-0x7F all zero, 0x3C = 0x01 (cmos_init's own Award-order default) and a
# stored checksum of 0x0100 against a computed 0x04A3 — "CMOS checksum error"
# + F1 on every boot.
#
# So the decision moved to where the axis is actually known: cmos_init() reads
# setup_cfg's system_bios at run time and installs the blob embedded next to
# the ROM ($(SYSBIOS_NVRAM_INC)).  Persistence is per-axis too
# (META_PATH_CMOS_REAL), so neither axis can overwrite the other's NVRAM.
# Nothing about the NVRAM is staged into the image any more.

# /BOOT.INI — runtime-owned boot preference.  Seed it from the
# experiment ini's instance section when --config was given; otherwise
# HDD (0x80) first, floppy (0x00) fallback.
#
# Runtime (fs/boot_cfg.c) re-reads /BOOT.INI from inside the guest
# instance — the values here are just the seed.
BOOT_PRIORITY=""
BOOT_TIMEOUT=""
if [ -n "$TARGET_INST" ]; then
    BOOT_PRIORITY="$(tools/config.py get "$CONFIG_INI" "$TARGET_INST.priority" 2>/dev/null || true)"
    BOOT_TIMEOUT="$(tools/config.py  get "$CONFIG_INI" "$TARGET_INST.timeout"  2>/dev/null || true)"
fi
[ -n "$BOOT_PRIORITY" ] || BOOT_PRIORITY="0x80, 0x00"
[ -n "$BOOT_TIMEOUT" ] || BOOT_TIMEOUT="0"

# /CMOS.DEFAULTS.INI — install-time absolute target datetime for the
# guest RTC.  Read by Load Setup Defaults to recompute a fresh offset
# against the live host wall (the install-time offset would be stale by
# then).  Default 1995-01-01 00:00:00 — fits the 90s-PC LARP target.
# Override via `[experiment] rtc_seed = YYYY-MM-DDTHH:MM:SS`.
CMOS_YEAR="" ; CMOS_MONTH="" ; CMOS_DAY=""
CMOS_HOUR="" ; CMOS_MINUTE="" ; CMOS_SECOND=""
if [ -n "$CONFIG_INI" ] && [ -f "$CONFIG_INI" ]; then
    rtc="$(tools/config.py get "$CONFIG_INI" experiment.rtc_seed 2>/dev/null || true)"
    if [[ "$rtc" =~ ^([0-9]{4})-([0-9]{1,2})-([0-9]{1,2})T([0-9]{1,2}):([0-9]{1,2}):([0-9]{1,2})$ ]]; then
        CMOS_YEAR="${BASH_REMATCH[1]}"
        CMOS_MONTH="${BASH_REMATCH[2]}"
        CMOS_DAY="${BASH_REMATCH[3]}"
        CMOS_HOUR="${BASH_REMATCH[4]}"
        CMOS_MINUTE="${BASH_REMATCH[5]}"
        CMOS_SECOND="${BASH_REMATCH[6]}"
    elif [ -n "$rtc" ]; then
        echo "ERROR: $CONFIG_INI [experiment] rtc_seed must be ISO 8601"
        echo "       (YYYY-MM-DDTHH:MM:SS).  Got: '$rtc'"
        exit 1
    fi
fi
[ -n "$CMOS_YEAR"   ] || CMOS_YEAR="1995"
[ -n "$CMOS_MONTH"  ] || CMOS_MONTH="1"
[ -n "$CMOS_DAY"    ] || CMOS_DAY="1"
[ -n "$CMOS_HOUR"   ] || CMOS_HOUR="0"
[ -n "$CMOS_MINUTE" ] || CMOS_MINUTE="0"
[ -n "$CMOS_SECOND" ] || CMOS_SECOND="0"

cat > "$CMOS_DEFAULTS_INI" <<CMOS_DEFAULTS_EOF
; /CMOS.DEFAULTS.INI - install-time guest RTC target (absolute, NOT offset).
;
; Load Setup Defaults reads this and recomputes the live offset against the
; current host wall.  Storing absolute time (not offset) is essential because
; "Load Defaults" runs LATER when host wall has advanced from install time.

[cmos]
year   = $CMOS_YEAR
month  = $CMOS_MONTH
day    = $CMOS_DAY
hour   = $CMOS_HOUR
minute = $CMOS_MINUTE
second = $CMOS_SECOND
CMOS_DEFAULTS_EOF

cat > "$BOOT_INI" <<BOOT_INI_EOF
; /BOOT.INI — boot preferences for this OS Adapter instance.
;
; Seeded at image build time from the experiment ini's [boot] section
; (or from mode-specific defaults when the script is invoked without
; --config).  Owned by the guest instance afterwards — the hypervisor
; does not re-seed on subsequent runs.

[boot]
priority = $BOOT_PRIORITY
timeout  = $BOOT_TIMEOUT
BOOT_INI_EOF

# /TOPOLOGY.INI — guest hardware slot manifest.  Seeded from the
# experiment ini's device sections (config.py topology-ini); empty when
# the experiment adds nothing on top of topology_set_defaults() and in
# that case we skip the mcopy so the runtime's defaults apply.
TOPO_BODY=""
if [ -n "$CONFIG_INI" ] && [ -f "$CONFIG_INI" ]; then
    TOPO_BODY="$(tools/config.py topology-ini "$CONFIG_INI" 2>/dev/null || true)"
fi
if [ -n "$TOPO_BODY" ]; then
    cat > "$TOPO_INI" <<TOPO_INI_EOF
; /TOPOLOGY.INI — guest disk topology.
;
; Seeded at image build time from this experiment's device sections.
; src/config/topology.c supplies defaults for any slot not named here
; (FDD A=1.44M/B=none, CD at secondary master, no hard disk), so sections
; below only declare additions and overrides.  A guest
; disk is an image file ("image =", relative to the disk pool, OSA_POOL) or a
; passthrough disk — docs/platform/DESIGN-GUEST-DISK.md.

$TOPO_BODY
TOPO_INI_EOF
fi

# /SETUP.INI — v2 only.  Body comes from the target instance's SETUP
# keys (design doc Appendix A).  Keys absent from the instance section
# fall through to setup_cfg_set_defaults() at runtime, so emitting only
# user-overridden keys is fine and matches what setup_cfg_save() writes
# at Save & Exit.
SETUP_INI_TMP=""
SETUP_BODY=""
if [ -n "$CONFIG_INI" ] && [ -f "$CONFIG_INI" ]; then
    SETUP_BODY="$(tools/config.py setup-ini "$CONFIG_INI" 2>/dev/null || true)"
fi
if [ -n "$SETUP_BODY" ]; then
    SETUP_INI_TMP=$(mktemp)
    cat > "$SETUP_INI_TMP" <<SETUP_INI_EOF
; /SETUP.INI — written by OS Adapter Setup
;
; Seeded at image build time from this experiment's instance sub-section
; SETUP keys (design doc Appendix A).  Setup utility re-writes on Save &
; Exit; runtime never re-reads from experiment ini.

$SETUP_BODY
SETUP_INI_EOF
fi

cat > "$README_TMP" <<'README_EOF'
OS Adapter Machine Folder
=========================

This folder is one OS Adapter machine, managed by OS Adapter. Contents:

  CMOS.BIN              saved CMOS state (created on first NVRAM write)
  CMOSREAL.BIN          the same, for the period-BIOS axis (machine = p65up5).
                        A separate file: that BIOS owns the whole NVRAM layout,
                        so the two axes' images are not interchangeable
  CMOS.DEFAULTS.INI     install-time absolute target datetime
  BOOT.INI              boot order and settings
  BOOT.DEFAULTS.INI     install-time copy (Load Setup Defaults target)
  TOPOLOGY.INI          guest disk topology
  TOPOLOGY.DEFAULTS.INI install-time topology copy
  SETUP.INI             machine settings (SETUP.DEFAULTS.INI: install-time copy)
  SNAPSHOT/             VM snapshot files (one per slot)
  SCREENSHOT/           screenshots (created on demand)
  disks/                the guest's disk images (C.IMG ...)

Snapshots and screenshots can be put elsewhere with SETUP.INI
[storage] snapshot_dir / capture_dir.

You MAY copy files out for backup or sharing.
Do NOT modify or delete files unless you know what you are doing --
corruption may render the OS Adapter installation unbootable.
README_EOF

cp "$CMOS_DEFAULTS_INI" "$DIR/CMOS.DEFAULTS.INI"
cp "$BOOT_INI" "$DIR/BOOT.INI"
# /BOOT.DEFAULTS.INI — frozen install-time copy.  Load Setup Defaults
# (Setup → Save & Exit) reverts pending edits to this snapshot.  Same
# content as /BOOT.INI at install; runtime never modifies it.
cp "$BOOT_INI" "$DIR/BOOT.DEFAULTS.INI"
if [ -n "$TOPO_BODY" ]; then
    cp "$TOPO_INI" "$DIR/TOPOLOGY.INI"
    cp "$TOPO_INI" "$DIR/TOPOLOGY.DEFAULTS.INI"
fi
if [ -n "$SETUP_INI_TMP" ]; then
    cp "$SETUP_INI_TMP" "$DIR/SETUP.INI"
    cp "$SETUP_INI_TMP" "$DIR/SETUP.DEFAULTS.INI"
fi
cp "$README_TMP" "$DIR/README.TXT"

mkdir -p "$DIR/SNAPSHOT"

# initial_state — experiment-defined boot snapshot.  Resolves relative
# to the ini file's directory and gets baked into the metapartition as
# /SNAPSHOT/SNAPINIT.BIN; L1 prefers it over slot 0 auto-load.  Empty
# value (or no --config) = no bake.  Missing file = fatal so a typo'd
# path doesn't silently produce an image that does nothing.
SNAPINIT_INSTALLED=""
if [ -n "$CONFIG_INI" ] && [ -n "$TARGET_INST" ]; then
    INITIAL_STATE="$(tools/config.py get "$CONFIG_INI" "$TARGET_INST.initial_state" 2>/dev/null || true)"
    if [ -n "$INITIAL_STATE" ]; then
        CONFIG_DIR="$(cd "$(dirname "$CONFIG_INI")" && pwd)"
        case "$INITIAL_STATE" in
            /*) INITIAL_PATH="$INITIAL_STATE" ;;
            *)  INITIAL_PATH="$CONFIG_DIR/$INITIAL_STATE" ;;
        esac
        if [ ! -f "$INITIAL_PATH" ]; then
            echo "ERROR: initial_state '$INITIAL_STATE' resolved to '$INITIAL_PATH' — file not found."
            echo "       Path is relative to the ini file's directory ($CONFIG_DIR)."
            exit 1
        fi
        cp "$INITIAL_PATH" "$DIR/SNAPSHOT/SNAPINIT.BIN"
        SNAPINIT_INSTALLED="$INITIAL_PATH"
    fi
fi

# meta_seed — copy host files into META so a slot's `cd meta:/<NAME>` resolves
# headless (fs_volume reads the booted instance's META directly; no kernel mount
# of a library disk, which prun deliberately avoids).  Space-separated,
# project-root-relative paths; each lands at META /<UPPERCASE-BASENAME> (FAT 8.3).
if [ -n "$CONFIG_INI" ] && [ -n "$TARGET_INST" ]; then
    META_SEED="$(tools/config.py get "$CONFIG_INI" "$TARGET_INST.meta_seed" 2>/dev/null || true)"
    for f in $META_SEED; do
        case "$f" in /*) SP="$f" ;; *) SP="$PROJECT_DIR/$f" ;; esac
        if [ ! -f "$SP" ]; then
            echo "ERROR: meta_seed '$f' resolved to '$SP' — file not found."
            exit 1
        fi
        DEST="$(basename "$f" | tr a-z A-Z)"
        cp "$SP" "$DIR/$DEST"
        echo "  [META-SEED] $f -> /$DEST"
    done
fi

# Vintage POST screen 자산.  resources/ (project-internal source) →
# /ASSETS/*.BMP (FatFs 8.3 대문자).  파일이 없으면 그 슬롯은 silent
# skip 되도록 부팅 화면 설계 (docs/platform/DESIGN-PRE-VM-SETUP.md §불변), 그래서
# 누락도 fatal 아님 — 단지 미설치 시 부팅 시각이 비어 보일 뿐.  설치 폴더 없이 홀로 도는
# 머신 폴더의 것이다 (meta_asset_root = 제 폴더) — 설치 폴더의 머신은 boot/ASSETS 를 읽는다.
mkdir -p "$DIR/ASSETS"
ASSETS_INSTALLED=""
if [ -f "$PROJECT_DIR/resources/logo.bmp" ]; then
    cp "$PROJECT_DIR/resources/logo.bmp" "$DIR/ASSETS/LOGO.BMP"
    ASSETS_INSTALLED="$ASSETS_INSTALLED LOGO.BMP"
fi

rm -f "$CMOS_DEFAULTS_INI" "$BOOT_INI" "$TOPO_INI" "$README_TMP"
[ -n "$SETUP_INI_TMP" ] && rm -f "$SETUP_INI_TMP"

# The master's NVRAM (period-BIOS settings) — <master>.nvram/ beside a C: master.
for src in $(tools/config.py guest-images "$CONFIG_INI" | awk -F'\t' '$2 != "-" {print $2}'); do
    nv="${src%.*}.nvram"
    [ -d "$nv" ] || continue
    for f in "$nv"/*; do
        [ -f "$f" ] || continue
        if [ "$KEEP" = 1 ] && [ -f "$DIR/$(basename "$f")" ]; then continue; fi   # the run's own NVRAM wins on KEEP
        cp "$f" "$DIR/$(basename "$f")"
        echo "  [NVRAM] $f -> $(basename "$f")"
    done
done

[ "$NO_DISKS" = 1 ] || tools/run-guest-images.sh "$CONFIG_INI" "$DIR/disks" $([ "$KEEP" = 1 ] && echo keep)
printf '%s\n' "$WANT" > "$STAMP"
echo "  [machine] $DIR ready"
