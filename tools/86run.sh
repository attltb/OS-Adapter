#!/usr/bin/env bash
# tools/86run.sh — 86Box launcher for the OS Adapter 4-way oracle comparison.
#
# 86Box is cycle-accurate hardware emulation = the closest-to-real-hardware
# reference we can run.  Mirrors tools/brun.sh (Bochs) / qrun.sh (QEMU) /
# prun.sh (our KVM VMM): reads the same experiments/*.ini, wraps the guest
# disk + injects the fixed always-emulated device set, and launches the
# source-built 86Box under tools/86box/ (build: GDBSTUB=OFF so it boots
# directly, no gdb attach).  Canon: DEBUG-INFRA.md §9, docs/oracle/ORACLE-86BOX.md.
#
# FIXED SET mirrored here (4th oracle axis — see experiments/README.md):
#   i440FX/PIIX3 (machine p65up5_cpknd) + Cirrus GD5446 4MB PCI + SB16.
#   Changing the fixed set now means updating FOUR places in lockstep:
#   src/guest/machine.c (guest_machine_init) + tools/build-bochs.sh +
#   tools/brun.sh + HERE.
#   ★What is FIXED is the chassis, not every device: the ini drives the device slots (video ·
#   nic1 · sound1-4 · base401), overscan, the CD/FDD slots,
#   boot priority, RAM
#   and cpu_model, and an ABSENT key falls back to OUR product default
#   (src/config/setup_cfg.c), not to what tools/86box/template-vm/ happens to
#   ship.  A template value answering for an ini key is how the two axes end up
#   running different hardware while the ini says they do not.
#
# Usage:
#   tools/86run.sh --config experiments/foo.ini              # interactive GUI (you drive)
#   tools/86run.sh --config experiments/foo.ini --headless   # headless + monitor console
#   tools/86run.sh --name foo ...                            # named session (parallel)
# Install scenarios (a blank `[disk.c] size_mb`) are supported: the oracle gets the
# same blank disk our side does (build/86box-blank-<size>[-style].img, RECREATED on
# every launch — the same KEEP contract as `make new`/`new-drm`/`new-qemu`) and the
# guest's own FDISK/FORMAT builds the layout.  That is what lets this axis answer
# questions about SETUP itself, not just about installed guests.
#   KEEP=1 tools/86run.sh --config ...   # start as-is; use this on every launch
#                                        # after the first when driving anything
#                                        # that spans reboots (a Win9x install, a
#                                        # driver install on an installed master).
#                                        # Applies to BOTH disk kinds: a blank
#                                        # C: and a master's C:.  86Box has no savestate, so
#                                        # without it the next launch re-imports
#                                        # and your work is gone.
#                                        # (86Box has no savestate).
# Headless session control (parallels prun):
#   tools/86run.sh shot [out.png] [--name N]     # monitor `screenshot`
#   tools/86run.sh vramdump <file> [--name N]    # monitor `vramdump <file>` (raw SVGA VRAM)
#   tools/86run.sh geomdump <file> [--name N]    # monitor `geomdump <file>` (derived scan-out geometry)
#   tools/86run.sh key <keysym...> [--name N]    # xdotool keystroke inject (prun `key` mirror)
#   tools/86run.sh stop [--name N]               # terminate the headless session
#
# Keyboard-driven drag repro (86Box has NO savestate → cold boot only; mouse
# positioning is non-deterministic under pointer ballistics, so we move windows
# by KEYBOARD, which exercises the same driver screen-to-screen blit path):
#   86run.sh key w i n Return          # launch Windows from the C:\ DOS prompt
#   86run.sh key alt+space m           # active window System menu → Move
#   86run.sh key Right Right Return     # jog + commit the move (triggers the blit)
set -euo pipefail
PROJECT_ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$PROJECT_ROOT"

# Default = the source build (QT=OFF, SDL, no settings GUI — instrumentable
# oracle).  Override with OSA_86BOX_BIN to drive the downloaded AppImage instead
# (v6.0, full Qt settings GUI, same cfg format) — every disk-wrap / cfg-gen / CD
# extract step below still applies, so the AppImage boots the identical guest but
# lets you open Settings + Media menus by hand:
#   OSA_86BOX_BIN=tools/86box/86Box.AppImage tools/86run.sh --config <ini> --no-bg
BOX=$(tools/osa-tool.sh 86box) || exit 2
ROMS="$PROJECT_ROOT/tools/86box/roms"

NAME=default
CONFIG="experiments/ini/freedos/default.ini"
MODE=interactive          # interactive | headless
SUBCMD=""
SUBARGS=()

# Subcommand form (drive a running headless session):
#   86run.sh {shot|vramdump|stop|key|snapsave|snapload|snapcheck|snapreplay} [args...]
case "${1:-}" in
    shot|vramdump|geomdump|stop|key|blkarm|blkdump|snapsave|snapload|snapcheck|snapreplay) SUBCMD="$1"; shift || true ;;
esac

while [[ $# -gt 0 ]]; do
    case "$1" in
        --config)   CONFIG="$2"; shift 2 ;;
        --name)     NAME="$2"; shift 2 ;;
        --no-bg)    MODE=interactive; shift ;;    # make new-86box path (brun.sh parity)
        --headless) MODE=headless; shift ;;
        -h|--help)  sed -n '2,28p' "$0" | sed 's/^# \?//'; exit 0 ;;
        *)          SUBARGS+=("$1"); shift ;;
    esac
done

SESSION_DIR="$PROJECT_ROOT/build/86session/$NAME"
FIFO="$SESSION_DIR/monitor.in"
PID_FILE="$SESSION_DIR/86box.pid"
XVFB_PID_FILE="$SESSION_DIR/xvfb.pid"
DISPLAY_FILE="$SESSION_DIR/display"   # the pinned :N this session's Xvfb owns
STDOUT="$SESSION_DIR/86box.stdout"
CFG_DIR="$SESSION_DIR/vm"          # -P vmpath (holds the generated 86box.cfg + nvr)

