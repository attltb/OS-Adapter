#!/bin/sh
# pivot-run.sh — headless self-test runner for the Linux+KVM pivot (kvm-vmm).
#
# This is the qrun-fidelity equivalent for the dev-box: the pivot is a native
# Linux process (no QEMU), so instead of qctl/COM2 it is driven by the built-in
# SELFTEST=<name>[:<secs>] selector (vmm_test.c §selftest) + the RESULT/marker
# lines it prints to stdout.  The
# runner builds the pivot + an ini-derived disk image (meta re-baked fresh),
# runs kvm-vmm headless, and judges the run on a marker.  Non-interactive — the
# interactive break/dump/poke debug channel (chk-cmd over COM2) is a separate,
# larger port (DEBUG-INFRA Linux re-tooling, §5.1) and is NOT what this drives.
#
# Usage:
#   tools/pivot-run.sh <config.ini> [selftest] [secs] [expect-marker]
#
#   config.ini      experiments/*.ini — drives the disk image + KVM_HOST_DISKS.
#   selftest        a SELFTEST name (exec, net, snap, picker, ...; an unknown
#                   name makes the VMM list them).  Empty / "-" = plain boot
#                   (no self-test), e.g. a boot-to-FreeDOS check.
#   secs (8)         when the self-test fires (SELFTEST=<name>:<secs>) + the run window.
#   expect-marker    extended-regex that MUST appear for PASS
#                    (default 'RESULT:[[:space:]]*PASS').  A 'RESULT: FAIL'
#                    line always forces FAIL.
#
# Examples:
#   tools/pivot-run.sh experiments/ini/freedos/installed-floppy.ini            # boot-to-FreeDOS
#   tools/pivot-run.sh experiments/ini/freedos/default.ini net 8
#   tools/pivot-run.sh experiments/x.ini snap-autoload 10 'resumed from snapshot'
#
# Exit: 0 = PASS, 1 = FAIL / marker absent, 2 = usage or build error.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
KVM_VMM=build/kvm-vmm

CONFIG=${1:-}
KNOB=${2:-}
SECS=${3:-8}
MARKER=${4:-'RESULT:[[:space:]]*PASS'}
[ "$KNOB" = "-" ] && KNOB=""

if [ -z "$CONFIG" ] || [ ! -f "$CONFIG" ]; then
    sed -n '2,30p' "$0"
    exit 2
fi
case "$SECS" in (*[!0-9]*|'') echo "[pivot-run] secs must be an integer, got '$SECS'"; exit 2;; esac

# 1. Build the pivot (fast when up to date).
make --no-print-directory pivot >/dev/null 2>&1 \
    || { echo "[pivot-run] pivot build FAILED — run 'make pivot' to see why"; exit 2; }

# 2. (Re)make the ini's machine folder fresh — settings re-seeded from $(CONFIG) and
#    any stale snapshot cleared (matches `make new` semantics).
MACH=$(make --no-print-directory print-machine-dir CONFIG="$CONFIG") || exit 2
make --no-print-directory machine-dir CONFIG="$CONFIG" >/dev/null 2>&1 \
    || { echo "[pivot-run] machine folder build FAILED — try 'make machine-dir CONFIG=$CONFIG'"; exit 2; }
STAGE=$(realpath "$MACH")
HOSTDISKS=$(tools/config.py kvm-host-disks "$CONFIG" 2>/dev/null)

# 2b. Hand the machine folder over in $META_MOUNT.
#
# ★REQUIRED, not an optimization.  The VMM never opens a block device for META:
#   meta_mount() takes the path in $META_MOUNT, and its only fallback discovers
#   a mount via /proc/mounts — which needs a real /dev node, so an image-file
#   backing degrades (src/fs/meta.c:145-172).  Without this the run comes up as
#   a DIFFERENT MACHINE, and quietly: no /SETUP.INI, no /BOOT.INI, no
#   /TOPOLOGY.INI (so the guest gets no C: at all) and no
#   /ASSETS (logo=0 mark=0).  SeaBIOS then has nothing to boot and the run
#   fails for a reason several steps away from the cause.
#   snap-autoload-test.sh had exactly this bug and was fixed 2026-08-09; this
#   runner was missed until 2026-08-23.  (Since 2026-11-13 META is the machine
#   folder itself — no loop device, no mount, no root.)
[ -f "$STAGE/SETUP.INI" ] || { echo "[pivot-run] machine folder $STAGE has no /SETUP.INI \
— the run would boot a degraded machine; refusing"; exit 2; }

# 3. Run headless.  The self-test fires at SECS; give the VM a margin past that,
#    and a hard outer timeout in case it wedges.
RUN_SECS=$((SECS + 6))
HARD=$((RUN_SECS + 20))
echo "[pivot-run] config=$CONFIG knob=${KNOB:-<plain boot>} secs=$SECS marker=/$MARKER/"
if [ -n "$KNOB" ]; then
    OUT=$(timeout "$HARD" env META_MOUNT="$STAGE" OSA_POOL="$STAGE/disks" KVM_HOST_DISKS="$HOSTDISKS" \
              KVM_RUN_SECS="$RUN_SECS" SELFTEST="$KNOB:$SECS" "$KVM_VMM" 2>&1)
else
    OUT=$(timeout "$HARD" env META_MOUNT="$STAGE" OSA_POOL="$STAGE/disks" KVM_HOST_DISKS="$HOSTDISKS" \
              KVM_RUN_SECS="$RUN_SECS" "$KVM_VMM" 2>&1)
fi

# 4. Judge.  Show the tail for context, then PASS/FAIL on the marker.
#    NOTE: the tail is context, not the log.  META mount, the C: image bind and
#    the volume enumeration all print in the first ~30 lines — if a run fails for
#    a reason that is not in the tail, re-run the `env ...` line above by hand
#    and keep all of $OUT.
printf '%s\n' "$OUT" | tail -25
echo "----------------------------------------------------------------"
if printf '%s\n' "$OUT" | grep -qiE 'RESULT:[[:space:]]*FAIL'; then
    echo "[pivot-run] FAIL  ($CONFIG ${KNOB:-boot}) — RESULT: FAIL"
    exit 1
fi
if printf '%s\n' "$OUT" | grep -qE "$MARKER"; then
    echo "[pivot-run] PASS  ($CONFIG ${KNOB:-boot})"
    exit 0
fi
echo "[pivot-run] FAIL  ($CONFIG ${KNOB:-boot}) — marker /$MARKER/ not found"
exit 1
