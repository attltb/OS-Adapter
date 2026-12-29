#!/usr/bin/env bash
# verify-vga.sh — run one scenario binary on BOTH axes and diff the CRC column.
#
#   tools/verify-vga.sh srfeat
#   tools/verify-vga.sh vgacase vgamset srfeat ...
#
# This is the step the whole verifier exists for.  Our own CRCs prove nothing on
# their own; the question is always "does 86Box, on the same binary, produce the
# same number".  Everything upstream — recorder, coverage, generator — is only
# there to decide WHICH scenarios get asked that question.
#
# Both axes print the report to the guest's text screen (86Box has no 0xE9
# console), so the comparison reads it back with OCR-free means: our side from
# the serial log, 86Box's from a screenshot the caller eyeballs.  The CRCs are
# also in our log, so the machine-checkable half is done here and the oracle
# side is left as a saved screenshot with its path printed.
set -u
cd "$(dirname "$0")/.."


# ── completion detection ─────────────────────────────────────────────────────
# A run is done when it SAYS so, or when the screen stops changing.
#
# The marker alone is not enough.  A probe that holds a frame for inspection
# never prints one, and if it holds a GRAPHICS frame there is no text on the
# oracle's screen to decode either — so both axes used to sit out the whole
# polling ceiling (200s ours, ~360s the oracle) after the guest had long
# finished.  That wait, not the emulation, was the slowest part of the loop.
#
# "The screen stopped changing" is mode-agnostic and needs nothing from the
# guest: shoot twice, compare bytes.  Screenshots of a static frame are
# byte-identical (the scenarios freeze cursor and character blink for exactly
# this reason), so a settled screen is a reliable end-of-run.
#
# The cost of that, on the ORACLE axis which has no marker to wait for: a
# scenario that COMPUTES for a while without printing looks finished.  Measured —
# a temporary per-4KB CRC probe added to vgafuzz (a bit-loop over 32 KB, in the
# guest, three times) held the screen still past the floor, the VM was stopped
# mid-scenario, and VGAREP.TXT was never flushed: the oracle came back with ZERO
# rows while our axis had 502.  So keep in-guest instrumentation cheap, or make it
# print as it goes; a silent guest is indistinguishable from a finished one here.
#
#   $1 = shot command prefix, $2 = destination png, $3 = optional marker file
#        (a log to grep for "] end"; empty to rely on settling alone)
wait_settled() {
    local shoot="$1" dst="$2" marker="${3:-}"
    local prev="" cur="" same=0 i
    # A POST screen sits still for seconds, so settling is not accepted before
    # the guest has plausibly reached the scenario.  The marker, when there is
    # one, is trusted immediately — it can only come from the scenario itself.
    local floor=8
    # 45 rounds (135s) was enough until vgacase gained a 1024x768 mode: a settle
    # plus two captures at 3x the pixels pushed the run past the ceiling, the
    # harness stopped the VM mid-scenario, and VGAREP.TXT was never written —
    # our axis came back with ZERO rows while the oracle returned 94.  That
    # reads exactly like a hang and is not one, so give the marker path room.
    # The cost is only paid by a run that really is stuck.
    # Rounds, not seconds, and overridable: a scenario's run time is a property
    # of the scenario, and one of them (vgafuzz, 500 cases) legitimately runs
    # longer than the default ceiling on the SLOW axis — 86Box emulates every
    # mode set the fuzz makes.  Being cut off there is indistinguishable from a
    # hang, because the report is written to guest disk and a killed VM never
    # flushes it (that is how a full 94-row oracle once met a zero-row ours).
    # The default stays low so a genuinely stuck run is still caught quickly.
    for i in $(seq 1 "${VERIFY_ROUNDS:-120}"); do
        if [ -n "$marker" ]; then
            # A run that reports its own end is authoritative: WAIT for it and
            # do not settle-guess.  A scenario goes quiet mid-run all the time
            # (a long fill, a held graphics frame between steps), and taking
            # that for completion cut vgatrans off before it printed anything —
            # the table came back with zero rows from our axis.
            grep -qa "\] end" "$marker" 2>/dev/null && return 0
            sleep 3
            continue
        fi
        # ★The shot command must be allowed to FAIL, and failing must end the
        # wait.  86run.sh drives 86Box through a FIFO, and a FIFO write blocks
        # forever with no reader — so when the oracle dies mid-run the poll used
        # to hang inside the very call that was supposed to detect it.  Measured:
        # 62 minutes in one `86run.sh shot` after 86Box had exited, with our own
        # axis already finished.  86run.sh now bounds the write and reports a
        # dead VM; honour that instead of polling a corpse.
        if ! $shoot "$dst" >/dev/null 2>&1; then
            echo "[verify]   oracle stopped responding — abandoning the wait" >&2
            return 1
        fi
        cur=$(md5sum "$dst" 2>/dev/null | cut -d' ' -f1)
        if [ -n "$cur" ] && [ "$cur" = "$prev" ]; then
            same=$((same + 1))
            [ $same -ge 2 ] && [ $i -ge $floor ] && return 0
        else
            same=0
        fi
        prev="$cur"
        sleep 3
    done
    return 1
}

