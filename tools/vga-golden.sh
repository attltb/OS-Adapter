#!/usr/bin/env bash
# vga-golden.sh — freeze the oracle's answers, then check ours against them.
#
#   tools/vga-golden.sh save  vgacase vgamset ...   # 86Box 결과를 골든으로 동결
#   tools/vga-golden.sh check vgacase vgamset ...   # 우리 축을 골든과 대조
#   tools/vga-golden.sh list
#
# WHY.  Every comparison so far ran BOTH axes, so a one-line change cost two
# emulator boots.  The oracle does not change when we edit our renderer, so
# running it again teaches nothing — freezing it halves the loop:
#
#     tools/prun.sh start experiments/ini/video/vgacase.ini   # 우리 축만
#     tools/read-guest-report.sh <img> > build/verify/vgacase.ours.txt
#     tools/vga-golden.sh check vgacase
#
# The second thing it buys is more important than speed: a stored golden tells
# "this differs" apart from "this started differing today".  Without it every
# run reports the same standing differences and a new regression hides among
# them.
#
# The golden is COMMITTED.  It is a few KB of text, it is the reference the work
# is measured against, and a reference that lives only in build/ is one `make
# clean` from being silently re-derived from whatever the tree happens to be.
#
# Re-freeze ONLY when the scenario itself changed (new rows, renamed cases).
# Re-freezing because our axis moved would make the golden follow the bug.
set -u
cd "$(dirname "$0")/.."

GOLD=experiments/golden/vga
# The device under test.  `check` refuses any report older than this file.
VMM=build/kvm-vmm
mkdir -p "$GOLD"

if [ $# -lt 1 ]; then
    echo "usage: vga-golden.sh save|check|list [scenario...]" >&2
    exit 1
fi
cmd=$1
shift

case "$cmd" in
list)
    ls -la "$GOLD"/*.txt 2>/dev/null | awk '{print "  "$9"  "$5" bytes  "$6" "$7}' ||
        echo "  (골든 없음)"
    exit 0
    ;;

save)
    [ $# -gt 0 ] || { echo "save: 시나리오 이름이 필요하다" >&2; exit 1; }
    for n in "$@"; do
        src=build/verify/$n.86box.txt
        if [ ! -s "$src" ]; then
            echo "  $n: 오라클 결과 없음 ($src) — 먼저 verify-vga.sh 를 돌린다"
            continue
        fi
        cp "$src" "$GOLD/$n.txt"
        echo "  $n <- $(wc -l < "$GOLD/$n.txt") 행 동결"
    done
    ;;

check)
    [ $# -gt 0 ] || set -- $(ls "$GOLD"/*.txt 2>/dev/null | sed 's|.*/||;s|\.txt$||')
    rc=0
    for n in "$@"; do
        g=$GOLD/$n.txt
        o=build/verify/$n.ours.txt
        [ -s "$g" ] || { echo "$n: 골든 없음"; rc=1; continue; }
        [ -s "$o" ] || { echo "$n: 우리 축 결과 없음 ($o)"; rc=1; continue; }
        # ★STALENESS GUARD — a report older than the emulator cannot describe it.
        #
        # This is the second half of the fix in verify-vga.sh (the first is to
        # delete the report when a run fails).  It is the more general half: it
        # catches a stale report whatever produced it — a failed build, an
        # interrupted sweep, a `make clean` that took the binary but not
        # build/verify — because it compares the ARTIFACT against the thing it
        # claims to be a measurement OF.
        #
        # MEASURED 2026-08-02: vgacase.com had overflowed its 64 KB DGROUP since
        # 07-30 (`4830a7b`), so the axis had not run for three days while this
        # command kept printing the 07-29 numbers as a verdict — and I used that
        # output as evidence in a before/after comparison.  A number with no run
        # behind it is worse than no number.
        if [ -f "$VMM" ] && [ "$VMM" -nt "$o" ]; then
            echo "$n: ★우리 축 결과가 낡음 — $o 가 $VMM 보다 오래됐다 (그 빌드로 실행된 적 없음).  tools/verify-vga.sh --ours $n 부터."
            rc=1; continue
        fi
        # ONE comparison engine, in vga-golden-fields.py.  The shell used to
        # diff whole lines and count them, and that disagreed with the field
        # breakdown two ways: it double-counted a row whose continuation line
        # also differs (vgatrans read 10 where 5 rows differ), and it judged
        # `over=` — a field 86Box computes and never displays, so holding our
        # device to it would mirror the emulator instead of the hardware.  Two
        # engines that can disagree about whether a run passed is one too many.
        t=$(wc -l < "$g")
        if out=$(tools/vga-golden-fields.py "$g" "$o"); then
            echo "$n: $t 행 — $(printf '%s\n' "$out" | head -1)"
        else
            echo "$n: $t 행 — $(printf '%s\n' "$out" | head -1)"
            printf '%s\n' "$out" | tail -n +2 | sed 's/^/    /'
            rc=1
        fi
    done
    exit $rc
    ;;

*)
    echo "unknown: $cmd" >&2; exit 1
    ;;
esac
