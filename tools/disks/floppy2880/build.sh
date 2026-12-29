#!/usr/bin/env bash
set -euo pipefail
O=${1:?out.img}
dd if=/dev/zero of="$O" bs=512 count=5760 status=none
mkfs.fat -F12 -n EMPTY2880 "$O" >/dev/null