OUT=build/verify
mkdir -p "$OUT"

# Exit status.  A scenario that could not run must make the SWEEP fail too —
# a caller that only looks at $? would otherwise treat a dead axis as a pass.
rc=0

# --ours: run OUR axis only and stop.  This is the loop's DEFAULT mode per the
# design doc (「골든 대조」) — the oracle does not change when we edit a
# renderer, so re-running it teaches nothing and costs 20 of the 25 minutes.
# Follow with `tools/vga-golden.sh check <name>`.
OURS_ONLY=0
case "${1:-}" in --ours) OURS_ONLY=1; shift ;; esac

for name in "$@"; do
    ini=experiments/ini/video/$name.ini
    [ -f "$ini" ] || { echo "[verify] no ini for $name"; continue; }

    # The oracle's flat disk, named after the ini's FIXTURE and never after the
    # scenario: build-86box-disk.sh names its output `86box-<basename master>`,
    # and vgafuzz-trio64.ini boots build/fixtures/installed-vgafuzz.img — so a
    # name derived from the scenario ("installed-vgafuzz-trio64") does not exist
    # and the `ls` fallback silently picks whichever 86box image is newest.  A
    # FUNCTION, not a variable, because 86run.sh creates this file DURING the run:
    # resolving once up front tests -f on a path that is not there yet.
    orc_img() {
        local p
        local fixture; fixture=$(awk -F= '/^[[:space:]]*image[[:space:]]*=/ {
            gsub(/^[[:space:]]+|[[:space:]]+$/,"",$2); print $2; exit }' "$ini")
        p="build/86box-$(basename "${fixture%.img}").img"
        [ -f "$p" ] || p=$(ls -t build/86box-installed-*.img 2>/dev/null | head -1)
        printf '%s' "$p"
    }

    echo "=== $name : our axis"
    tools/prun.sh stop >/dev/null 2>&1
    sleep 2
    # The end marker is grepped out of a log file that OUTLIVES the run, so the
    # previous scenario's "] end" is still sitting in it when this one starts.
    # Clear it first, or a run that never starts looks like one that finished
    # instantly: a Watcom error in a scenario source made `prun start` fail, the
    # stale marker matched on the first poll, and the sweep sailed on to extract
    # a report the guest had never written — our axis came back with ZERO rows
    # while the oracle returned 108.  That reads like a device catastrophe and is
    # a compile error.
    : > /tmp/osa-run/default/log 2>/dev/null || true
    # And FAIL LOUDLY when the launch itself fails.  The status was discarded
    # here, which is what let a build error become a silent empty result.
    if ! tools/prun.sh start "$ini"; then
        # ★AND DESTROY THE PREVIOUS REPORT.  Skipping used to leave
        # $OUT/$name.ours.txt untouched, and vga-golden.sh check reads whatever
        # non-empty file it finds there — so a scenario that CANNOT BUILD kept
        # printing a verdict from the last build that could.
        #
        # MEASURED 2026-08-02: vgacase.com has overflowed its 64 KB DGROUP since
        # the catalog merge on 07-30 (`4830a7b`, classes 85->95 / modes 27->40),
        # so the axis had not run for three days — and every check in between
        # reported the 07-29 numbers, including a before/after comparison that
        # "proved" a change did not affect it.  It was the same stale file twice.
        # A dead axis must read as dead, never as a pass.
        rm -f "$OUT/$name.ours.txt" "$OUT/$name.ours.png"
        echo "[verify] $name: our axis failed to start — REPORT INVALIDATED (build error?)"
        rc=1
        continue
    fi
    # Wait for the run to SAY it is done instead of sleeping a fixed 150s.  The
    # scenarios take seconds; the old blind wait was ~95% idle and it dominated
    # every sweep (8 apps x 2 axes x 150s = 40 minutes of nothing).
    wait_settled "tools/prun.sh shot" "$OUT/$name.ours.png" /tmp/osa-run/default/log
    tools/prun.sh shot "$OUT/$name.ours.png" >/dev/null 2>&1
    # BOTH axes read the report out of the guest's DISK, from the file the
    # scenario wrote (VGAREP.TXT, vga_rep.h).  One channel, same on both sides.
    #
    # Our axis used to scrape the serial log instead, and that channel kept
    # breaking in ways that looked like emulation bugs: the host writes several
    # log streams into the same file ([ut], [present], …) and they splice
    # themselves into the middle of a guest line, so the extractor had to guess
    # where the guest's text ended.  It guessed wrong twice — once dropping the
    # CRC column entirely, once swallowing "rb=1E5F" into a row LABEL and
    # wrecking the alignment.  The disk file has none of that.
    ourimg=$(make --no-print-directory print-c-img CONFIG="$ini" 2>/dev/null)
    tools/read-guest-report.sh "$ourimg" > "$OUT/$name.ours.txt" 2>/dev/null
    tools/prun.sh stop >/dev/null 2>&1

    if [ "$OURS_ONLY" = 1 ]; then
        echo "[verify] $name -> $OUT/$name.ours.txt ($(wc -l < "$OUT/$name.ours.txt") 행, 우리 축만)"
        continue
    fi

    echo "=== $name : 86Box oracle"
    tools/86run.sh stop >/dev/null 2>&1
    sleep 2
    tools/86run.sh --config "$ini" --headless >/dev/null 2>&1
    # The oracle has no log, so poll its SCREEN: shoot, decode, look for the end
    # marker.  Same idea as our axis — finish when it is finished.
    # The oracle has no log at all, so it settles or it times out.  Its shot
    # command writes into its own screenshots directory; copy the newest out to
    # a stable path each round so the byte comparison has something to compare.
    # Returns non-zero when the oracle is gone.  It used to end in `cp`, so the
    # function's status described the copy and the caller could never learn that
    # 86Box had died — which is half of why the poll could spin forever.
    orc_shot() {
        tools/86run.sh shot x >/dev/null 2>&1 || return 1
        sleep 2
        local last; last=$(ls -t build/86session/default/vm/screenshots/*.png 2>/dev/null | head -1)
        [ -n "$last" ] || return 1
        cp "$last" "$1"
    }

    # ★THE ORACLE GETS A REAL END MARKER, not a settle guess.
    #
    # Settle-guessing the oracle is unsound and cost a whole 25-minute run to
    # learn: 86Box boots to a BLACK screen, a black screen hashes identically to
    # the next black screen, so `same >= 2` fired at the floor (8 rounds ≈ 60 s)
    # and the VM was stopped while the guest was still in FreeDOS's boot.  The
    # symptom is not a timeout — it is a 0-byte VGAREP.TXT and an all-black
    # screenshot, which read as "the oracle drew nothing" rather than "we killed
    # it".  The same trap catches any long scenario that holds one frame.
    #
    # The marker is the guest's own report FILE, on the disk this function is
    # about to read: DOS writes the directory entry's size at CLOSE, and the
    # close is the scenario's last statement (vga_rep.h).  Size 0 -> still
    # running; non-zero -> the guest finished and flushed.  Same channel the
    # table is built from, so the marker cannot disagree with the data.
    orc_report_size() {
        local img; img=$(orc_img)
        [ -f "$img" ] || return 1
        local off; off=$(sfdisk -d "$img" 2>/dev/null |
            awk '/start=/{ s = $4; gsub(",","",s); if (s+0 > m) m = s+0 } END{ print (m+0) * 512 }')
        [ "${off:-0}" -gt 0 ] || return 1
        MTOOLS_SKIP_CHECK=1 mdir -i "$img"@@"$off" ::/ 2>/dev/null |
            awk '/^VGAREP/ { print $3+0; found=1 } END{ if (!found) print -1 }'
    }
    orc_wait() {
        local i sz
        for i in $(seq 1 "${VERIFY_ORACLE_ROUNDS:-400}"); do
            orc_shot "$OUT/$name.86box.png" >/dev/null 2>&1 ||
                { echo "[verify]   oracle stopped responding — abandoning the wait" >&2; return 1; }
            sz=$(orc_report_size)
            [ "${sz:-0}" -gt 0 ] && return 0
            sleep 3
        done
        echo "[verify]   oracle never closed its report — treating as unfinished" >&2
        return 1
    }
    orc_wait
    shot=$(ls -t build/86session/default/vm/screenshots/*.png 2>/dev/null | head -1)
    [ -n "$shot" ] && cp "$shot" "$OUT/$name.86box.png"
    # The report the table is built from comes out of the guest's DISK, not its
    # screen: the scenario writes VGAREP.TXT (vga_rep.h) and it is still there
    # after the run.  A screen can wrap, scroll, or be photographed early — this
    # cannot.  The screenshot stays as the thing a human looks at.
    tools/86run.sh stop >/dev/null 2>&1
    sleep 2
    tools/read-guest-report.sh "$(orc_img)" > "$OUT/$name.86box.txt" 2>/dev/null
    tools/86run.sh stop >/dev/null 2>&1

    echo "[verify] $name -> $OUT/$name.{ours.txt,ours.png,86box.png}"
done

exit $rc