# ── Headless session-control subcommands ───────────────────────────────
# Feed one line to the monitor console.
#
# ★A FIFO WRITE BLOCKS UNTIL A READER ATTACHES, forever.  When 86Box exits the
# FIFO stays on disk with nobody reading it, so `printf > "$FIFO"` never
# returns — and the caller has no way to tell that from "the command is
# working".  Measured 2026-07-30: a Trio64 oracle run died early, verify-vga.sh
# went on polling it with `86run.sh shot`, and the first shot hung for 62
# MINUTES while our own axis had finished in 4.  The sweep never reached the
# report-extraction step, so an hour produced nothing.
#
# Two guards, because either alone still hangs: check the process is alive
# (a dead oracle is the common case), and bound the write (a live-but-wedged
# 86Box is the other one).
mon() {
    if [[ -f "$PID_FILE" ]] && ! kill -0 "$(cat "$PID_FILE" 2>/dev/null)" 2>/dev/null; then
        echo "86run: 86Box (pid $(cat "$PID_FILE" 2>/dev/null)) is not running — '$1' dropped" >&2
        return 1
    fi
    if ! timeout 5 sh -c 'printf "%s\n" "$1" > "$2"' _ "$1" "$FIFO"; then
        echo "86run: monitor write '$1' timed out after 5s — 86Box is not reading the FIFO" >&2
        return 1
    fi
}
if [[ -n "$SUBCMD" ]]; then
    [[ -p "$FIFO" ]] || { echo "86run: no live headless session '$NAME' (run --headless first)" >&2; exit 1; }
    case "$SUBCMD" in
        shot)     mon "screenshot" || exit 1
                  echo "86run: screenshot requested (86Box saves under $CFG_DIR/screenshots/)";;
        vramdump) [[ ${#SUBARGS[@]} -gt 0 ]] || { echo "86run: vramdump needs a file path" >&2; exit 2; }
                  mon "vramdump ${SUBARGS[0]}"; echo "86run: vramdump -> ${SUBARGS[0]}";;
        geomdump) [[ ${#SUBARGS[@]} -gt 0 ]] || { echo "86run: geomdump needs a file path" >&2; exit 2; }
                  mon "geomdump ${SUBARGS[0]}"; echo "86run: geomdump -> ${SUBARGS[0]}";;
        snapsave) # OS Adapter 호환 스냅샷(SNP2) 저장.  ★모니터는 요청만 걸고 86Box
                  # 메인 스레드가 pc_run() 세이프포인트에서 뜬다 — 명령 반환은
                  # «큐에 넣었다» 이지 «다 썼다» 가 아니다.  파일 크기로 확인해라.
                  [[ ${#SUBARGS[@]} -gt 0 ]] || { echo "86run: snapsave needs a file path" >&2; exit 2; }
                  mon "snapsave ${SUBARGS[0]}"; echo "86run: snapsave queued -> ${SUBARGS[0]}";;
        snapload) [[ ${#SUBARGS[@]} -gt 0 ]] || { echo "86run: snapload needs a file path" >&2; exit 2; }
                  mon "snapload ${SUBARGS[0]}"; echo "86run: snapload queued <- ${SUBARGS[0]}";;
        snapcheck) # 왕복 게이트.  결과는 86Box stdout 로그의 [osa_snap] 줄에 나온다.
                  mon "snapcheck ${SUBARGS[0]:-}"; echo "86run: snapcheck queued (결과는 로그의 [osa_snap] 줄)";;
        snapreplay) # 재생 게이트: snapreplay [frames] [dir].  ★도는 동안 키를 넣지 마라 —
                  # 두 실행을 다르게 만드는 진짜 입력이라 게이트가 거짓 FAIL 을 낸다.
                  mon "snapreplay ${SUBARGS[0]:-} ${SUBARGS[1]:-}"
                  echo "86run: snapreplay queued (${SUBARGS[0]:-1000} frames; 결과는 로그의 [osa_snap] 줄)";;
        blkarm)   mon "blkarm"; echo "86run: blkring armed (fill-once capture started)";;
        blkdump)  [[ ${#SUBARGS[@]} -gt 0 ]] || { echo "86run: blkdump needs a file path" >&2; exit 2; }
                  mon "blkdump ${SUBARGS[0]}"; echo "86run: blkring -> ${SUBARGS[0]}";;
        key)      # Keyboard inject via xdotool on this session's pinned display.
                  # Each SUBARG is one xdotool key token; chords use '+' (e.g. alt+space),
                  # sequences are separate tokens (e.g. w i n Return).  prun `key` mirror.
                  [[ ${#SUBARGS[@]} -gt 0 ]] || { echo "86run: key needs at least one keysym" >&2; exit 2; }
                  [[ -f "$DISPLAY_FILE" ]] || { echo "86run: no display for session '$NAME' (run --headless first)" >&2; exit 1; }
                  DISP="$(cat "$DISPLAY_FILE")"
                  # Bare Xvfb has no window manager, so nothing assigns input focus.
                  # Point X input focus at the 86Box window, then XTEST the keys (SDL
                  # ignores synthetic XSendEvent, so we must use real focus + XTEST).
                  WID="$(DISPLAY="$DISP" xdotool search --name '86Box' 2>/dev/null | head -1 || true)"
                  [[ -n "$WID" ]] && DISPLAY="$DISP" xdotool windowfocus "$WID" 2>/dev/null || true
                  DISPLAY="$DISP" xdotool key --clearmodifiers "${SUBARGS[@]}"
                  echo "86run: key ${SUBARGS[*]} -> $DISP (win ${WID:-none})";;
        stop)     if [[ -f "$PID_FILE" ]]; then kill "$(cat "$PID_FILE")" 2>/dev/null || true; fi
                  sleep 0.3
                  [[ -f "$PID_FILE" ]] && kill -KILL "$(cat "$PID_FILE")" 2>/dev/null || true
                  [[ -f "$SESSION_DIR/holder.pid" ]] && kill -KILL "$(cat "$SESSION_DIR/holder.pid")" 2>/dev/null || true
                  # Kill 86Box by its unique -P vmpath (belt-and-suspenders) + the
                  # session's own Xvfb, so neither is orphaned (the old xvfb-run -a
                  # path leaked one Xvfb per run).
                  pkill -9 -f "$CFG_DIR" 2>/dev/null || true
                  [[ -f "$XVFB_PID_FILE" ]] && kill -KILL "$(cat "$XVFB_PID_FILE")" 2>/dev/null || true
                  # SIGKILL denies Xvfb its own cleanup, so remove the display
                  # lock here — otherwise every run leaks one and the 62-wide
                  # pool eventually refuses to start 86Box at all, silently.
                  if [[ -f "$DISPLAY_FILE" ]]; then
                      dn=$(tr -dc '0-9' < "$DISPLAY_FILE" 2>/dev/null)
                      [[ -n "$dn" ]] && rm -f "/tmp/.X${dn}-lock" "/tmp/.X11-unix/X${dn}" 2>/dev/null || true
                  fi
                  rm -f "$FIFO" "$PID_FILE" "$SESSION_DIR/holder.pid" "$XVFB_PID_FILE" "$DISPLAY_FILE"
                  echo "86run: session '$NAME' stopped";;
    esac
    exit 0
fi

[[ -x "$BOX" ]] || { echo "86run: 86Box not built — see docs/oracle/ORACLE-86BOX.md (build GDBSTUB=OFF)" >&2; exit 1; }

# ── Resolve the guest boot image from the ini (mirror brun.sh) ─────────
cfg_get() { tools/config.py --axis 86box get "$CONFIG" "$1"; }

# Devices — every slot of the target instance with its options, defaults filled
# in (tools/config.py devices · tools/devspec.py).  The ini names a slot's device
# (`sound1 = sb16`) and options (`sound1_irq = 7`); this table is the resolved
# view, so no default is re-derived here.  dev <key> → value ("" if absent).
declare -A DEV=()
while IFS= read -r _l; do
    [[ "$_l" == *" = "* ]] && DEV["${_l%% = *}"]="${_l#* = }"
done < <(tools/config.py --axis 86box devices "$CONFIG")
dev() { printf '%s' "${DEV[$1]:-}"; }
# devopt <slot> <option> <spec default> → the value, or "" when it is the default
# (86Box's own defaults match ours, so only a departure needs writing — the shape
# these lines had when they were written from explicit ini keys).
# ★Both helpers return 0 whatever they find: they are used as VAR="$(…)" under
# `set -e`, where a non-zero status ends the whole script.
devopt() { local v; v="$(dev "$1_$2")"; if [[ "$v" != "$3" ]]; then printf '%s' "$v"; fi; return 0; }
# The sound slot holding one of the named devices (space-separated), or "".
sound_slot_of() {
    local n d
    for n in 1 2 3 4; do
        for d in $1; do
            if [[ "$(dev sound$n)" == "$d" ]]; then printf '%s' "$n"; return 0; fi
        done
    done
    return 0
}
mapfile -t IT < <(tools/config.py --axis 86box instance-target "$CONFIG")
V2_EFI_DISK="${IT[0]}"; V2_TARGET_INST="${IT[1]}"
CFG_GUEST_RAM_MB="$(cfg_get "$V2_TARGET_INST.ram_mb")"
CFG_GUEST_CPU="$(cfg_get "$V2_TARGET_INST.cpu")"
mkdir -p "$SESSION_DIR" "$CFG_DIR"

# ── The guest's C: — what 86Box attaches as Primary Master ─────────────
# The ini's `primary_master = hdd <x>` ([disk.<x>] · config.py names it IMG.<x> · docs/platform/DESIGN-GUEST-DISK.md):
#
#   size_mb (+ blank_style)   install scenario — the SAME blank disk our side gets
#     (tools/make-guest-image.sh): raw = all zeros, partitioned = MBR bootstrap +
#     one formatted FAT at LBA 63.  Both axes start from one disk by construction
#     (until 2026-11-13 the oracle always got a virgin disk and warned when ours
#     was the partitioned style).  Opening this axis to installers is what lets the
#     oracle answer questions about SETUP itself (e.g. "does Win95 Setup misreport
#     RAM on our side only?") instead of only about already-installed guests.
#
#   image = <master>          installed — the C: image as is; build-86box-disk.sh
#     pads it to whole cylinders and reports the BPB-derived C/H/S that DOS's own
#     INT 13h math depends on.
#
# KEEP — same open-time contract as `make new` / `new-drm` / `new-qemu`.  Unset
# (default): the oracle disk is remade every launch — same-input-first: a stale
# disk here once made the oracle chain into a partition boot sector and print
# "Invalid system disk" where our (really blank) disk ran into zeros (2026-08-04).
# KEEP=1: reuse it — 86Box has NO savestate, so anything that spans reboots (a
# Win9x install, a driver install) lives only in this file.  Geometry is cached
# beside the disk so KEEP does not re-derive C/H/S from a disk the guest has since
# repartitioned.
C_SEC="$(cfg_get "$V2_TARGET_INST.primary_master_target")"
[[ "$C_SEC" == IMG.* ]] || { echo "86run: the ini's primary_master is not \`hdd <a [disk.*] of the ini>\` — no C: image" >&2; exit 1; }
C_SRC="$(cfg_get "$C_SEC.image")"
if [[ -n "$C_SRC" ]]; then
    [[ -f "$C_SRC" ]] || { echo "86run: C: image not found: $C_SRC" >&2; exit 1; }
    DISK_IMG="$PROJECT_ROOT/build/86box-$(basename "${C_SRC%.*}").img"
    # §master-delta: an .osad master is expanded (cached) into a plain image first.
    C_RAW="$(tools/osad.py path "$C_SRC")" || { echo "86run: cannot expand $C_SRC" >&2; exit 1; }
else
    SIZE_MB="$(cfg_get "$C_SEC.size_mb")"
    STYLE="$(cfg_get "$C_SEC.blank_style" 2>/dev/null || true)"
    DISK_IMG="$PROJECT_ROOT/build/86box-blank-${SIZE_MB}${STYLE:+-$STYLE}.img"
    C_RAW=""
fi
GEOM_F="$DISK_IMG.geom"
if [[ -n "${KEEP:-}" && -f "$DISK_IMG" && -s "$GEOM_F" ]]; then
    DISK_OUT="$(cat "$GEOM_F")"
    echo "86run: KEEP=1 — reusing $DISK_IMG as-is" >&2
    # ★Do NOT replay the cached [86box-disk] lines here.  They describe a build that
    # did not happen this launch — a log that says "wrote ..." when nothing was
    # written is how someone concludes their work was preserved when it was not.
else
    if [[ -z "$C_RAW" ]]; then
        C_RAW="$DISK_IMG.blank"
        tools/make-guest-image.sh --size-mb "$SIZE_MB" $([[ "$STYLE" == raw ]] && echo --raw) "$C_RAW" >&2
    fi
    DISK_OUT="$(tools/build-86box-disk.sh "$C_RAW" "$DISK_IMG")"
    [[ "$C_RAW" == "$DISK_IMG.blank" ]] && rm -f "$C_RAW"
    printf '%s\n' "$DISK_OUT" > "$GEOM_F"
    echo "$DISK_OUT"
fi
read -r HDD_CYLS HDD_HEADS HDD_SPT < <(sed -n \
  's/.*Cylinders=\([0-9]*\) *Heads=\([0-9]*\) *Sectors=\([0-9]*\).*/\1 \2 \3/p' <<<"$DISK_OUT")
[[ -n "$HDD_CYLS" && -n "$HDD_HEADS" && -n "$HDD_SPT" ]] || {
    echo "86run: could not parse C/H/S from build-86box-disk.sh" >&2; exit 1; }

# ── CPU: 86Box has no KVM passthrough; map 'host' to the target generation ─
#
# ★`cpu_model` is the ini key that makes the two axes agree on the CPU (our app
#   swaps its CPUID table for the same value; docs/platform/DESIGN-86BOX-SNAPSHOT.md §D6).
#   It NAMES THE PART, so both ends translate the same word — which is the point:
#   before it existed, `cpu = host` silently meant "our fixed Pentium II table"
#   on one axis and "pentiumpro at 120 MHz" here, and nothing said so.
#   ★Unset = OUR product default, the Pentium II Klamath at 300 MHz (setup_cfg.c
#   cpu_model 0 · cpu_clock.c top bin) — the same part the machine p65up5_cpknd
#   (the PII CPU card) carries.  It fell back to pentiumpro (200 MHz) here until
#   2026-10-10 while our side ran the PII 300, so every comparison made without
#   the key set compared two different CPUs.
# ── 486 Class board (docs/device/DESIGN-486-CLASS.md): the ini's `machine =
#   vli486sv2g` is 86Box's machine of the same name, same ROM, its own part
#   (486DX2-66).  Everything p65up5-shaped below (Slot-1 speeds, PCI cards, the
#   template nvr's boot-order byte) is bypassed for it.
CFG_MACHINE="$(cfg_get "$V2_TARGET_INST.machine" 2>/dev/null | tr 'A-Z' 'a-z' || true)"
CFG_CPU_MODEL="$(cfg_get "$V2_TARGET_INST.cpu_model")"
case "$CFG_CPU_MODEL" in
    pentiumpro|ppro) CPU_FAMILY=pentiumpro ;;
    pentium2)        CPU_FAMILY=pentium2_klamath ;;
    i486dx2)         CPU_FAMILY=i486dx2 ;;
    "")              CPU_FAMILY="" ;;      # fall through to the cpu= mapping
    *) echo "86run: unknown cpu_model '$CFG_CPU_MODEL' (pentium2|pentiumpro)" >&2; exit 1 ;;
esac
if [[ -n "$CPU_FAMILY" ]]; then
    echo "86run: cpu_family <- $CPU_FAMILY (from ini cpu_model='$CFG_CPU_MODEL')" >&2
else
    case "$CFG_GUEST_CPU" in
        host|"") CPU_FAMILY=pentium2_klamath ;;      # = our cpu_model 0 (PII Klamath)
        *)       CPU_FAMILY="$CFG_GUEST_CPU" ;;
    esac
fi
# Speed / multiplier — from the ini's `cpu_mhz`, the same key our app scales its
# guest TSC to (docs/cpu/DESIGN-GUEST-TSC.md), so both axes run the same part at
# the same clock.  Absent = the part's top bin (PPro 200 · PII 300 — the values
# our cpu_clock.c defaults to).  The multiplier is the part's, as in 86Box's
# cpu_table (the bus is derived from speed / multi there too).
# OSA86_CPU_SPEED still overrides the speed (Hz) for oracle-only measurements.
CFG_CPU_MHZ="$(cfg_get "$V2_TARGET_INST.cpu_mhz")"
if [[ -z "$CFG_CPU_MHZ" || "$CFG_CPU_MHZ" == 0 ]]; then
    case "$CPU_FAMILY" in pentium2*) CFG_CPU_MHZ=300 ;; *) CFG_CPU_MHZ=200 ;; esac
fi
# ★86Box takes an unknown cpu_family SILENTLY: config.c falls back to the
#   machine's first eligible family at its first speed — on p65up5_cpknd (Slot 1)
#   that is a Pentium Pro at 90 MHz.  `pentium2` was mapped verbatim here for two
#   months; the family is `pentium2_klamath`, so every cpu_model = pentium2 run on
#   this axis was a PPro 90 (caught 2026-10-10 by reading the session cfg back).
#   So the name is checked against the CPU table this 86Box was built from.
CPU_TABLE="$PROJECT_ROOT/tools/86box/src/src/cpu/cpu_table.c"
if [[ -f "$CPU_TABLE" ]] && ! grep -q "internal_name *= *\"$CPU_FAMILY\"" "$CPU_TABLE"; then
    echo "86run: cpu_family '$CPU_FAMILY' is not in 86Box's CPU table ($CPU_TABLE) —" >&2
    echo "       86Box would silently run another CPU.  Refusing." >&2
    exit 1
