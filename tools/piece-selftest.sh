#!/usr/bin/env bash
# tools/piece-selftest.sh — the pieces' content hash (DESIGN-SELF-UPDATE.md §나눠 받기 · 구현 순서 1), on this box.
#   · an independent shell implementation of the same text gives the same hash (the format is what the doc says)
#   · the same content with other mtimes · after a tar round trip → the same hash
#   · one byte · a rename · a symlink's target · a member absent ↔ present → a different hash
#   · tools/pieces.conf covers every top-level name of build/payload (EFI/ is the installers', not a release's)
#   · every piece of build/payload, timed
set -euo pipefail
cd "$(dirname "$0")/.."
OI=$(realpath build/osa-install)
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
fail() { echo "PIECETEST: FAIL — $*"; exit 1; }
ok() { echo "PIECETEST: ok — $*"; }
ph() { "$OI" piece-hash --dir "$@"; }
# the same text, by find/sort/sha512sum (C locale = byte order)
sh_hash() {    # sh_hash DIR MEMBER…
    local d=$1; shift
    ( cd "$d"
      for m in "$@"; do
          if [ -e "$m" ] || [ -L "$m" ]; then find "$m" ! -type d; else echo "- $m"; fi
      done | LC_ALL=C sort | while IFS= read -r p; do
          case "$p" in
          "- "*) printf '%s\n' "$p" ;;
          *) if [ -L "$p" ]; then printf 'L %s %s\n' "$p" "$(readlink "$p")"
             else printf 'F %s %s %s\n' "$p" "$(stat -c %s "$p")" "$(sha512sum "$p" | cut -d' ' -f1)"; fi ;;
          esac
      done ) | sha512sum | cut -d' ' -f1
}

# a small tree: files in folders, an empty folder, a symlink, a name with a space
mkdir -p "$W/a/D/sub" "$W/a/D/empty" "$W/a/E"
echo one > "$W/a/D/x.so"; echo two > "$W/a/D/sub/y z.bin"; printf 'three' > "$W/a/F"; ln -s x.so "$W/a/D/x.so.1"
head -c 300000 /dev/urandom > "$W/a/E/big"
H=$(ph "$W/a" D F E)
[ "$H" = "$(sh_hash "$W/a" D F E)" ] && ok "the shell's own implementation agrees" || fail "shell implementation differs"
[ "$(ph "$W/a" D F NOPE)" = "$(sh_hash "$W/a" D F NOPE)" ] && ok "… also with an absent member" || fail "absent member: shell differs"
[ "$(ph "$W/a" F E D)" = "$H" ] && ok "member order does not matter" || fail "member order"
cp -a "$W/a" "$W/b"; find "$W/b" -exec touch -h -d '2001-02-03 04:05' {} +
[ "$(ph "$W/b" D F E)" = "$H" ] && ok "other mtimes → same" || fail "mtimes changed the hash"
mkdir "$W/c"; tar -C "$W/a" -cf "$W/t.tar" F E D; tar -C "$W/c" -xf "$W/t.tar"
[ "$(ph "$W/c" D F E)" = "$H" ] && ok "tar round trip → same" || fail "tar round trip"
cp -a "$W/a" "$W/d"; printf 'threE' > "$W/d/F"
[ "$(ph "$W/d" D F E)" != "$H" ] && ok "one byte → different" || fail "one byte"
cp -a "$W/a" "$W/e"; mv "$W/e/D/sub/y z.bin" "$W/e/D/sub/y_z.bin"
[ "$(ph "$W/e" D F E)" != "$H" ] && ok "a rename → different" || fail "rename"
cp -a "$W/a" "$W/f"; ln -sfn "sub/y z.bin" "$W/f/D/x.so.1"
[ "$(ph "$W/f" D F E)" != "$H" ] && ok "a symlink's target → different" || fail "symlink target"
cp -a "$W/a" "$W/g"; rm -rf "$W/g/E"
[ "$(ph "$W/g" D F E)" != "$H" ] && [ "$(ph "$W/g" D F E)" = "$(ph "$W/g" D F E)" ] && ok "absent member → different (and stable)" || fail "absent"
ph "$W/a" ../x >/dev/null 2>&1 && fail "«../x» accepted" || ok "odd member refused"

# tools/pieces.conf ↔ build/payload
P=build/payload
declare -A seen=()
while read -r name members; do
    case "$name" in ''|'#'*) continue ;; esac
    for m in $members; do [ -z "${seen[$m]:-}" ] || fail "$m in two pieces"; seen[$m]=$name; done
done < tools/pieces.conf
for e in "$P"/*; do
    b=${e##*/}; case "$b" in EFI|PIECES) continue ;; esac
    [ -n "${seen[$b]:-}" ] || fail "build/payload/$b is in no piece (tools/pieces.conf)"
done
ok "tools/pieces.conf covers build/payload"
while read -r name members; do
    case "$name" in ''|'#'*) continue ;; esac
    t0=$(date +%s.%N); h=$(ph "$P" $members); t1=$(date +%s.%N)
    printf 'PIECETEST:      %-8s %6s MB  %.2f s  %s…\n' "$name" "$(cd "$P" && du -scm $members 2>/dev/null | tail -1 | cut -f1)" "$(echo "$t1 - $t0" | bc)" "${h:0:16}"
done < tools/pieces.conf
echo "PIECETEST: OK"
