#!/usr/bin/env bash
# tools/update-test-key.sh CMD… — run a self-update test on a computer without the release keys: a throw-away ed25519 key, and
# an osa-install that trusts it (OSA_RELEASE_KEYS · OSA_INSTALL_TOOL).  Nothing made here is ever shipped.
set -euo pipefail
cd "$(dirname "$0")/.."
D=$(mktemp -d); trap 'rm -rf "$D"' EXIT
openssl genpkey -algorithm ed25519 -out "$D/update-ed25519.key" 2>/dev/null
PK=$(openssl pkey -in "$D/update-ed25519.key" -pubout -outform DER | tail -c 32 | od -An -tx1 | tr -d ' \n')
make -s build/tweetnacl.o
gcc -O1 -w -Isrc -DOSA_UPDATE_PUBKEY="\"$PK\"" -o "$D/osa-install" src/install/{osa_install,osi_core,osi_linux,osi_place,osi_import,osi_bare,osi_pkg,osi_update,osi_disks}.c build/tweetnacl.o
OSA_RELEASE_KEYS=$D OSA_INSTALL_TOOL=$D/osa-install "$@"