fi
if [[ "$CFG_MACHINE" == vli486sv2g ]]; then
    CPU_FAMILY=i486dx2; CFG_CPU_MHZ=66
    echo "86run: machine vli486sv2g — cpu_family <- i486dx2 66 MHz (the board's part)" >&2
fi
case "$CFG_CPU_MHZ" in
    66) CPU_MULTI=2 ;;
    150|166) CPU_MULTI=2.5 ;; 180|200) CPU_MULTI=3 ;;
    233) CPU_MULTI=3.5 ;; 266) CPU_MULTI=4 ;; 300) CPU_MULTI=4.5 ;;
    *) echo "86run: cpu_mhz '$CFG_CPU_MHZ' is not a speed these parts shipped at" >&2; exit 1 ;;
esac
case "$CFG_CPU_MHZ" in 66) CPU_HZ=66666666 ;; 166) CPU_HZ=166666666 ;; 233) CPU_HZ=233333333 ;; 266) CPU_HZ=266666666 ;;
                       *) CPU_HZ=$(( CFG_CPU_MHZ * 1000000 )) ;; esac
CPU_SPEED=${OSA86_CPU_SPEED:-$CPU_HZ}
MEM_KB=$(( ${CFG_GUEST_RAM_MB:-128} * 1024 ))

# ── initial_state: the ini's snapshot start point, on THIS axis too ────────
#
# make-repro.sh-class experiments pin their starting moment with a snapshot
# instead of a boot sequence (`initial_state = snapshots/foo-initial.bin`).
# Our stack honours it by baking the file into the metapartition as
# /SNAPSHOT/SNAPINIT.BIN (make-machine-dir.sh); 86Box honours it through
# OSA_SNAP_LOAD, which osa_snap.c has had since M4 but nothing wired up.
# Same key, same resolution rule (relative to the INI FILE's directory), so a
# repro .ini reaches the same guest moment on either axis.
#
# ★A missing file is fatal, exactly as in make-machine-dir.sh.  The failure mode
#   of skipping it is a silent COLD BOOT that looks like a successful run — the
#   experiment would answer a question about a different guest moment than the
#   one it names, and nothing on screen would say so.
#
# ★D5 applies: a snapshot our stack wrote and 86Box resumed is a GRAFT, not the
#   oracle's independent testimony.  The banner below says so on every run, and
#   OSA_86BOX_COLD=1 skips the load when you want the independent cold axis.
SNAP_ENV=()
CFG_INITIAL_STATE="$(cfg_get "$V2_TARGET_INST.initial_state")"
if [[ -n "$CFG_INITIAL_STATE" && "${OSA_86BOX_COLD:-0}" != 1 ]]; then
    CONFIG_DIR="$(cd "$(dirname "$CONFIG")" && pwd)"
    case "$CFG_INITIAL_STATE" in
        /*) SNAP_PATH="$CFG_INITIAL_STATE" ;;
        *)  SNAP_PATH="$CONFIG_DIR/$CFG_INITIAL_STATE" ;;
    esac
    [[ -f "$SNAP_PATH" ]] || {
        echo "86run: initial_state '$CFG_INITIAL_STATE' resolved to '$SNAP_PATH' — file not found." >&2
        echo "       Path is relative to the ini file's directory ($CONFIG_DIR)." >&2
        exit 1; }
    SNAP_ENV=(OSA_SNAP_LOAD="$SNAP_PATH")
    echo "86run: initial_state <- $SNAP_PATH (OSA_SNAP_LOAD)" >&2
    # Which axis wrote it decides whether this run is a graft or a same-axis
    # resume.  backend_id is the label (§D6) — never guess from field values.
    SNAP_BACKEND="$(tools/snap_inspect.py info "$SNAP_PATH" 2>/dev/null \
                    | sed -n 's/^Backend ID: *//p' | head -1)"
    case "$SNAP_BACKEND" in
        4*) echo "86run:   backend $SNAP_BACKEND — same-axis resume" >&2 ;;
        "") echo "86run:   ⚠ could not read backend_id (snap_inspect failed) — is this an SNP2 file?" >&2 ;;
        *)  echo "86run:   ★CROSS-AXIS GRAFT: backend $SNAP_BACKEND wrote this file." >&2
            echo "86run:   Results are a diagnostic differential, NOT the oracle's independent" >&2
            echo "86run:   testimony (DESIGN-86BOX-SNAPSHOT.md §D5).  OSA_86BOX_COLD=1 to cold-boot." >&2 ;;
    esac
elif [[ -n "$CFG_INITIAL_STATE" ]]; then
    echo "86run: OSA_86BOX_COLD=1 — ignoring ini initial_state='$CFG_INITIAL_STATE' (cold boot)" >&2
fi

# ── VM config: copy the validated template (cfg + initialized nvr/CMOS), then
# patch the ini-derived bits.  A minimal from-scratch cfg hangs 86Box at machine
# init (missing [General]/nvr state); the template is the iso-verified known-good.
# The FIXED SET (machine p65up5_cpknd i440FX/PIIX3 + Cirrus GD5446 4MB PCI + SB16,
# NIC off) lives in the template — the 4th oracle mirror point (see header).
. tools/osa-busy.sh
osa_busy_guard "86run" || exit 1                 # 다른 에뮬레이터와 겹쳐 띄우지 않는다 (osa-busy.sh)
TEMPLATE="$PROJECT_ROOT/tools/86box/template-vm"
[[ -f "$TEMPLATE/86box.cfg" ]] || {
    echo "86run: missing $TEMPLATE/86box.cfg (see docs/oracle/ORACLE-86BOX.md — the" >&2
    echo "       known-good 86Box VM template: fixed device set + initialized nvr)" >&2
    exit 1; }
cp -r "$TEMPLATE/." "$CFG_DIR/"
# Patch the guest disk (ini-derived) + CPU/mem into the template cfg.  The build
# is DYNAREC=ON (fast boot) ↔ the template sets cpu_use_dynarec = 1.
sed -i \
    -e "s|^hdd_01_fn = .*|hdd_01_fn = $DISK_IMG|" \
    -e "s|^hdd_01_parameters = .*|hdd_01_parameters = $HDD_SPT, $HDD_HEADS, $HDD_CYLS, 0, ide|" \
    -e "s|^hdd_01_ide_channel = .*|hdd_01_ide_channel = 0:0|" \
    -e "s|^mem_size = .*|mem_size = $MEM_KB|" \
    -e "s|^cpu_family = .*|cpu_family = $CPU_FAMILY|" \
    -e "s|^cpu_speed = .*|cpu_speed = $CPU_SPEED|" \
    -e "s|^cpu_multi = .*|cpu_multi = $CPU_MULTI|" \
    "$CFG_DIR/86box.cfg"

# ── Video card: mirror the ini's `video` slot (4th-oracle faithfulness) ────────
# Our emulator picks the guest adapter per the ini's `video` slot (Cirrus GD5446
# default, or S3 ViRGE/DX), so the 86Box oracle MUST use the SAME chip — else the
# comparison isn't apples-to-apples.  Map our video device → the 86Box gfxcard
# internal name and patch it into the template (which ships the Cirrus default).
#   OSA_86BOX_GFXCARD overrides everything — an explicit escape hatch for
#   hardware-hypothesis experiments (a chip neither side normally uses).
CFG_VIDEO_CARD="$(dev video)"
case "${OSA_86BOX_GFXCARD:-}" in
    "")  # no explicit override — derive from the ini's video slot
        GFXCARD=$(tools/config.py 86box-card "$CONFIG") || exit 1      # the card table: tools/ini_axes.py VIDEO
        echo "86run: gfxcard <- $GFXCARD (from ini video='$CFG_VIDEO_CARD')" >&2
        ;;
    *)   GFXCARD="$OSA_86BOX_GFXCARD"
         echo "86run: ⚠ gfxcard override -> $GFXCARD (OSA_86BOX_GFXCARD; ini video='$CFG_VIDEO_CARD')" >&2
        ;;
esac
sed -i "s|^gfxcard = .*|gfxcard = $GFXCARD|" "$CFG_DIR/86box.cfg"

# The 486 board: no PCI — the basic card is IBM VGA (ISA; ours is the std card on
# ISA with SeaVGABIOS's ISA ROM, so the VBIOS differs), IDE is the plain two-channel ISA
# controller, and its NVRAM starts virgin (the template's nvr is p65up5's).
if [[ "$CFG_MACHINE" == vli486sv2g ]]; then
    # The VL-Bus cards stay what the ini asked for; anything else (a PCI card) falls back to IBM VGA.
    case "$GFXCARD" in s3_trio64_vlb|cl_gd5428_migrated_vlb|vga) ;; *) GFXCARD=vga ;; esac
    sed -i -e "s|^machine = .*|machine = vli486sv2g|" \
           -e "s|^gfxcard = .*|gfxcard = $GFXCARD|" \
           -e "s|^hdc_1 = .*|hdc_1 = ide_isa_2ch|" \
           -e "/^hdc_2 = /d" \
           "$CFG_DIR/86box.cfg"
    mv -f "$CFG_DIR/nvr/p65up5_cpknd.nvr" "$CFG_DIR/nvr/p65up5_cpknd.nvr.unused" 2>/dev/null || true
    echo "86run: vli486sv2g — gfxcard $GFXCARD · hdc ide_isa_2ch · virgin NVRAM" >&2
fi

# ── Second video card ("Video #2" — Win98 multi-monitor experiments, opt-in) ──
# Our emulator has no second card yet (DESIGN-DEVICE-OPTIONS §1.2 dual monitor).
#   OSA_86BOX_GFXCARD2=<86Box internal name> → `gfxcard_2`.  86Box's Qt settings
#   only OFFER GD5436/GD5446 PCI (VIDEO_FLAG_TYPE_SECONDARY) and MDA/Hercules
#   as Video #2 next to a VGA card; config.c loads any name, so other cards
#   here are outside what 86Box itself vouches for.  The second monitor's window
#   exists only in the Qt build (OSA_86BOX_BIN=AppImage).  The SDL source build
#   used to DROP Video #2 at start (unix/sdl_main.c) — OSA86_GFX2=1 (exported
#   below) keeps it on the bus; its one window shows monitor OSA86_SDL_MON=<n>.
# ★Video #2 is device_add()ed FIRST (vid_table.c video_reset), so it takes the
#   lower PCI slot and the system BIOS POSTs it as the PRIMARY VGA; `gfxcard`
#   becomes Win98's secondary.  To test card X as the secondary: GFXCARD=X,
#   GFXCARD2=<primary>.  Measured 2026-11-20 (p65up5 Award · Win98 SE kor) —
#   DESIGN-DEVICE-OPTIONS §1.2.
if [[ -n "${OSA_86BOX_GFXCARD2:-}" ]]; then
    sed -i "s|^gfxcard = .*|&\ngfxcard_2 = $OSA_86BOX_GFXCARD2|" "$CFG_DIR/86box.cfg"
    # The source build's SDL frontend drops Video #2 at start unless told (unix/sdl_main.c).
    export OSA86_GFX2=1
    echo "86run: gfxcard_2 <- $OSA_86BOX_GFXCARD2 (OSA_86BOX_GFXCARD2)" >&2
fi

