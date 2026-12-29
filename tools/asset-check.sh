#!/bin/bash
# tools/asset-check.sh — keep debug assets and the prose about them in sync, both ways.
#
#   A. orphan assets     — a master/snapshot no .ini references any more
#   B. dangling refs     — a doc/note naming a master/snapshot/.ini that no longer exists
#
# Both come from one lifetime mismatch.  A repro asset lives days: you snapshot a bug,
# debug it, then delete the 835M master.  The .ini that gave it meaning is usually local
# scratch (of the repro .ini this project produced, none were ever committed), and the
# notes citing it live for months.  So assets outlive their .ini (A) and prose outlives
# its assets (B), and nothing reports either — that is how 17 orphaned snapshots and ~45
# dangling references accumulated before this existed.
#
# Run it after deleting a repro: B tells you exactly which prose just went stale.
#
# Nothing is deleted or rewritten.  For A, a master you plan to resume looks exactly like
# a dead one.  For B, a past-tense record ("verified with the gp150 snapshot") is
# legitimate history — do not rewrite it; mark it purged so a reader knows it is gone and
# this check stops flagging it:
#
#     `koumei-gp150.ini` (소실)        ← any of: (소실) (purged) (gone)
#
# Usage:
#   tools/asset-check.sh              # scan tracked *.md
#   tools/asset-check.sh DIR...       # also scan DIR (e.g. the agent memory notes, which
#                                     #   live outside the repo and rot the same way)
#   tools/asset-check.sh --quiet      # print nothing; exit 1 if anything is found
set -uo pipefail
cd "$(dirname "$0")/.."

QUIET=0
EXTRA=()
for a in "$@"; do
    case "$a" in
        --quiet) QUIET=1 ;;
        *) EXTRA+=("$a") ;;
    esac
done

found=0
say() { [ $QUIET -eq 0 ] && echo "$@"; return 0; }

# ---- A. orphan assets ------------------------------------------------------------------
# Every path any .ini mentions.  image=/initial_state= are the keys that reach an asset,
# but grep the whole file: a comment naming a master still counts as a reference.
# Over-counting keeps a live file, and a false "orphan" is the error that loses data.
refs=$(find experiments -name '*.ini' -exec cat {} + 2>/dev/null || true)

check_dir() {  # $1=dir  $2=label
    [ -d "$1" ] || return 0
    local hdr=0 f
    for f in "$1"/*; do
        [ -e "$f" ] || continue
        case "$refs" in *"$(basename "$f")"*) continue ;; esac
        [ $hdr -eq 0 ] && { say "$2:"; hdr=1; }
        found=$((found + 1))
        say "$(printf '  %-54s %s' "$f" "$(du -h "$f" | cut -f1)")"
    done
}

check_dir experiments/masters/installed "orphan masters/installed — no .ini boots these (hand-installed; ~30 min to redo)"
check_dir experiments/masters/fixtures  "orphan masters/fixtures — no .ini boots these (rebuildable: tools/build-*-fixture.sh)"
check_dir experiments/masters/repro     "orphan masters/repro — no .ini boots these (run-frozen; rebuild = replay the .ini's ORIGIN line)"
check_dir experiments/snapshots         "orphan snapshots — no .ini loads these"

# ---- B. dangling references ------------------------------------------------------------
# Scan our own tracked docs (git ls-files skips the vendor clones under docs/*-master/),
# plus any extra dirs passed in.
mapfile -t DOCS < <(git ls-files '*.md' 2>/dev/null)
for d in "${EXTRA[@]:-}"; do
    [ -n "$d" ] && [ -d "$d" ] && while IFS= read -r m; do DOCS+=("$m"); done < <(find "$d" -name '*.md')
done

dangling=$(
  for f in "${DOCS[@]}"; do
    [ -f "$f" ] || continue
    # File-level opt-out for a closed investigation whose assets were all purged.  Per-line
    # marking 19 mentions in one such doc is noise; one honest banner says the same thing:
    #   <!-- assets-purged: repro .ini/snapshots below are gone; see git log <sha> -->
    grep -q '<!-- *assets-purged' "$f" && continue
    # \b after the extension, or "fb.initialize" yields a bogus "fb.ini" hit.
    grep -noE '[A-Za-z0-9_-]+\.ini\b|[A-Za-z0-9_-]+-initial\.bin\b' "$f" 2>/dev/null | while IFS=: read -r line ref; do
        # Skip prose placeholders — these name a shape, not a file.  A leading '-' means
        # the match is a tail of "<name>-test.ini"-style prose, not a filename.
        # …and the tails of "<name>"-style templates in prose (experiments/<name>l-rm.ini
        # leaves "l-rm.ini").  Matching those generically costs real references, so the
        # known ones are listed instead.
        case "$ref" in
            -*) continue ;;
            foo.ini|config.ini|NAME.ini|x.ini|name.ini|test.ini|base.ini|BASE.ini|\
            l-rm.ini|rm.ini|NAME-initial.bin|foo-initial.bin) continue ;;
        esac
        # Skip lines already marked as purged — legitimate history, reader is warned.
        sed -n "${line}p" "$f" | grep -qE '\(소실\)|\(purged\)|\(gone\)' && continue
        # Search the whole tree, not just experiments/ top level: the testcpu .ini live
        # in experiments/ini/cpu/, and a top-level-only check calls them dangling — a
        # false positive is what makes a lint like this get ignored.
        find experiments -name "$ref" 2>/dev/null | grep -q . && continue
        printf '  %s:%s  %s\n' "$f" "$line" "$ref"
    done
  done | sort -u
)

if [ -n "$dangling" ]; then
    say "dangling refs — prose names an asset/.ini that does not exist:"
    say "$dangling"
    found=$((found + $(echo "$dangling" | wc -l)))
fi

# ---- verdict ---------------------------------------------------------------------------
if [ $QUIET -eq 1 ]; then
    [ $found -eq 0 ] || exit 1
    exit 0
fi
if [ $found -eq 0 ]; then
    echo "[asset-check] clean — assets and the prose about them agree"
else
    echo
    echo "[asset-check] $found item(s).  Nothing deleted or rewritten:"
    echo "  orphan asset  → rm it if you know it is dead, else leave it"
    echo "  dangling ref  → repoint it at the repro .ini (which carries an ORIGIN line to"
    echo "                  rebuild from), or mark the mention (소실) if it is history"
fi
