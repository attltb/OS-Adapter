#!/usr/bin/env bash
# snap-autoload-test.sh — boot auto-load verification (vmm_main.c).
#
# vmm_main's boot auto-load resumes from the experiment's initial_state
# (/SNAPSHOT/SNAPINIT.BIN on the metapartition) BEFORE the guest runs.  That path
# now carries three behaviours worth a regression test: the .ini wiring that
# feeds it (DESIGN-86BOX-SNAPSHOT §M5), the "arm after the reset transient"
# rule (§D8), and — since 2026-08-09 — a REJECTED snapshot being fatal rather
# than a silent cold boot.  This drives it with a snapshot saved by THE CURRENT
# BUILD, so the inventory hashes match and the load actually succeeds:
#
#   prep   stage the metapartition, drop any stock SNAPINIT.BIN.
#   RUN 1  boot (cold), stamp a marker into high guest RAM, snapshot_save(0) —
#          writes /SNAPSHOT/SNAP000.BIN; then rename it to SNAPINIT.BIN.
#   RUN 2  re-boot the SAME image + META; the boot auto-load finds SNAPINIT.BIN
#          and resumes before the guest runs.  The check tick confirms the load
#          occurred, the RAM marker is back, and the guest is live — a real
#          restore, not a cold boot.
#
# ★META is a DIRECTORY handed in as META_MOUNT (2026-08-09; since 2026-11-13 the
#   test machine is a machine folder — tools/make-test-boot.sh).
#   The pivot VMM never opens a block device for META: meta_mount() takes the
#   path in $META_MOUNT, and its only fallback discovers a mount via /proc/mounts
#   — which needs a real /dev node, so an image-file backing degrades
#   (src/fs/meta.c:145-172).  This script predates that and passed no
#   META_MOUNT, so EVERY run had META unmounted: /SETUP.INI, /BOOT.INI,
#   /TOPOLOGY.INI and /ASSETS all failed, snapshot_save(0) returned
#   EFI_NOT_READY at its !meta_is_mounted() guard, and RUN 2's
#   snapshot_initial_present() answered FALSE — so the very path this file
#   claims to verify was never once exercised.  Staging (the same mcopy-to-tmpfs
#   prun.sh does) is what fixes it, and it also removes the mtools juggling:
#   promoting the snapshot is now a plain mv inside the staged tree.
#
# Runs as the normal user (/dev/kvm ACL grants access); no root / loop mounts.
# Headless via SDL dummy so no X window is needed.
#
# Exit code is the verdict — 0 only when RUN 2 reports [snap-autoload] PASS.
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1
ROOT=$(pwd)
STAGE=/tmp/snap-autoload-machine    # machine folder; the C: is $STAGE/disks/C.IMG
SRC=${SRC:-$ROOT/experiments/masters/installed/FD14FLP-installed.img}
export SDL_VIDEODRIVER=${SDL_VIDEODRIVER:-dummy}

cleanup() { rm -rf /tmp/snap-autoload-machine; }
trap cleanup EXIT

[ -f "$SRC" ] || { echo "missing source image $SRC"; exit 1; }
echo "== fresh machine folder + C: from $SRC =="
cleanup
tools/make-test-boot.sh "$STAGE" "$SRC" || exit 1

# Drop any stock SNAPINIT.BIN (baked for a different device set — it would be
# rejected, and rejection is now fatal) so RUN 1 cold-boots cleanly and RUN 2
# sees only our own, inventory-matching one.
rm -f "$STAGE/SNAPSHOT/SNAPINIT.BIN" && echo "  (no stock SNAPINIT.BIN in play)"

run_vmm() {   # $1.. = extra env assignments, then the run
    env META_MOUNT="$STAGE" OSA_POOL="$STAGE/disks" KVM_HOST_DISKS=none "$@" build/kvm-vmm 2>&1
}

echo
echo "== RUN 1: cold boot, stamp marker @14MB, snapshot_save(0) =="
run_vmm SELFTEST=snap-save0:12 KVM_RUN_SECS=16 | grep -iE "snap-save|RESULT"

echo "== promote the saved snapshot to the initial-state channel =="
if [ -f "$STAGE/SNAPSHOT/SNAP000.BIN" ]; then
    mv "$STAGE/SNAPSHOT/SNAP000.BIN" "$STAGE/SNAPSHOT/SNAPINIT.BIN"
    echo "  (renamed SNAP000.BIN -> SNAPINIT.BIN, $(stat -c %s "$STAGE/SNAPSHOT/SNAPINIT.BIN") B)"
else
    echo "  FAIL — RUN 1 saved no SNAP000.BIN (see the [snap-save] line above)"
    exit 1
fi

echo
echo "== RUN 2: SAME image + META — boot auto-load should resume via SNAPINIT =="
OUT2=$(run_vmm SELFTEST=snap-autoload:10 KVM_RUN_SECS=14)
echo "$OUT2" | grep -iE "snap-autoload|initial_state present|resumed from snapshot|FATAL|load failed|RESULT"

# Verdict: the check tick's own PASS line, nothing weaker.  A run that dies
# before the tick prints nothing at all, and that must not read as success.
#
# ★RUN 2's own "RESULT: INCOMPLETE" above is EXPECTED and not the verdict — that
#  line is the SeaBIOS cold-boot watchdog, and a resumed machine deliberately
#  never cold-boots SeaBIOS.  Keying the verdict on [snap-autoload] PASS is what
#  keeps the two apart.
#
# Teeth checked by negative control (2026-08-09): corrupting the staged
# SNAPINIT's guest_ram_mb makes RUN 2 print "[SNAP] Reject: guest_ram_mb 999
# (current 128)" → "[boot] FATAL" → exit 1, and no PASS line reaches here.
if grep -q "\[snap-autoload\] PASS" <<<"$OUT2"; then
    echo; echo "snap-autoload-test: PASS"; exit 0
fi
echo; echo "snap-autoload-test: FAIL"; exit 1