# ── 3D add-on: Voodoo 1 / 2 next to the 2D card (opt-in) ──────────────────────
# Our emulator has no Voodoo yet; this is for oracle-side experiments (does a
# game's 3D mode pick up an add-on 3D card? — DESIGN-DEVICE-OPTIONS §1.2).
#   OSA_86BOX_VOODOO=1 → 3Dfx Voodoo Graphics · =2 → Voodoo 2 (vid_voodoo.c type
#   VOODOO_1=0 / VOODOO_2=2) · 4 MB frame buffer + 4 MB texture.  PCI chassis only
#   (the template's p65up5 is PCI).
# The ini's `addon3d` slot picks the same thing (src/guest/vga/voodoo.h).
if [[ -z "${OSA_86BOX_VOODOO:-}" ]]; then
    case "$(dev addon3d)" in
        voodoo1) OSA_86BOX_VOODOO=1 ;;
        voodoo2) OSA_86BOX_VOODOO=2 ;;
    esac
fi
case "${OSA_86BOX_VOODOO:-}" in
    "") ;;
    1|2)
        VOODOO_TYPE=$([[ "$OSA_86BOX_VOODOO" == 1 ]] && echo 0 || echo 2)
        sed -i "s|^gfxcard = .*|&\nvoodoo = 1|" "$CFG_DIR/86box.cfg"
        printf '\n[3Dfx Voodoo Graphics]\ntype = %s\nframebuffer_memory = 4\ntexture_memory = 4\n' \
            "$VOODOO_TYPE" >> "$CFG_DIR/86box.cfg"
        echo "86run: voodoo add-on <- Voodoo ${OSA_86BOX_VOODOO} (type $VOODOO_TYPE · OSA_86BOX_VOODOO)" >&2 ;;
    *)  echo "86run: ⚠ OSA_86BOX_VOODOO='$OSA_86BOX_VOODOO' — want 1 or 2; ignored" >&2 ;;
esac

# ── Boot order: honor the ini's `priority` (4th-oracle faithfulness) ──────────
# 86Box has no cfg key for this — the boot sequence lives in the machine's CMOS,
# i.e. the nvr the template ships, which every run copies fresh.  Left alone the
# oracle always boots "C,A" and an install scenario dies at "DISK BOOT FAILURE"
# no matter what the ini declared.
#
# The byte was found empirically, not guessed: two runs that differ ONLY in the
# Award "BIOS FEATURES SETUP → Boot Sequence" field, each saved through the
# BIOS's own Save & Exit, then their nvrs diffed.  Apart from the RTC seconds/
# minutes the sole difference was
#     CMOS 0x3C : 0xF1  (C,A)  ->  0xF3  (CDROM,C,A)
# so the sequence is the low nibble of 0x3C and the surrounding bits (0xF0 here)
# are other BIOS-features flags that must be preserved.  No checksum byte moved,
# so there is nothing to recompute.  (Comparing against the pristine template
# instead is useless — the first Save & Exit also normalises HDD-autodetect and
# a dozen other fields, which is what made an earlier 30-byte diff unreadable.)
#
# `priority` is a BIOS-drive-number CSV (0x00 floppy / 0x80 HDD / 0xE0 first CD /
# 0xFF end-of-list sentinel); only the FIRST entry can be expressed here, since
# Award's field is a fixed menu rather than a free list.
#
# ★Machine-specific: 0x3C and these values belong to THIS ROM (p65up5_cpknd,
# Award).  Swapping the oracle machine means redoing the two-run diff above.
CFG_PRIORITY="$(cfg_get "$V2_TARGET_INST.priority" 2>/dev/null || true)"
BOOT_FIRST="$(printf '%s' "$CFG_PRIORITY" | cut -d, -f1 | tr -d ' ' | tr 'A-Z' 'a-z')"
case "$BOOT_FIRST" in
    0xe0) BOOTSEQ_NIB=3; BOOTSEQ_NAME="CDROM,C,A" ;;
    0x00) BOOTSEQ_NIB=0; BOOTSEQ_NAME="A,C" ;;
    # 4..6 = the ROM's menu order (see cmos.c cmos_set_boot_sequence)
    0x81) BOOTSEQ_NIB=4; BOOTSEQ_NAME="D,A" ;;
    0x82) BOOTSEQ_NIB=5; BOOTSEQ_NAME="E,A" ;;
    0x83) BOOTSEQ_NIB=6; BOOTSEQ_NAME="F,A" ;;
    ""|0xff|0x80|*) BOOTSEQ_NIB=1; BOOTSEQ_NAME="C,A" ;;
esac
NVR_FILE="$CFG_DIR/nvr/p65up5_cpknd.nvr"
if [[ -f "$NVR_FILE" ]]; then
    python3 - "$NVR_FILE" "$BOOTSEQ_NIB" <<'PY'
import sys
path, nib = sys.argv[1], int(sys.argv[2])
b = bytearray(open(path, 'rb').read())
if len(b) > 0x3C:
    b[0x3C] = (b[0x3C] & 0xF0) | (nib & 0x0F)
    open(path, 'wb').write(b)
PY
    echo "86run: boot sequence <- $BOOTSEQ_NAME (CMOS 0x3C nibble $BOOTSEQ_NIB;" \
         "from ini priority='${CFG_PRIORITY:-unset}')" >&2
else
    echo "86run: ⚠ $NVR_FILE missing — boot order left at the template default" >&2
fi

# ── 86Box Unit Tester device (always on for the oracle axis) ──────────────────
# Guest-visible verification device: the guest arms it with a magic sequence on
# port 0x80, then asks the EMULATOR for its own screen -- dimensions, raw BGRX
# pixels, or a CRC-32 of any rectangle.  That turns "compare the two axes" from
# eyeballing screenshots into comparing a number, which is the whole point of
# having an oracle.  Spec: 86Box doc/specifications/86box-unit-tester.md (CC0);
# our side implements the same protocol so ONE test binary runs on both.
# 86Box defaults it off, and it lives in a section the template does not carry,
# so append the section when absent.  The exit command stays enabled here (it is
# how a headless oracle run reports a verdict and terminates).
if grep -q '^\[Other peripherals\]' "$CFG_DIR/86box.cfg"; then
    sed -i "s|^unittester_enabled = .*|unittester_enabled = 1|" "$CFG_DIR/86box.cfg"
    grep -q '^unittester_enabled' "$CFG_DIR/86box.cfg" \
        || sed -i "/^\[Other peripherals\]/a unittester_enabled = 1" "$CFG_DIR/86box.cfg"
else
    printf '\n[Other peripherals]\nunittester_enabled = 1\n' >> "$CFG_DIR/86box.cfg"
fi

# ── Monitor EDID: the file the ini seeds onto the app partition, by its host path ──
sed -i '/^monitor_edid/d' "$CFG_DIR/86box.cfg"
MON_EDID="$(cfg_get "$V2_TARGET_INST.monitor_edid" 2>/dev/null | tr -d '[:space:]' || true)"
# §mon-model — a model name (src/config/monitor_model.c) is ours to build, like the default below
cc -I src -o build/osa-edid tools/osa-edid.c || { echo "86run: osa-edid failed" >&2; exit 2; }
if [[ "${MON_EDID,,}" == "none" ]]; then
    echo "86run: ⚠ ini monitor_edid=none (no DDC) — 86Box has no such choice and keeps its default monitor" >&2
elif [[ "${MON_EDID,,}" == "host" ]]; then
    # §host-mon — our machine fits the host monitor to its card at boot; the oracle has no host monitor of its own
    echo "86run: ⚠ ini monitor_edid=host — 86Box keeps its default monitor (fit one by hand: build/osa-edid <out> host <EDID> <w> <h>)" >&2
elif [[ -n "$MON_EDID" ]] && build/osa-edid build/osa-monitor.edid "$MON_EDID" 2>/dev/null; then
    sed -i "s|^\\[Video\\]|[Video]\nmonitor_edid = 1\nmonitor_edid_path = $PWD/build/osa-monitor.edid|" "$CFG_DIR/86box.cfg"
    grep -q '^monitor_edid = 1' "$CFG_DIR/86box.cfg" || printf '\n[Video]\nmonitor_edid = 1\nmonitor_edid_path = %s\n' "$PWD/build/osa-monitor.edid" >> "$CFG_DIR/86box.cfg"
    echo "86run: monitor EDID <- our model $MON_EDID [ini monitor_edid]" >&2
elif [[ -n "$MON_EDID" ]]; then
    MON_SEED="$(cfg_get "$V2_TARGET_INST.meta_seed" 2>/dev/null | tr -d '[:space:]' || true)"
    if [[ "$(basename "$MON_SEED")" == "$(basename "$MON_EDID")" ]]; then
        sed -i "s|^\\[Video\\]|[Video]\nmonitor_edid = 1\nmonitor_edid_path = $PWD/$MON_SEED|" "$CFG_DIR/86box.cfg"
        grep -q '^monitor_edid = 1' "$CFG_DIR/86box.cfg" || printf '\n[Video]\nmonitor_edid = 1\nmonitor_edid_path = %s\n' "$PWD/$MON_SEED" >> "$CFG_DIR/86box.cfg"
        echo "86run: monitor EDID <- $MON_SEED [ini monitor_edid]" >&2
    else
        echo "86run: ⚠ ini monitor_edid=$MON_EDID has no matching meta_seed — 86Box keeps its default monitor" >&2
    fi
else
    # ★No monitor_edid in the ini = our app's default monitor model (src/config/monitor_model.c), so the
    #   oracle shows the guest the SAME PnP monitor.  86Box's own default («86Box Monitor», EDID 1.4)
    #   made a disk installed on one axis find new hardware on the other — user, 2026-11-08: «PnP 모니터
    #   이름부터 달라서 우리쪽에서 설치된걸 86Box로 가져가면 모니터부터 다시 잡고 있으니 비교가 확실하지가
    #   않지».  OSA_86BOX_MONITOR=86box keeps 86Box's own monitor.
    if [[ "${OSA_86BOX_MONITOR:-osa}" != "86box" ]]; then
        build/osa-edid build/osa-monitor.edid \
            || { echo "86run: osa-edid failed" >&2; exit 2; }
        sed -i "s|^\\[Video\\]|[Video]\nmonitor_edid = 1\nmonitor_edid_path = $PWD/build/osa-monitor.edid|" "$CFG_DIR/86box.cfg"
        grep -q '^monitor_edid = 1' "$CFG_DIR/86box.cfg" || printf '\n[Video]\nmonitor_edid = 1\nmonitor_edid_path = %s\n' "$PWD/build/osa-monitor.edid" >> "$CFG_DIR/86box.cfg"
        echo "86run: monitor EDID <- our built-in monitor (OSA_86BOX_MONITOR=86box keeps 86Box's)" >&2
    else
        echo "86run: monitor EDID <- 86Box's own default (OSA_86BOX_MONITOR=86box)" >&2
    fi
fi

# ── NIC / sound / overscan / COM / LPT: the ini decides here too ─────────────
#
# ★These are ini keys that ALREADY name a device both axes implement, and until
#   now only our axis read them — the template answered for the oracle.  That is
#   the same silent divergence `cpu_model` exists to kill, one layer down: the
#   ini said nothing was different, and a device was.  Measured on
#   install-kor-realbios.ini: our default `nic1 = ne2000` puts an RTL8029AS in
#   front of the guest while the oracle had NO card at all, so the two PCI
#   inventories differed by a device before the guest ran one instruction — and
#   on the real-BIOS axis that lands in the BIOS's own PCI scan and IRQ steering.
#
# ★An ABSENT key means our product default (src/config/setup_cfg.c
#   setup_cfg_set_defaults), never the template's value.  Falling back to the
#   template is what produced the gap; the fallback has to be the same authority
#   our app uses when the ini is silent.
#
# Not translatable, so not attempted:
#   soundN_adlib  — 86Box's sb16 card answers 0x388 itself; there is no way to
#                   take AdLib away while keeping SB16.  Warned below.
#   pcspk_enabled — 86Box's speaker is part of the machine, no cfg key.  Our
#                   default is on, so the axes agree unless an ini turns it off.

