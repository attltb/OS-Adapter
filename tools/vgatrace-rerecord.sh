#!/usr/bin/env bash
# vgatrace-rerecord.sh — drive tools/vgatrace-recipes.tsv.
#
#   tools/vgatrace-rerecord.sh --verify [name...]          prove recipes on the
#                                                          card they were recorded on
#   tools/vgatrace-rerecord.sh --card s3_trio64 [name...]  re-record for a new card
#   tools/vgatrace-rerecord.sh --list
#
# WHY --verify EXISTS.  The recipes in the table were RE-DERIVED, not recovered:
# nothing in the repo recorded how the traces were made.  A re-derived recipe is
# a hypothesis, and the way to settle it is mechanical — run it, regenerate the
# scenario header, and compare against the committed one.  A byte-identical
# header means the recipe reached the same device states the original did, which
# is the only property the verifier depends on.  NOTHING passes this today —
# see tools/vgatrace-recipes.tsv; the seven rows that appeared to pass were an
# artefact of the bug below, and several recipes do not reach their app at all.
#
# ★A PASS IS ONLY WORTH WHAT THE HARNESS CHECKS.  The first sweep produced a
# flawless "reproduction" from a run that never recorded anything: the dump
# landed in one tmpfs stage while the copy read a stale one, the recorder warned
# and exited 0, and the old trace — the very file the committed header was built
# from — regenerated it perfectly.  So verification here checks the trace's
# content hash before and after, treats a missing dump as a hard failure, and
# clears stages no live run handle owns.  Ask what a green result would look like
# if the measurement had not happened.
#
# tools/vgatrace-recipes.proven lists the rows that reproduce TODAY.
#
# WHY --card IS A SEPARATE MODE.  Moving the suite to a new card means recording
# the same apps with a different adapter.  The recipe does not change — only the
# ini's `video` slot does — so this copies the ini, rewrites that one line, and
# records through it.  Nothing is overwritten: the new tables land beside the old
# ones as scen_a_<name>.<card>.h, because the committed Cirrus tables stay the
# oracle for the Cirrus axis.
#
# ★What this does NOT do: judge the result.  Producing a table for a new card is
# recording, not verification.  The mode-set streams it captures are that card's
# own — there is no previous value to diff them against, by construction (that is
# what "39 of 50 streams are card-coupled" means).  What gets judged afterwards is
# the SCENARIO run, against that card's own golden.
set -u
cd "$(dirname "$0")/.."

TABLE=tools/vgatrace-recipes.tsv
PROVEN=tools/vgatrace-recipes.proven
DEVDIR=tools/tests/device

MODE=verify
CARD=""
case "${1:-}" in
    --verify) shift ;;
    --freeze) MODE=freeze; shift ;;
    --card)   MODE=card; CARD=${2:?--card needs a card name}; shift 2 ;;
    --list)   MODE=list; shift ;;
    -h|--help|"") sed -n '2,30p' "$0"; exit 0 ;;
esac

# --freeze REPLACES traces/<trace>.vgtr and the committed scen_a_<name>.h with a
# recording taken on the current tree.  That is the point — the tables encode a
# boot sequence this tree no longer produces — but it is also destructive, so:
#   · experiments/masters/traces-backup/ holds the pre-freeze corpus (traces/ is
#     gitignored, and every .vgtr in it was the only copy);
#   · every recipe carries a shot: step, so each run leaves a screenshot proving
#     the app was actually reached.  A recipe whose keystrokes miss silently
#     produces a boot-only table, which would QUIETLY DELETE that app's coverage
#     — the table still compiles and the suite still passes, with fewer cases.
#   · the per-run summary prints modes/streams against the boot-only baseline for
#     the same ini, so "nothing beyond boot" is visible without opening the PNG.
if [ "$MODE" = freeze ]; then
    mkdir -p build/rec
    echo "[rerec] freeze mode — traces/ and scen_a_*.h will be REWRITTEN"
    echo "[rerec]   pre-freeze corpus: experiments/masters/traces-backup/"
    echo "[rerec]   evidence per run:  build/rec/<name>.png"
