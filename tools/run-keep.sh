#!/usr/bin/env bash
# tools/run-keep.sh — keep the previous run of an ini before `make new` resets it (§run-keep).
#
# Usage:  tools/run-keep.sh <machine-dir> <config.ini>
#
# `make new` (no KEEP) remakes the run's machine folder and resets its library
# overlays at open (Makefile §KEEP) — so a run the user drove to a bug and
# snapshotted was gone the moment the next `make new` of the same ini started.
# This runs first:
#
#   - the folder has SNAPSHOT/*.SNP (a snapshot the user saved) → the folder
#     (settings · CMOS · snapshots · disks/ — the C: the snapshot belongs to), its
#     library overlays (<run>.lib) and its log are MOVED (rename, no copy) to
#     build/run/kept/<key>-<when>/ (run/ · run.lib/ · run.log), where
#     tools/make-repro.sh can turn them into a repro (the command is printed).
#     The newest KEEP_MAX (5) are kept.
#   - no snapshot → nothing; `make new` resets as before.
#
# Only an in-app snapshot triggers it: SNAPINIT.BIN (baked initial state) and the
# debug ones (SNAPDBG / FZnn) are not the user's.
set -euo pipefail
DIR=${1%/} INI=$2
KEEP_MAX=${KEEP_MAX:-5}
[ -d "$DIR" ] || exit 0
cd "$(dirname "$0")/.."

snaps=$(ls -1 "$DIR"/SNAPSHOT 2>/dev/null | grep -iE '\.SNP$' | grep -viE '^HIBERNATE\.SNP$' || true)
[ -n "$snaps" ] || exit 0

key=$(realpath --relative-to=build/run "$DIR" | tr / -)
when=$(date -r "$DIR/SNAPSHOT" +%Y%m%d-%H%M%S)
dst=build/run/kept/$key-$when
mkdir -p "$dst"
mv "$DIR" "$dst/run"
[ -d "$DIR.lib" ] && mv "$DIR.lib" "$dst/run.lib"
[ -f "$DIR.log" ] && mv "$DIR.log" "$dst/run.log"
printf '%s\n' "$INI" > "$dst/ini"
echo "[run-keep] 이전 판에 스냅샷 $(echo "$snaps" | wc -l) 개 → $dst 로 옮김 (지우지 않음)"
echo "[run-keep]   repro 로:  tools/make-repro.sh --run $dst/run --from $INI --name <이름>"

# newest KEEP_MAX survive
ls -1d build/run/kept/*/ 2>/dev/null | while read -r d; do
    echo "$(stat -c %Y "$d/run" 2>/dev/null || echo 0) $d"
done | sort -rn | tail -n +$((KEEP_MAX + 1)) | while read -r _ d; do
    echo "[run-keep] 오래된 보존 판 지움: $d"
    rm -rf "$d"
done