# ini bool → 0/1, mirroring config.py's _V2_SETUP_LAYOUT bool transform
# (true/1/yes/on = on, everything else = off).  $2 = our product default.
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

NIC_ON=0; [[ "$(dev nic1)" != none ]] && NIC_ON=1
OVERSCAN_ON="$(ini_bool overscan 0)"
SERIAL_ON="$(ini_bool serial_enabled 1)"
PARALLEL_ON="$(ini_bool parallel_enabled 1)"

# ── COM / LPT ────────────────────────────────────────────────────────────────
#
# 86Box hangs a w83877 super I/O on every one of these machines, so COM1/COM2/
# LPT1 are "there" by default.  We now model that chip too (src/guest/port/),
# so both axes build the same chassis.  This used to be an unconditional
# force-off with an OSA_86BOX_PORTS=1 escape hatch, because the ini had no way
# to say which chassis a run wanted.  It does now — `serial_enabled` /
# `parallel_enabled` (docs/device/DESIGN-SERIAL-LPT.md §4.1) — so the ini names the
# chassis and each axis translates, the same contract nic1 /
# the sound slots already follow.
#
# ★The DEFAULT flipped to ON on 2026-08-16, in setup_cfg.c AND here, when the
#   W83877F landed (DESIGN-SERIAL-LPT.md M3).  An absent key means the chassis
#   our app actually builds, and that chassis now has the ports.  An ini that
#   says `off` gets a portless machine on both axes — the negative control.
#
# ★OSA_86BOX_PORTS=1 still works and now means "force both on regardless of the
#   ini", for poking at the oracle's ports without editing an ini.
#
# cfg keys only, no source patch: serial_setup (device/serial.c) and
# lpt_port_setup (device/lpt.c) skip io_sethandler entirely when enabled=0, so
# 3F8/2F8/378 become ports nobody answers.  COM3+/LPT2+ are already 0.
if [[ "${OSA_86BOX_PORTS:-0}" == 1 ]]; then
    SERIAL_ON=1; PARALLEL_ON=1
fi
sed -i '/^\[Ports (COM & LPT)\]/,/^\[/{/^\[Ports (COM & LPT)\]/d; /^\[/!d}' "$CFG_DIR/86box.cfg"
{
    printf '\n[Ports (COM & LPT)]\n'
    printf 'serial1_enabled = %s\n' "$SERIAL_ON"
    printf 'serial2_enabled = %s\n' "$SERIAL_ON"
    printf 'lpt1_enabled = %s\n'    "$PARALLEL_ON"
} >> "$CFG_DIR/86box.cfg"
echo "86run: com <- $SERIAL_ON, lpt <- $PARALLEL_ON [ini serial_enabled/parallel_enabled]" >&2

# Network.  Our NE2000 is an RTL8029AS (src/guest/net/ne2k.c — PCI 10EC:8029);
# 86Box's same chip is internal name `ne2kpci` (net_ne2000.c rtl8029as_device,
# PCI_VENDID 0x10ec / PCI_DEVID 0x8029).  `net_type = none` gives a
# guest-visible card with no host backend, which is what our side is in
# practice.  The card's `bios` option defaults to 0 on both axes, so neither
# adds an option ROM.  No `net_01_card` line at all = 86Box's own "no NIC" —
# which is what the template shipped (its `net_0N_link = 0` lines were inert:
# link state is only read for a card that exists).
#
# ★Still divergent, and not closable here: the SLOT.  p65up5 registers card
#   slots at PCI dev 0x09-0x0D (m_at_socket7.c:115), so the Cirrus takes 0x09
#   and this NIC 0x0A, while our board puts the NIC at 00:03.0.  That gap
#   predates this block (the video card already differs the same way) and
#   closing it means mirroring the slot map, not a config key.
#
# ★The MAC has to be PINNED.  `mac` defaults to -1, and net_ne2000.c:1127 then
#   draws the low three bytes from random_generate() — and since every launch
#   copies a pristine template, that is a NEW MAC on every single oracle run.
#   Anything that records the address (Win95's registry / DETLOG, a driver
#   screen, a packet capture) would flap for reasons that have nothing to do
#   with what is being measured.  The OUI cannot be matched: 86Box hardcodes
#   00:86:B0 for this board (net_ne2000.c:1156) while ours comes from the host
#   NIC (src/guest/net/ne2k.c:1151) — run-to-run stability is the property that
#   is achievable and the one that matters.  Section name = the device's display
#   name, which is why this only holds for ne2kpci.
#
# ★The BACKEND stays `none` by default and that is deliberate.  A card with no
#   backend still answers every register, which is what the L0/L1 scenarios
#   (S11 ne2ktest / S43 ne2kext) compare — and giving the oracle a live NAT that
#   our axis does not have would put traffic on ONE side of the diff.  The
#   sustained-traffic round (ne2klive) needs the opposite, so
#   it is an OPT-IN, not a default change ([[feedback_dont_change_verified_tools_unasked]]).
#
#   Turn it on with the ini key `nic_net = slirp` on the instance target, or
#   `OSA_86BOX_NET=slirp` for a one-off.  `OSA_86BOX_NET=none` forces it back off
#   even when the ini asks for it (both directions, like OSA_86BOX_MPU401).
#
# ★The SLiRP NETWORK is pinned to 10.0.2.0/24 and that is what makes the axes
#   comparable at all.  86Box otherwise derives the range from the card INDEX
#   (net_slirp.c: `0x0a000000 | slirp_card_num << 8`), so the oracle would come
#   up on a different /24 than ours (src/host/net_slirp.c pins 10.0.2.0/24) and a
#   guest binary with the gateway compiled in would talk to nothing.  Same key
#   86Box's own GUI writes: `net_01_addr` (config.c, masked to a /24).
NIC_NET="$(cfg_get "$V2_TARGET_INST.nic_net" 2>/dev/null || true)"
NIC_NET="$(printf '%s' "$NIC_NET" | tr -d '[:space:]' | tr 'A-Z' 'a-z')"
[[ -z "$NIC_NET" ]] && NIC_NET=none
if [[ -n "${OSA_86BOX_NET:-}" ]]; then
    NIC_NET="$(printf '%s' "$OSA_86BOX_NET" | tr -d '[:space:]' | tr 'A-Z' 'a-z')"
fi
case "$NIC_NET" in
    none|slirp) ;;
    *) echo "86run: nic_net='$NIC_NET' is not none|slirp — refusing" >&2; exit 2 ;;
esac

sed -i '/^\[Network\]/,/^\[/{/^\[Network\]/d; /^\[/!d}' "$CFG_DIR/86box.cfg"
sed -i '/^\[Realtek RTL8029AS #1\]/,/^\[/{/^\[Realtek RTL8029AS #1\]/d; /^\[/!d}' "$CFG_DIR/86box.cfg"
{
    printf '\n[Network]\n'
    if [[ "$NIC_ON" == 1 && "$(dev nic1)" == ne2k ]]; then
        # The 486 boards' ISA card — 86Box's `ne2k` (NE2000 Compatible) with the same jumpers.
        printf 'net_01_card = ne2k\n'
        printf 'net_01_net_type = %s\n' "$NIC_NET"
        [[ "$NIC_NET" == slirp ]] && printf 'net_01_addr = 10.0.2.0\n'
        printf '\n[NE2000 Compatible #1]\nbase = %s\nirq = %s\nmac = 12:34:56\n' \
               "$(dev nic1_base)" "$(dev nic1_irq)"   # base: 86Box config_get_hex16 reads hex
    elif [[ "$NIC_ON" == 1 ]]; then
        printf 'net_01_card = ne2kpci\n'
        printf 'net_01_net_type = %s\n' "$NIC_NET"
        [[ "$NIC_NET" == slirp ]] && printf 'net_01_addr = 10.0.2.0\n'
        printf '\n[Realtek RTL8029AS #1]\nmac = 12:34:56\n'
    fi
} >> "$CFG_DIR/86box.cfg"
if [[ "$NIC_ON" == 1 ]]; then
    if [[ "$NIC_NET" == slirp ]]; then
        echo "86run: nic <- ne2kpci (RTL8029AS, net_type=slirp, 10.0.2.0/24) [ini nic_net]" >&2
    else
        echo "86run: nic <- ne2kpci (RTL8029AS, net_type=none) [ini nic1]" >&2
    fi
else
    echo "86run: nic <- none [ini nic1 = none]" >&2
fi

# Sound — the four sound slots map 1:1 onto 86Box's sndcard · sndcard2..4, and a
# device's settings go in a section named "<display name> #<slot>" (86Box numbers
# device instances by slot).  `sndcard = none` is 86Box's device_none
# (device.c:1173).  ini: sound1..sound4 + `soundN_<option>` (tools/devspec.py).
#
# ★The stand-alone `adlib` card maps to none, as `sb16_enabled = off` did before:
#   86Box has an `adlib` device, but switching the oracle onto it is a change of
#   that axis, not part of the key rename — warned below.
sb_family_86() {   # our device → 86Box internal name · display name
    case "$1" in
        sb16)            printf 'sb16|Sound Blaster 16' ;;
        sbprov2)         printf 'sbprov2|Sound Blaster Pro v2' ;;
        # 86Box's AWE64s are all ISA PnP; ours is jumpered, so both map to the jumpered AWE32 (DSP 4.12).
        sbawe32|sbawe64) printf 'sbawe32|Sound Blaster AWE32' ;;
        gus)             printf 'gus|Gravis UltraSound' ;;
        gusv37)          printf 'gusv37|Gravis UltraSound (rev 3.7)' ;;
        *)               printf 'none|' ;;
    esac
}
sed -i '/^sndcard[234] = /d' "$CFG_DIR/86box.cfg"
for _sec in "Sound Blaster 16" "Sound Blaster Pro v2" "Sound Blaster AWE32" "Gravis UltraSound" "Gravis UltraSound (rev 3.7)"; do
    for _n in 1 2 3 4; do
        sed -i "/^\[$_sec #$_n\]/,/^\[/{/^\[$_sec #$_n\]/d; /^\[/!d}" "$CFG_DIR/86box.cfg"
    done
done
SB_SLOT="$(sound_slot_of 'sb16 sbprov2 sbawe32 sbawe64')"
GUS_SLOT="$(sound_slot_of 'gus gusv37')"
for _n in 1 2 3 4; do
    IFS='|' read -r _card _name <<<"$(sb_family_86 "$(dev sound$_n)")"
    _key=sndcard; [[ $_n != 1 ]] && _key=sndcard$_n
    if [[ $_n == 1 ]]; then
        if grep -q '^sndcard = ' "$CFG_DIR/86box.cfg"; then
            sed -i "s|^sndcard = .*|sndcard = $_card|" "$CFG_DIR/86box.cfg"
        else
            printf '\n[Sound]\nsndcard = %s\n' "$_card" >> "$CFG_DIR/86box.cfg"
        fi
    elif [[ "$_card" != none ]]; then
        sed -i "/^sndcard = /a $_key = $_card" "$CFG_DIR/86box.cfg"
    fi
    if [[ $_n == 1 || "$_card" != none ]]; then echo "86run: $_key <- $_card [ini sound$_n = $(dev sound$_n)]" >&2; fi
