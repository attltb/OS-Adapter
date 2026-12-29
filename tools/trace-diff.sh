#!/usr/bin/env bash
# tools/trace-diff.sh — normalize + diff device trace lines between our
# emulator and Bochs.
#
# For L0/L1 verification, every
# instrumented device emits lines of the shape
#
#   [DEV] <action> <key>=<val> [<key2>=<val2> ...]
#
# on both axes.  Our emulator writes them directly via
# debug_printf(DBG_CLS_<DEV>, ...), so they land in host.log with no
# prefix.  Bochs writes them via BX_INFO(("[DEV] ..."));, so they land
# in bochs.log with a `<cycles>{letter}[<MODULE> ] ` prefix added by
# Bochs's logger.  This script strips the Bochs prefix and diffs the
# two filtered streams.
#
# Usage:
#   tools/trace-diff.sh <class> <our_host.log> <bochs.log>
#
# <class> is the bracket-tag prefix we filter on (e.g. PIT, PIC, CMO).
# Exits 0 on match, non-zero on diff.

set -euo pipefail

FROM_TEST=""
while [[ $# -gt 0 && "$1" == --* ]]; do
    case "$1" in
        --from-test) FROM_TEST="$2"; shift 2 ;;
        *) echo "trace-diff: unknown option: $1" >&2; exit 2 ;;
    esac
done

if [[ $# -ne 3 ]]; then
    echo "usage: $0 [--from-test <test_name>] <class> <our_host.log> <bochs.log>" >&2
    echo "  --from-test <name>: start comparison at the first line after" >&2
    echo "                      '[TEST BEGIN] <name>'.  Drops POST-era trace" >&2
    echo "                      whose divergence between axes is BIOS-scope" >&2
    echo "                      (SeaBIOS vs Bochs BIOS) rather than device-scope." >&2
    exit 2
fi

CLASS="$1"
OUR_LOG="$2"
BX_LOG="$3"

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT

# Normalize model-specific counter observation lines whose hex value
# is inherently model-dependent.  The *presence* of the line (i.e.,
# the event happened) is what we verify; the exact hex value is left
# to per-device memory files (e.g. project_pit_counter_read_model).
normalize() {
    # Drop model-specific values.  PIT: latch value is reload minus
    # elapsed-decrement, which differs between our TSC-continuous and
    # Bochs's CLK-scheduled models.  (CR stripping is done upstream.)
    sed -E 's/^(\[PIT\] latch ch=0 val=)0x[0-9A-Fa-f]+/\1<model-specific>/'
}

# Drop trace lines that are naturally ordered-off in 3-way because the
# *cause* (an external event rather than a guest-driven port write) does
# not arrive with identical timing on both sides — e.g., BIOS timer-tick
# IRQ0 delivery cadence.  The associated port writes from the guest code
# remain; only the IRQ-driven OCW2 EOI ack path is dropped.  The device
# rows these lines attest to are verified by dedicated cadence tests,
# not by this 3-way line-by-line diff.
async_noise() {
    grep -v -E '^\[PIC\] (master|slave) OCW2 EOI_nonspecific'
}

# Optionally scope compare to lines after a specific test's BEGIN marker.
# Useful when POST emits device activity that, under different BIOSes
# (SeaBIOS on our side vs Bochs BIOS on the Bochs side), naturally
# differs in count/ordering — BIOS-scope divergence, not a device bug.
scope_from_test() {
    if [[ -z "$FROM_TEST" ]]; then cat; return; fi
    awk -v m="\\[TEST BEGIN\\] $FROM_TEST" '
        $0 ~ m { seen=1 }
        seen'
}

# Our side: filter + normalize.  Lines must start with `[CLASS] `:
# interleaved guest output (e.g. a checkpoint beacon mid-print followed
# by an ISR's trace spliced onto the same line like `[CHK] uefi[PIC]
# …`) is produced by the guest's per-char IO; an unanchored grep would
# match those and garble the diff.  The event itself is still in the
# log, just visible on a different line — if the test needs strict
# accounting it should drain those via a per-line counter instead of
# the trace diff.
tr -d '\r' < "$OUR_LOG" | scope_from_test \
    | grep -E "^\[${CLASS}\] " | normalize | async_noise \
    > "$TMPDIR/ours" || true

# Bochs side: prefix is `<cycles>{d|i|e|p|w}[<module>] ` (module right-
# padded to 7 chars).  Strip it, filter, normalize.
sed -E 's/^[0-9]+[dipew]\[[^]]+\] //' "$BX_LOG" | scope_from_test \
    | grep -E "^\[${CLASS}\] " | normalize | async_noise \
    > "$TMPDIR/bochs" || true

OUR_COUNT=$(wc -l < "$TMPDIR/ours")
BX_COUNT=$(wc -l < "$TMPDIR/bochs")

echo "class=$CLASS  ours=$OUR_COUNT  bochs=$BX_COUNT"

if ! diff -u "$TMPDIR/ours" "$TMPDIR/bochs"; then
    echo "trace-diff: MISMATCH" >&2
    exit 1
fi

echo "trace-diff: MATCH"
