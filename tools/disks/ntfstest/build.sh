#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
exec tools/build-test-fs.sh ntfs "${1:?out.img}" 32M NTFSTEST tools/disks/ext4test/content