done
# OSA_86BOX_SNDCARD=<86Box internal name> — the board's own sound (P4 class CT5880 · no ini slot holds it)
# on the oracle's slot 1, e.g. ct5880 (86Box's PCI-card form; i440FX carries no on-board one).
if [[ -n "${OSA_86BOX_SNDCARD:-}" ]]; then
    sed -i "s|^sndcard = .*|sndcard = $OSA_86BOX_SNDCARD|" "$CFG_DIR/86box.cfg"
    echo "86run: ★ OSA_86BOX_SNDCARD — sndcard <- $OSA_86BOX_SNDCARD" >&2
fi
SNDCARD=none; [[ -n "$SB_SLOT" ]] && IFS='|' read -r SNDCARD _ <<<"$(sb_family_86 "$(dev sound$SB_SLOT)")"

# A UltraSound.  gus_ram is its enum: 1 << (18 + n) bytes.
if [[ -n "$GUS_SLOT" ]]; then
    IFS='|' read -r GUS_DEV GUS_NAME <<<"$(sb_family_86 "$(dev sound$GUS_SLOT)")"
    GUS_RAM=2
    case "$(dev sound${GUS_SLOT}_gus_ram)" in 256) GUS_RAM=0 ;; 512) GUS_RAM=1 ;; esac
    GUS_BASE="$(dev sound${GUS_SLOT}_base)"
    printf '\n[%s #%s]\nbase = 0%s\ngus_ram = %s\n' "$GUS_NAME" "$GUS_SLOT" "$GUS_BASE" "$GUS_RAM" >> "$CFG_DIR/86box.cfg"
    echo "86run: sound$GUS_SLOT <- $GUS_DEV at 0x$GUS_BASE" >&2
fi

# The Blaster's MPU-401 MIDI block.  86Box calls the address `base401` and its
# own "Disabled" selection is the value 0 -- not a magic number, the same
# choice the GUI offers; ours is `soundN_base401 = none`.
#
# ★OSA_86BOX_MPU401 still overrides, both ways: =1 forces the oracle's MPU on
# even when the ini says off, =0 forces it off even when the ini says on.  Use
# it to build a deliberately mismatched pair of chassis; a plain run should
# not need it.
MPU401_ON=0
[[ -n "$SB_SLOT" && "$(dev sound${SB_SLOT}_base401)" != none ]] && MPU401_ON=1
if [[ -n "${OSA_86BOX_MPU401:-}" ]]; then
    MPU401_ON="$OSA_86BOX_MPU401"
    echo "86run: ★ OSA_86BOX_MPU401=$MPU401_ON overrides ini sound${SB_SLOT:-?}_base401" >&2
fi

# The card's jumpers (docs/device/DESIGN-DEVICE-OPTIONS.md §1.1.1) — the options
# sb16_init reads.  Only departures from the shared default are written.
if [[ -n "$SB_SLOT" ]]; then
    S=sound$SB_SLOT
    IFS='|' read -r _ SB_NAME <<<"$(sb_family_86 "$(dev $S)")"
    SB_JUMPERS=""
    _v="$(devopt $S base 220)"; [[ -n "$_v" ]] && SB_JUMPERS+="base = 0$_v"$'\n'
    _v="$(devopt $S irq auto)"; [[ -n "$_v" ]] && SB_JUMPERS+="irq = $_v"$'\n'
    _v="$(devopt $S dma 1)";    [[ -n "$_v" ]] && SB_JUMPERS+="dma = $_v"$'\n'
    [[ "$(dev ${S}_opl)" == off ]] && SB_JUMPERS+="opl = 0"$'\n'
    if [[ "$SNDCARD" == sb16 ]]; then
        case "$(devopt $S dma16 5)" in
            none) SB_JUMPERS+="dma16 = 0"$'\n' ;;
            ?*)   SB_JUMPERS+="dma16 = $(dev ${S}_dma16)"$'\n' ;;
        esac
        if [[ "$MPU401_ON" == 1 ]]; then
            MPU_BASE="$(dev ${S}_base401)"; [[ "$MPU_BASE" == none ]] && MPU_BASE=330
            printf '\n[%s #%s]\nbase401 = 0%s\n%s' "$SB_NAME" "$SB_SLOT" "$MPU_BASE" "$SB_JUMPERS" >> "$CFG_DIR/86box.cfg"
            echo "86run: sb16 MPU-401 <- 0x$MPU_BASE [ini ${S}_base401]" >&2
        else
            printf '\n[%s #%s]\nbase401 = 0\n%s' "$SB_NAME" "$SB_SLOT" "$SB_JUMPERS" >> "$CFG_DIR/86box.cfg"
            echo "86run: sb16 MPU-401 <- disabled [ini ${S}_base401 = none]" >&2
        fi
    elif [[ "$SNDCARD" == sbawe32 ]]; then
        EMU_BASE="$(dev ${S}_emu_base)"; EMU_RAM="$(dev ${S}_onboard_ram)"
        MPU_BASE="$(dev ${S}_base401)"; [[ "$MPU_BASE" == none ]] && MPU_BASE=330
        printf '\n[%s #%s]\nbase401 = 0%s\nemu_base = 0%s\nonboard_ram = %s\n%s' \
               "$SB_NAME" "$SB_SLOT" "$MPU_BASE" "$EMU_BASE" "$EMU_RAM" "$SB_JUMPERS" >> "$CFG_DIR/86box.cfg"
        echo "86run: sbawe32 <- EMU8000 0x$EMU_BASE, $EMU_RAM KB [ini $S]" >&2
    elif [[ "$SNDCARD" == sbprov2 ]]; then
        # dspver is 86Box's enum (snd_sb.h): SBPRO_DSP_301 = 8, SBPRO_DSP_302 = 9.
        [[ "$(dev ${S}_dspver)" == 3.01 ]] && SB_JUMPERS+="dspver = 8"$'\n'
        # An `auto` irq means the model's default on both axes (Pro 7).
        printf '\n[%s #%s]\n%s' "$SB_NAME" "$SB_SLOT" "$SB_JUMPERS" >> "$CFG_DIR/86box.cfg"
        echo "86run: sbprov2 jumpers <- ${SB_JUMPERS//$'\n'/ }" >&2
    fi
fi

# ── MIDI: the module on the MPU-401 wire ───────────────────────────────────
# Our side plugs a FluidSynth GM module into the port (src/guest/sound/
# midi_fluid.c).  86Box can run the SAME backend with the SAME SoundFont, and
# that is worth wiring up: it makes MIDI the one device whose **audio output**
# can be compared across axes, not just its register contract.  (An FM synth of
# our own would have had no counterpart at all.)
#
# `midi_device` takes the device's internal name; per-device settings live in a
# section named after its DISPLAY name, hence "[FluidSynth]".
#
# ★Matched deliberately, because an unmatched knob shows up as a spectral
# difference and gets read as a defect:
#   sound_font   the identical file both sides load
#   output_gain  86Box's percent of FluidSynth's gain; we set 0.8, so 80
#   chorus/reverb  both default ON here and FluidSynth's own defaults are ON
#                too, so they already agree — pinned anyway so a default flip
#                on either side does not silently change one axis
#
# ★What CANNOT be matched: 86Box hardcodes synth.sample-rate = 44100 and
# resamples into its 48 kHz mix (midi_fluidsynth.c:167); we render at 48 kHz
# directly.  So the two spectra are not expected to be bit-identical — compare
# PITCH and TIMING, not the noise floor.
MIDI_SYNTH_ON=1; [[ "$(dev midi_out)" == none ]] && MIDI_SYNTH_ON=0
sed -i '/^\[FluidSynth\]/,/^\[/{/^\[FluidSynth\]/d; /^\[/!d}' "$CFG_DIR/86box.cfg"
sed -i '/^midi_device = /d' "$CFG_DIR/86box.cfg"
MIDI_MODEL="$(dev midi_out)"; [[ "$MIDI_MODEL" == fluidsynth || "$MIDI_MODEL" == none ]] && MIDI_MODEL=""
if [[ "$MIDI_MODEL" == sc55* ]]; then
    echo "86run: ⚠ ini midi_out=$MIDI_MODEL: this oracle build has no Sound Canvas — MIDI off" >&2
elif [[ "$MPU401_ON" == 1 && "$MIDI_SYNTH_ON" == 1 && -n "$MIDI_MODEL" && "$MIDI_MODEL" != gm ]]; then
    # Same names as 86Box's internal ones; its ROM paths are roms/sound/<name>/.
    sed -i "s|^sndcard = |midi_device = $MIDI_MODEL\nsndcard = |" "$CFG_DIR/86box.cfg"
    echo "86run: midi <- $MIDI_MODEL [ini midi_out]" >&2
elif [[ "$MPU401_ON" == 1 && "$MIDI_SYNTH_ON" == 1 ]]; then
    OSA_SF="${SOUNDFONT:-}"
    if [[ -z "$OSA_SF" ]]; then
        for c in /usr/share/sounds/sf3/MuseScore_General.sf3 \
                 /usr/share/sounds/sf3/MuseScore_General_Lite.sf3 \
                 /usr/share/sounds/sf2/MuseScore_General.sf2 \
                 /usr/share/sounds/sf2/FluidR3_GM.sf2; do
            [[ -e "$c" ]] && { OSA_SF=$c; break; }
        done
    fi
    if [[ -n "$OSA_SF" ]]; then
        sed -i "s|^sndcard = |midi_device = fluidsynth\nsndcard = |" "$CFG_DIR/86box.cfg"
        printf '\n[FluidSynth]\nsound_font = %s\noutput_gain = 80\nchorus = 1\nreverb = 1\n' \
               "$OSA_SF" >> "$CFG_DIR/86box.cfg"
        echo "86run: midi <- fluidsynth + $(basename "$OSA_SF") [ini midi_out]" >&2
    else
        echo "86run: ⚠ ini midi_out=fluidsynth but no SoundFont on this machine — the" >&2
        echo "86run:   oracle's MIDI port will be silent while ours is not." >&2
    fi
else
    echo "86run: midi <- none [ini midi_out = none or base401 = none]" >&2
fi

# Audio capture: OSA86_AUDIO_WAV tees the final 48 kHz s16le stereo mix, the
# same format (and the same analysis tool) as our AUDIO_WAV.  Pass it
# through so a caller can set it once and have it reach the emulator.
if [[ -n "${OSA86_AUDIO_WAV:-}" ]]; then
    echo "86run: audio tee -> $OSA86_AUDIO_WAV" >&2
fi

if [[ -z "$SB_SLOT" ]] && [[ " $(dev sound1) $(dev sound2) $(dev sound3) $(dev sound4) " == *" adlib "* ]]; then
    echo "86run: ⚠ ini has the stand-alone AdLib card; the oracle gets none (as before the" >&2
    echo "86run:   slot keys) — FM comparisons in this run are not apples-to-apples." >&2
fi
if [[ -n "$SB_SLOT" && "$(dev sound${SB_SLOT}_adlib)" == off ]]; then
    echo "86run: ⚠ ini sound${SB_SLOT}_adlib = off has no 86Box counterpart — the oracle's" >&2
    echo "86run:   sb16 card answers 0x388 regardless.  OPL comparisons in this run" >&2
    echo "86run:   are not apples-to-apples." >&2
fi

# Overscan — 86Box's [General] enable_overscan (config.c:318).  Both sides
# default it off; the key exists so an ini that turns it on turns it on here too
# (the border changes the raster the presenter scales, so a screenshot compare
# with only one side bordered is meaningless).
if grep -q '^enable_overscan' "$CFG_DIR/86box.cfg"; then
    sed -i "s|^enable_overscan = .*|enable_overscan = $OVERSCAN_ON|" "$CFG_DIR/86box.cfg"
else
    sed -i "/^\[General\]/a enable_overscan = $OVERSCAN_ON" "$CFG_DIR/86box.cfg"
fi

