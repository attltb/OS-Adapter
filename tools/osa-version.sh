#!/bin/sh
# tools/osa-version.sh — print OS Adapter's version (src/ui/version.h, the one place it is spelled).
sed -n 's/^#define OSA_VERSION "\([0-9.]*\)".*/\1/p' "$(dirname "$0")/../src/ui/version.h"
