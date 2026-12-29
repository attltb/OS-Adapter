#!/usr/bin/env bash
# tools/wine-osa-install.sh ARGS… — build/win/osa-install.exe under wine, its arguments (and the test variables) with
# this Linux's paths as Windows ones: /a/b = Z:/a/b.  For tools/import-selftest.sh (WINE=1) · win-place-selftest.sh.
set -euo pipefail
export WINEDEBUG=${WINEDEBUG:--all} WINEPREFIX=${WINEPREFIX:-$(dirname "$(realpath "$0")")/../build/wine-test}
export DISPLAY=                                            # no windows
[ -d "$WINEPREFIX" ] || wine reg add 'HKCU\Software\Wine\WineDbg' /v ShowCrashDialog /t REG_DWORD /d 0 /f >/dev/null 2>&1
w() { case "$1" in /*) printf 'Z:%s' "$1" ;; *) printf '%s' "$1" ;; esac; }
a=(); for x in "$@"; do a+=("$(w "$x")"); done
[ -z "${OSA_IMPORT_ROOT:-}" ] || export OSA_IMPORT_ROOT="$(w "$OSA_IMPORT_ROOT")"
wine "$(dirname "$(realpath "$0")")/../build/win/osa-install.exe" ${a[@]+"${a[@]}"} | tr -d '\r'