# ── Device topology from the ini (4th-oracle faithfulness) ─────────────
# The boot HDD sits on Primary Master (0:0, patched above — the template ships
# 0:1 = Primary Slave).  config.py owns the ini→86Box translation of the CD /
# floppy drives (parallel to bochs-devices): it emits a `[Floppy and CD-ROM
# drives]` section on the ini-declared channels, so 86Box gets the SAME device
# chassis the guest sees (e.g. `secondary_master = cd` → 86Box Secondary Master
# CD).  A file of an asset put in the drive (`cd <asset>:/<file>`) lives inside our GPT/ext4 volume, which
# 86Box can't mount — so config.py emits it as a `#media: cdrom_NN <img> <path>`
# manifest line and we extract it to a host cue/iso here (86Box reads real files).
# ★A library asset comes as its source FOLDER instead of an image: 86Box then opens the real files
# (link_folder_media) — no baked image, nothing extracted.
CD_CACHE="$PROJECT_ROOT/build/86box-cd"

# link_folder_media <folder> <path in it> <out_dir> <cdrom_NN|fdd_NN> → echoes the host file to open.
# A CD (with its sidecar mates, see below) = links in <out_dir>, one directory whatever their case; a floppy =
# a fresh copy — 86Box writes to it, and the asset is never written.
link_folder_media() {
    local src="$1$2" out_dir="$3" base dir f got
    base="$(basename "$src")"; dir="$(dirname "$src")"
    [[ -f "$src" ]] || { echo "86run: no $src" >&2; return 1; }
    if [[ "$4" == fdd_* && -n "${KEEP:-}" && -f "$out_dir/$base" ]]; then echo "$out_dir/$base"; return; fi   # KEEP=1: with what was written
    mkdir -p "$out_dir"; find "$out_dir" -mindepth 1 -maxdepth 1 \( -type f -o -type l \) -delete
    if [[ "$4" == fdd_* ]]; then
        cp "$src" "$out_dir/$base" && chmod u+w "$out_dir/$base" && echo "$out_dir/$base"; return
    fi
    ln -s "$src" "$out_dir/$base"
    while IFS= read -r f; do
        [[ -n "$f" ]] || continue
        got="$(find -L "$dir" -maxdepth 1 -type f -iname "$(sed 's/[][*?\\]/\\&/g' <<<"$f")" -print -quit)"
        [[ -n "$got" ]] || { mate_missing "$base" "$f" "$dir"; return 1; }
        ln -sf "$got" "$out_dir/$f"
    done < <(media_mates "$out_dir/$base")
    ccd_to_cue "$out_dir/$base"
}

# extract_cd_media <host_gpt_img> <inner_abs_path> <out_dir> → echoes host cue
# path.  Pulls the media file out of the volume's first GPT partition via
# debugfs (no mount / no root).  Cached on the source image mtime so a
# multi-hundred-MB payload extracts once.
#
# ★사이드카 포맷은 «짝» 이 같은 디렉터리에 나란히 있어야 열린다:
#     .cue → FILE "…" 이 가리키는 파일(들)
#     .mds → 같은 basename 의 .mdf.  86Box 는 MDS 푸터에서 파일명을 읽고 그게
#            "*.mdf" 면 .mds 경로의 확장자를 갈아 끼운다 (86Box src/cdrom/
#            cdrom_image.c, `if (!stricmp(fn, "*.mdf"))`).
#     .ccd → 같은 basename 의 .img
# ★짝이 빠지면 86Box 는 오류가 아니라 **세그폴트로 죽는다** (실측 2026-08-25:
#   1.8 KB 짜리 KMW95.mds 만 붙은 채로 Win95 «내 컴퓨터» 에 들어간 순간 죽었다).
#   그래서 여기서는 경고가 아니라 **거부**한다 — 겉보기가 같은 두 경로(짝이 있는
#   부착 / 없는 부착)를 경고로 갈라 두면 로그에 묻히고, 되돌리기 어려운 실패로
#   나타난다.  예전에는 .cue 의 짝만, 그것도 WARNING 으로 흘려보내고 있었다.
# media_mates <cue|mds|ccd|iso> → the files that must lie beside it.  .cue 는 그 텍스트에서 읽고, 나머지는 확장자로 유도한다.
media_mates() {
    local base; base="$(basename "$1")"
    case "${base,,}" in
        *.cue) grep -oiE 'FILE +"[^"]+"' "$1" | sed -E 's/.*"([^"]+)".*/\1/' ;;
        *.mds) echo "${base%.*}.mdf" ;;
        *.ccd) echo "${base%.*}.img" ;;
    esac
}
mate_missing() {
    echo "86run: '$1' 의 짝 '$2' 가 $3 에 없다 — 부착을 거부한다." >&2
    echo "86run:   짝 없는 사이드카를 붙이면 86Box 는 오류가 아니라 세그폴트로 죽는다." >&2
}
# ccd_to_cue <file> → the file to open.  86Box 에는 CloneCD 리더가 없다 (src/cdrom 에 .ccd 경로가 없다) — 그대로 넘기면
# 오류도 없이 빈 드라이브다 (2026-10-30 DH4PK: «Cd (D:)» 만 보였다).  같은 .img 를 가리키는 cue 로 바꿔 넘긴다
# (.sub 는 cue 에 실을 수 없다 — 우리 쪽도 안 읽는다).
ccd_to_cue() {
    local conv="${1%.*}.86box.cue"
    [[ "${1,,}" == *.ccd ]] || { echo "$1"; return; }
    if ! python3 -I "$PROJECT_ROOT/tools/ccd2cue.py" "$1" "$conv" >/dev/null; then
        echo "86run: '$(basename "$1")' 를 cue 로 못 바꿨다 — 부착을 거부한다." >&2
        return 1
    fi
    echo "86run:   ccd -> $(basename "$conv") (86Box 는 .ccd 를 못 읽는다)" >&2
    echo "$conv"
}

