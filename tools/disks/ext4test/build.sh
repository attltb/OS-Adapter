#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
exec tools/build-test-fs.sh ext4 "${1:?out.img}" 32M EXTTEST tools/disks/ext4test/content