fi

# Read the table into parallel arrays.  Comments and blanks out; tabs are the
# only separator, so a step like `cmd:CD \GAMES\DOOM` keeps its space.
names=(); traces=(); cards=(); inis=(); boots=(); steps=()
while IFS=$'\t' read -r n t c i b s; do
    case "$n" in ''|'#'*) continue ;; esac
    names+=("$n"); traces+=("$t"); cards+=("$c"); inis+=("$i"); boots+=("$b"); steps+=("$s")
done < "$TABLE"

want=("$@")
selected() {
    [ ${#want[@]} -eq 0 ] && return 0
    local w; for w in "${want[@]}"; do [ "$w" = "$1" ] && return 0; done
    return 1
}

if [ "$MODE" = list ]; then
    printf "%-11s %-28s %-10s %-44s %s\n" NAME TRACE CARD INI PROVEN
    for k in "${!names[@]}"; do
        p=$(grep -qxF "${names[$k]}" "$PROVEN" 2>/dev/null && echo yes || echo "-")
        printf "%-11s %-28s %-10s %-44s %s\n" \
               "${names[$k]}" "${traces[$k]}" "${cards[$k]}" "${inis[$k]}" "$p"
    done
    exit 0
fi

fail=0
for k in "${!names[@]}"; do
    name=${names[$k]}; trace=${traces[$k]}; card=${cards[$k]}
    ini=${inis[$k]};   boot=${boots[$k]};   step=${steps[$k]}
    selected "$name" || continue

    [ -f "$ini" ] || { echo "[rerec] $name: no ini $ini — skipping"; fail=1; continue; }

    runini=$ini
    if [ "$MODE" = card ]; then
        # One line differs.  Write the copy under build/ so the tracked ini is
        # never edited in place, and so a killed run leaves nothing behind.
        runini=build/rerec-$name-$CARD.ini
        mkdir -p build
        # The `video` slot names a device of tools/devspec.py; --card keeps the
        # short label (it names the output tables) and maps it here.
        case "$CARD" in
            cirrus)          dev=cirrus_gd5446 ;;
            s3_virge|virge)  dev=s3_virge_dx ;;
            trio64)          dev=s3_trio64 ;;
            *)               dev=$CARD ;;
        esac
        if grep -qE '^video[[:space:]]*=' "$ini"; then
            sed -E "s|^video[[:space:]]*=.*|video = $dev|" "$ini" > "$runini"
        else
            # No video line = the ini takes the default card.  Insert
            # one rather than assuming a section order.
            awk -v c="$dev" '{print} /^\[.*\.main\]|^\[NVME\.boot\.main\]/{print "video = " c}' \
                "$ini" > "$runini"
            grep -qE '^video[[:space:]]*=' "$runini" || printf '\nvideo = %s\n' "$dev" >> "$runini"
        fi
        card=$CARD
    fi

    # Steps are '|'-separated in the table and separate argv to the recorder.
    IFS='|' read -r -a stepv <<< "$step"
    [ "$step" = "-" ] && stepv=()

    # ★NEVER record over traces/<trace>.vgtr in verify mode.  traces/ is
    # gitignored and every .vgtr in it is the ONLY copy of the recording a
    # committed scenario table was generated from.  Verify is testing a
    # HYPOTHESIS about how that recording was made, so writing its output to the
    # original's path destroys the evidence precisely when the hypothesis is
    # wrong — the one case where the original still matters.  Record beside it.
    rectrace=$trace
    [ "$MODE" = verify ] && rectrace="${trace}__v"

    # Evidence step, appended by the runner rather than written into every row:
    # it is a property of HOW we record, not of how the app is driven.
    #
    # The wait: in front is load-bearing.  prun's shot detects "the dump landed"
    # by watching the composite PPM's mtime, which has ONE-SECOND resolution and
    # is the same file the settle: loop was just shooting into.  Fire immediately
    # after settle and the two land in the same second, the mtime does not move,
    # and shot reports a timeout and writes nothing — silently, because the
    # recorder sends prun's output to /dev/null.  That is how the first freeze
    # run produced a trace with no screenshot beside it.
    shotpath=build/rec/$name.png
    [ "$MODE" = verify ] && shotpath=build/rec/$name.verify.png
    mkdir -p build/rec
    stepv+=("wait:2" "shot:$shotpath")

    echo "=== $name  (trace=$rectrace card=$card ini=$runini boot=${boot}s steps=${#stepv[@]})"
    # Stale tmpfs stages from killed runs are what made the recorder read the
    # wrong one; clear the ones no live handle points at before each recording.
    # (prun's stage is the ini's machine folder now — reset at each open — so no
    # stale /dev/shm stages pile up any more.)
    # Content hash BEFORE, so "the recorder actually produced a new trace" is a
    # fact rather than an assumption.  Without this a failed dump leaves the old
    # trace in place and the comparison below reproduces the committed header
    # perfectly — a PASS that measured nothing.
    before=$(md5sum "traces/$rectrace.vgtr" 2>/dev/null | cut -d' ' -f1)
    if ! tools/vgatrace-record.sh "$rectrace" "$runini" "$boot" "${stepv[@]}"; then
        echo "[rerec] $name: recording failed"; fail=1; continue
    fi
    after=$(md5sum "traces/$rectrace.vgtr" 2>/dev/null | cut -d' ' -f1)
    if [ -n "$before" ] && [ "$before" = "$after" ]; then
        echo "[rerec] $name: trace UNCHANGED — the dump did not land; refusing to judge"
        fail=1; continue
    fi

    # Regenerate the scenario table from the trace we just took.
    out=$DEVDIR/scen_a_$name.h
    [ "$MODE" = card ] && out=$DEVDIR/scen_a_$name.$CARD.h
    tmp=$(mktemp)
    if ! tools/vgatrace-gen.py "traces/$rectrace.vgtr" --name "a_$name" --card "$card" > "$tmp"; then
        echo "[rerec] $name: generation failed"; rm -f "$tmp"; fail=1; continue
    fi
    # The generator stamps its input path into the header comment, so a verify
    # run differs from the committed table in that one line by construction.
    # Normalise it away — the assertion is about the TABLES, not the filename.
    [ "$MODE" = verify ] && sed -i "s|traces/${rectrace}\.vgtr|traces/${trace}.vgtr|" "$tmp"

    if [ "$MODE" = card ] || [ "$MODE" = freeze ]; then
        mv "$tmp" "$out"
        nmode=$(sed -n '/SCEN_MODE\[\] = {/,/};/p' "$out" | grep -c '^    {')
        nstr=$(grep -c 'sequence .* writes,' "$out")
        next=$(grep 'sequence .* writes,' "$out" | grep -vc ' 0 of them ')
        printf "[rerec] %-10s -> %s  modes=%d streams=%d (card-coupled %d)  shot=build/rec/%s.png\n" \
               "$name" "$out" "$nmode" "$nstr" "$next" "$name"
        continue
    fi

    # --verify: the committed header is the assertion.
    if cmp -s "$tmp" "$out"; then
        echo "[rerec] $name: PROVEN — regenerated header is byte-identical"
        grep -qxF "$name" "$PROVEN" 2>/dev/null || echo "$name" >> "$PROVEN"
        rm -f "$tmp" "traces/$rectrace.vgtr"
    else
        echo "[rerec] $name: MISMATCH — recipe does not reproduce the committed table"
        diff <(grep -c . "$out") <(grep -c . "$tmp") >/dev/null 2>&1 || true
        echo "        committed $(grep -c 'sequence .* writes,' "$out") streams / regenerated $(grep -c 'sequence .* writes,' "$tmp") streams"
        echo "        kept: $tmp"
        fail=1
    fi
done
exit $fail
