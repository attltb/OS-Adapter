#!/usr/bin/env bash
# tools/osa-tool.sh — where an outside program is on this computer.  The list and its rules = tools/tools.conf.
#
#   tools/osa-tool.sh                     everything: found where, or how to get it
#   Q=$(tools/osa-tool.sh qemu) || exit 2      its path (absolute); not there → how to get it on stderr, exit 1
#   Q=$(tools/osa-tool.sh qemu 11.1) || …      and not older than that — unless its variable names it: that one is the
#                                              caller's own choice (the benchmarks write down what they ran)
#   tools/osa-tool.sh --version qemu      its version line, for a run's record (qemu · dosbox · dosbox-x)
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
trim() { local s=$1; s=${s#"${s%%[![:space:]]*}"}; printf '%s' "${s%"${s##*[![:space:]]}"}"; }

load() {   # <name> → VAR INSIDE PLACES GET
    local n v i p g
    while IFS='|' read -r n v i p g; do
        [ "$(trim "$n")" = "$1" ] || continue
        VAR=$(trim "$v") INSIDE=$(trim "$i") PLACES=$(trim "$p") GET=$(trim "${g%$'\r'}"); return 0
    done < <(grep -v '^#' "$ROOT/tools/tools.conf")
    echo "osa-tool: no «$1» in tools/tools.conf" >&2; exit 2
}
local_value() (   # a KEY=VALUE of osa-paths.local.conf
    unset "$1"; [ -f "$ROOT/osa-paths.local.conf" ] && . "$ROOT/osa-paths.local.conf"; printf '%s' "${!1:-}"
)
good() { if [ -n "$INSIDE" ]; then [ -e "$1/$INSIDE" ]; else [ -d "$1" ] || [ -x "$1" ]; fi; }

find_tool() {   # → FOUND NAMED (1 = by its variable) WHY
    FOUND= NAMED=0 WHY=
    local own= p c
    if [ "$VAR" != - ]; then own=${!VAR:-}; [ -n "$own" ] || own=$(local_value "$VAR"); fi
    if [ -n "$own" ]; then
        own=${own/#\~\//$HOME/}
        case "$own" in /*|[A-Za-z]:*) ;; */*) [ -e "$ROOT/$own" ] && own=$ROOT/$own || own=$PWD/$own ;; *) own=$(type -P "$own" || echo "$own") ;; esac
        NAMED=1
        good "$own" && FOUND=$own || WHY="$VAR=$own: ${INSIDE:+no $INSIDE }not there"
        return
    fi
    set -f; local places=($PLACES); set +f
    for p in "${places[@]}"; do
        case "$p" in
        PATH:*) c=$(type -P "${p#PATH:}") && { FOUND=$c; return; }; continue ;;
        \~/*) p=$HOME/${p#\~/} ;;
        *) p=$ROOT/$p ;;
        esac
        while IFS= read -r c; do good "$c" && { FOUND=$c; return; }; done < <(compgen -G "$p" | sort -rV)
    done
}
version() {   # <path>
    case "$1" in
    /snap/bin/*) snap list "${1##*/}" 2>/dev/null | awk 'NR==2{print $2" rev "$3}' ;;
    *) "$1" --version 2>/dev/null | head -1 ;;
    esac
}

case "${1:-}" in
'')
    while IFS='|' read -r n _; do
        n=$(trim "$n"); [ -n "$n" ] || continue
        load "$n"; find_tool
        if [ -n "$FOUND" ]; then printf '%-13s %s%s\n' "$n" "$FOUND" "$([ $NAMED = 1 ] && echo "   ($VAR)")"
        else printf '%-13s —  %s\n' "$n" "${WHY:-$GET}"; fi
    done < <(grep -v '^#' "$ROOT/tools/tools.conf") ;;
--version) load "${2:?name}"; find_tool; [ -n "$FOUND" ] && version "$FOUND" ;;
-*) sed -n '2,/^set /{/^set /d;p}' "$0" >&2; exit 2 ;;
*)
    load "$1"; find_tool
    [ -n "$FOUND" ] || { echo "no $1 on this computer — ${WHY:-$GET$([ "$VAR" != - ] && echo "  (or $VAR=<path>)")}" >&2; exit 1; }
    if [ -n "${2:-}" ] && [ $NAMED = 0 ]; then
        v=$(version "$FOUND" | grep -oE '[0-9]+(\.[0-9]+)+' | head -1)
        [ "$(printf '%s\n' "$2" "${v:-0}" | sort -V | head -1)" = "$2" ] ||
            { echo "$1 here is ${v:-of unknown version} ($FOUND), $2 or newer is needed — $GET  (or $VAR=<path> to use it anyway)" >&2; exit 1; }
    fi
    printf '%s\n' "$FOUND" ;;
esac