extract_cd_media() {
    local host_img="$1" inner="$2" out_dir="$3"
    local start off base cue idir f cand
    start="$(partx -o START -g -n 1:1 "$host_img" | tr -d ' ')"
    off=$(( start * 512 ))
    base="$(basename "$inner")"
    idir="$(dirname "$inner")"; [[ "$idir" == "/" ]] && idir=""
    cue="$out_dir/$base"

    mkdir -p "$out_dir"
    if [[ ! -f "$cue" || "$cue" -ot "$host_img" ]]; then
        # ★경로는 debugfs 명령 안에서 따옴표로 — 공백이 든 이름 («Sonic & Knuckles
        # Collection (USA) (rebuilt from files).iso», 10-31) 을 debugfs 가 인자 여럿으로
        # 쪼개 아무것도 안 꺼낸다.  debugfs 는 실패해도 0 으로 끝나니 결과는 파일로 본다.
        rm -f "$cue"
        debugfs -R "dump \"$inner\" \"$cue\"" "$host_img?offset=$off" >/dev/null 2>&1
        [[ -s "$cue" ]] || { echo "86run: debugfs could not extract $inner from $host_img" >&2; rm -f "$cue"; return 1; }
    fi

    local -a mates=(); mapfile -t mates < <(media_mates "$cue")

    for f in "${mates[@]}"; do
        [[ -z "$f" ]] && continue
        [[ -f "$out_dir/$f" && "$out_dir/$f" -nt "$host_img" ]] && continue
        # 볼륨 안 이름의 확장자 대소문자가 다를 수 있다 — 유도한 이름이 없으면
        # 대문자 변형을 한 번 더 본다(원본 이름은 그대로 유지해서 꺼낸다).
        local got=""
        for cand in "$f" "${f%.*}.$(printf '%s' "${f##*.}" | tr '[:lower:]' '[:upper:]')"; do
            if debugfs -R "dump \"$idir/$cand\" \"$out_dir/$f\"" "$host_img?offset=$off" >/dev/null 2>&1 \
               && [[ -s "$out_dir/$f" ]]; then got="$cand"; break; fi
            rm -f "$out_dir/$f"
        done
        if [[ -z "$got" ]]; then
            mate_missing "$base" "$f" "$host_img"; return 1
        fi
        echo "86run:   mate $f <- $host_img:$idir/$got ($(stat -c%s "$out_dir/$f") B)" >&2
    done
    ccd_to_cue "$cue"
}

# Strip any template-provided section (idempotent — the template has none), then
# append config.py's, resolving #media: manifest lines into cdrom_NN_image_path.
sed -i '/^\[Floppy and CD-ROM drives\]/,/^\[/{/^\[Floppy and CD-ROM drives\]/d; /^\[/!d}' "$CFG_DIR/86box.cfg"
# Extra HDDs (`<slot> = hdd <asset>:`) come as `#hdd:` lines.  They
# belong in [Hard disks] next to the boot disk, so they are placed there.
HDD_EXTRA="$CFG_DIR/hdd-extra"
: > "$HDD_EXTRA"
{
    while IFS= read -r line; do
        if [[ "$line" == '#hdd:'* || "$line" == '#hdd-cow:'* ]]; then
            read -r _tag hkey hchan hspt hhpc hcyl hpath <<<"$line"
            if [[ "$_tag" == '#hdd-cow:' ]]; then
                # `state =` overlay, expanded into the shared osad cache — attach
                # a session-private copy (KEEP=1 keeps an existing one).
                priv="$SESSION_DIR/$hkey.img"
                if [[ -z "${KEEP:-}" || ! -f "$priv" ]]; then
                    cp --reflink=auto --sparse=always "$hpath" "$priv"
                fi
                echo "86run: HDD $hkey <- state overlay $hpath (session copy)" >&2
                hpath="$priv"
            else
                # §lib-ro — a plain `#hdd:` is the library image itself (doskit /
                # winkit), the base every run's overlay and every libbase delta
                # stands on.  86Box opens it read-write and Win9x writes to it on
                # boot (MBR 0xDC–0xDF, boot-sector fields — 11-09) — so attach a
                # session-private copy, never the original.  The copy goes next to
                # the original (same filesystem = where room for it already is;
                # build/ may not hold an 8 GB winkit).  KEEP=1 keeps it.
                src="$(readlink -f "$hpath")"
                priv_dir="$(dirname "$src")/.86run-session/$NAME"
                priv="$priv_dir/$hkey.img"
                mkdir -p "$priv_dir"
                if [[ -z "${KEEP:-}" || ! -f "$priv" ]]; then
                    echo "86run: HDD $hkey — copying $src to a session copy ($(du -h --apparent-size "$src" | cut -f1))…" >&2
                    cp --reflink=auto --sparse=always "$src" "$priv.tmp" && mv -f "$priv.tmp" "$priv"
                fi
                echo "86run: HDD $hkey <- session copy of $src (the original is never attached)" >&2
                hpath="$priv"
            fi
            printf '%s_fn = %s\n%s_ide_channel = %s\n%s_parameters = %s, %s, %s, 0, ide\n%s_speed = ramdisk\n' \
                "$hkey" "$hpath" "$hkey" "$hchan" "$hkey" "$hspt" "$hhpc" "$hcyl" "$hkey" >> "$HDD_EXTRA"
            echo "86run: HDD $hkey <- $hpath (IDE $hchan, C/H/S $hcyl/$hhpc/$hspt)" >&2
            [[ "$hpath" == "$SESSION_DIR"/* || "$hpath" == */.86run-session/* ]] \
                || { echo "86run: HDD $hkey would attach $hpath directly — refusing (§lib-ro)" >&2; exit 1; }
        elif [[ "$line" == '#media:'* ]]; then
            read -r _tag mkey host_img inner <<<"$line"
            # The key names the drive class: cdrom_NN takes `_image_path`,
            # fdd_NN takes `_fn` (86Box's own key names).  Extraction is the
            # same either way — the medium lives inside a host volume.
            if [[ -d "$host_img" ]]; then get=(link_folder_media "$host_img" "$inner" "$CD_CACHE/$mkey" "$mkey")
            else get=(extract_cd_media "$host_img" "$inner" "$CD_CACHE/$mkey"); fi
            if cue="$("${get[@]}")"; then
                case "$mkey" in
                    fdd_*) echo "${mkey}_fn = $cue"
                           echo "86run: FDD media $mkey <- $cue (from $host_img:$inner)" >&2 ;;
                    *)     echo "${mkey}_image_path = $cue"
                           echo "86run: CD media $mkey <- $cue (from $host_img:$inner)" >&2 ;;
                esac
            fi
        else
            printf '%s\n' "$line"
        fi
    done < <(tools/config.py 86box-devices "$CONFIG")
} >> "$CFG_DIR/86box.cfg"
if [[ -s "$HDD_EXTRA" ]]; then
    sed -i "/^\[Hard disks\]/r $HDD_EXTRA" "$CFG_DIR/86box.cfg"
fi
rm -f "$HDD_EXTRA"

# OSA_86BOX_CD=<host file>: this disc in the CD drive instead of the ini's (.mds with its .mdf
# beside it: a disc too big or too protected to go through the library volume).
if [[ -n "${OSA_86BOX_CD:-}" ]]; then
    sed -i "s|^cdrom_01_image_path = .*|cdrom_01_image_path = $OSA_86BOX_CD|" "$CFG_DIR/86box.cfg"
    echo "86run: CD <- $OSA_86BOX_CD (OSA_86BOX_CD)" >&2
fi

# ── Install scenarios: hand the El Torito boot image to floppy A: ───────
# The oracle machine's period AMI BIOS (p65up5_cpknd, 1996) has no ATAPI entry
# in its boot sequence: with a blank target it stops at "DISK BOOT FAILURE,
# INSERT SYSTEM DISK" and never looks at the CD.  Measured 2026-08-04 with the
# Korean Win95 OSR2 disc — POST listed "Sec. Master Disk: CDROM, Mode 4"
# correctly, then refused to boot it.
#
# Our stack boots that disc through El Torito *floppy emulation*: the catalog
# points at a plain 1.44M image and SeaBIOS presents it as drive A:.  So we
# extract that same image and mount it on the oracle's A:.  The bytes that run
# are IDENTICAL — only the delivery differs (real FDC vs. BIOS emulation of
# one), which keeps the comparison honest.  Anything else (patching the BIOS
# boot order in nvr, hand-driving BIOS setup) would be blind byte-poking at a
# binary CMOS blob and would not survive the per-run template copy.
#
# ★Opt-in only (OSA_86BOX_ELTORITO_FLOPPY=1).  Since the boot sequence above is
# now driven by the ini's `priority`, `0xE0` really does make this BIOS boot the
# CD, and pushing a floppy in front of it would silently diverge from the boot
# path the ini declares.  Keep this for ROMs whose sequence has no CDROM entry
# at all: same bytes, delivered through A: instead.
#
# Also gated to a blank C: (an installed master boots off its own HDD),
# skipped when the ini already bound media to A:, and skipped when the ISO is
# no-emulation / not bootable (the extractor exits non-zero and says why).
if [[ -n "${OSA_86BOX_ELTORITO_FLOPPY:-}" ]] \
   && [[ -z "$C_SRC" ]] \
   && grep -q '^fdd_01_type' "$CFG_DIR/86box.cfg" \
   && ! grep -q '^fdd_01_fn' "$CFG_DIR/86box.cfg"; then
    ET_ISO="$(sed -n 's/^cdrom_01_image_path = //p' "$CFG_DIR/86box.cfg" | head -1)"
    if [[ -n "$ET_ISO" && -f "$ET_ISO" ]]; then
        ET_IMG="$CD_CACHE/eltorito-$(basename "${ET_ISO%.*}").img"
        mkdir -p "$(dirname "$ET_IMG")"
        if [[ -f "$ET_IMG" && "$ET_IMG" -nt "$ET_ISO" ]] \
           || tools/eltorito-extract.py "$ET_ISO" "$ET_IMG" >/dev/null; then
            printf 'fdd_01_fn = %s\n' "$ET_IMG" >> "$CFG_DIR/86box.cfg"
            echo "86run: install scenario — El Torito boot image -> floppy A: ($ET_IMG)" >&2
            echo "86run:   (this machine's BIOS has no ATAPI boot entry; same bytes, different delivery)" >&2
        else
            echo "86run: ⚠ $ET_ISO has no El Torito floppy-emulation image — the oracle" >&2
            echo "86run:   will not boot it.  Supply a boot floppy in the ini: floppy_a = 3.5_hd floppylib:/144m/x86BOOT.img" >&2
        fi
    fi
fi

# ── ★The binary must not be older than the source it claims to be ──────────
#
# 86Box lives here as a SOURCE build, and the instrumented variants (ENABLE_IO_LOG
# → build-iolog/) are separate cmake dirs that no make target refreshes.  So a
# hand-built binary rots silently while the tree moves under it, and the axis
# stops being the oracle the tree describes — WITHOUT saying so.
#
# Measured 2026-08-12, the run that made this check exist: `build-iolog` was a
# day old, so the same ini graft-loaded the same snapshot but its 86Box had
# neither the NE2K exchange module nor the recent kbc_at changes.  Its log said
# «미구현 모듈 'NE2K' / 'KBRL' — 건너뜀» and the guest took a path (an OTI CD
# driver announcing "BYPASS KEY PRESSED") that `make new-86box` never shows.
# That reads exactly like "the two oracles disagree", which would be the end of
# this axis's usefulness — it was one oracle and one stale binary.
#
# Warn by default (some flows knowingly pin an old binary); OSA_86BOX_STRICT=1
# to make it fatal.
# The downloaded AppImage is not built from this tree, so the check means nothing
# there (and every file is "newer" → find|head SIGPIPE under pipefail killed the launch).
if [[ -z "$SUBCMD" && -x "$BOX" && "$BOX" != *.AppImage && -d "$PROJECT_ROOT/tools/86box/src" ]]; then
    NEWER=$(find "$PROJECT_ROOT/tools/86box/src" \( -name '*.c' -o -name '*.h' \) \
                 -newer "$BOX" -printf '%P\n' 2>/dev/null | head -20)
    if [[ -n "$NEWER" ]]; then
        echo "86run: ⚠ STALE EMULATOR — $(printf '%s\n' "$NEWER" | wc -l)+ source files are newer than" >&2
        echo "86run:   $BOX" >&2
        printf '86run:     %s\n' $(printf '%s\n' "$NEWER" | head -3) >&2
        echo "86run:   This axis is NOT the tree you are reading.  Rebuild first:" >&2
        case "$BOX" in
            */build-iolog/*) echo "86run:     make 86box-iolog" >&2 ;;
            *)               echo "86run:     ninja -C tools/86box/build" >&2 ;;
        esac
        # ★`if` 로 쓴다.  `[[ … ]] && { … }` 로 두면 STRICT 가 «안» 켜져 있을 때 이 줄이
        # 1 을 반환하고, 그게 블록의 마지막 명령이라 `set -e` 가 스크립트를 통째로
        # 끝낸다 — 경고만 하려던 게이트가 오라클을 조용히 못 쓰게 만든다.  실측
        # 2026-08-25: 런처가 아무 말 없이 종료해 「86Box 가 안 뜬다」로 한참 헤맸다.
        if [[ -n "${OSA_86BOX_STRICT:-}" ]]; then
            echo "86run: refusing to run a stale oracle (OSA_86BOX_STRICT)" >&2; exit 1
        fi
    fi
fi

# ── Launch ─────────────────────────────────────────────────────────────
if [[ "$MODE" == interactive ]]; then
    # GUI window on the caller's DISPLAY; boots directly (GDBSTUB=OFF).  The
    # monitor console shares this TTY — ignore it, just drive the window.
    echo "86run: interactive — 86Box GUI (drive the window; Ctrl+End releases mouse)"
    exec env "${SNAP_ENV[@]}" "$BOX" -P "$CFG_DIR" -R "$ROMS" --noconfirm
else
    # Headless: a real virtual X (Xvfb) on a display WE own and pin — not
    # `xvfb-run -a`.  Owning the display number is what makes keyboard injection
    # possible (xdotool must target a known DISPLAY) and lets `stop` reap the
    # Xvfb; the old `xvfb-run -a` auto-allocated a display we couldn't target and
    # leaked one Xvfb per run.  (SDL_VIDEODRIVER=dummy is unusable here — the
    # dummy driver stalls 86Box's renderer init before the monitor thread starts.)
    rm -f "$FIFO"; mkfifo "$FIFO"
    # Persistent writer holder (detached) so the monitor console never hits EOF
    # after this launcher returns — mon() writes are transient.  Killed by `stop`.
    setsid bash -c "exec sleep infinity > '$FIFO'" </dev/null >/dev/null 2>&1 &
    echo $! > "$SESSION_DIR/holder.pid"
    # Pick a free display number.  A lock file whose OWNER IS GONE is free —
    # reclaim it instead of skipping it.
    #
    # ★WHY THIS RECLAIM EXISTS.  `stop` kills Xvfb with SIGKILL, so Xvfb never
    # runs its own cleanup and /tmp/.X<n>-lock survives the session.  That is one
    # leaked display per run, and the pool is 62 wide — which used to be a whole
    # session's worth of runs, but the per-case loop (tools/vga-case.sh) reaches
    # it in an afternoon.  When it is exhausted the failure is SILENT in the way
    # that matters: 86Box simply never starts, the caller sees "no frames", and
    # that reads as an emulation result rather than as a harness that ran out of
    # display numbers.  Measured: 62 stale locks, 0 live Xvfb.
    #
    # Only this pool is touched, never :0 — the user's real session lives there.
    DNUM=""
    for n in $(seq 99 160); do
        lock="/tmp/.X${n}-lock"
        if [[ -e "$lock" ]]; then
            owner=$(tr -d ' ' < "$lock" 2>/dev/null)
            # Live owner -> genuinely in use.  Anything else (dead pid, empty or
            # unreadable file) is a corpse; take the number back.
            [[ -n "$owner" ]] && kill -0 "$owner" 2>/dev/null && continue
            rm -f "$lock" "/tmp/.X11-unix/X${n}" 2>/dev/null || continue
        fi
        DNUM="$n"; break
    done
    [[ -n "$DNUM" ]] || { echo "86run: no free X display in :99..:160 (all 62 owned by live servers)" >&2; exit 1; }
    # No -auth: a throwaway local debug display, so xdotool connects with just
    # DISPLAY set.  This is the 86Box analogue of brun.sh's Bochs `nogui` axis.
    setsid Xvfb ":$DNUM" -screen 0 1280x1024x24 -nolisten tcp >/dev/null 2>&1 &
    echo $! > "$XVFB_PID_FILE"
    echo ":$DNUM" > "$DISPLAY_FILE"
    for _ in $(seq 1 100); do [[ -e "/tmp/.X${DNUM}-lock" ]] && break; sleep 0.05; done
    setsid env DISPLAY=":$DNUM" SDL_AUDIODRIVER=dummy "${SNAP_ENV[@]}" \
        "$BOX" -P "$CFG_DIR" -R "$ROMS" --noconfirm <"$FIFO" >"$STDOUT" 2>&1 &
    echo $! > "$PID_FILE"
    echo "86run: headless session '$NAME' pid $(cat "$PID_FILE") on DISPLAY :$DNUM (log $STDOUT)"
    echo "86run: boots to the guest in ~30-60s; then:"
    echo "86run:   tools/86run.sh {shot|vramdump <file>|key <keysym...>|stop} --name $NAME"
fi
