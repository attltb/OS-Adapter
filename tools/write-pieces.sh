#!/usr/bin/env bash
# tools/write-pieces.sh BOOTDIR — BOOTDIR/PIECES: each piece's content hash (DESIGN-SELF-UPDATE.md §나눠 받기 ·
# 구현 순서 2).  «NAME HASH» per line, the pieces of tools/pieces.conf.  What the install folder's boot/ holds, so the
# self-update knows which pieces it already has without hashing 600 MB.  Written by make-install-dir (→ the payload
# the installers copy) and make-release (after the release's VERSION is final); the swap brings boot.new's along.
# OSA_INSTALL_TOOL = the osa-install to use (default build/osa-install).
set -euo pipefail
cd "$(dirname "$0")/.."
B=${1:?usage: tools/write-pieces.sh BOOTDIR}
OI=${OSA_INSTALL_TOOL:-build/osa-install}
tmp=$B/PIECES.tmp
: > "$tmp"
while read -r name members; do
    case "$name" in ''|'#'*) continue ;; esac
    printf '%s %s\n' "$name" "$("$OI" piece-hash --dir "$B" $members)" >> "$tmp"
done < tools/pieces.conf
mv -f "$tmp" "$B/PIECES"
