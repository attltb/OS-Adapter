#!/usr/bin/env bash
# tools/release-keys.sh — make OS Adapter's two release keys (docs/platform/DESIGN-SELF-UPDATE.md §구현 순서 2).
#
#   update key   Ed25519 — signs the self-update manifest; the appliance checks it (public key built in).
#   Secure Boot  X.509 (RSA 2048) — signs the kernel (boot/bzImage) of a release; users enroll its
#                certificate ONCE as a MOK (DESIGN §Secure Boot (A)).
# Two keys, not one: different formats (MOK needs X.509), and one leaking does not cost the other.
#
# The PRIVATE keys go to $OSA_RELEASE_KEYS (default ~/.config/os-adapter-release, mode 0700) — never
# into the repository; move them offline when releases start (2026-11-24: kept here until then).
# The PUBLIC parts go into the repository (keys/), which the build and the packages read:
#   keys/update-ed25519.pub   32 raw bytes, hex — compiled into osa-install (the update check)
#   keys/project-sb.der       the certificate the installer enrolls (mokutil --import)
#   keys/project-sb.pem       the same, PEM (sbsign / sbverify)
#   (then tools/gen-sb-cert-h.sh: the installer carries the certificate built in — src/install/project_sb_cert.h)
#
#   tools/release-keys.sh            make them (refuses to overwrite an existing key)
#   tools/release-keys.sh --export   only (re)write keys/ from the private keys already there
set -euo pipefail
cd "$(dirname "$0")/.."
K=${OSA_RELEASE_KEYS:-$HOME/.config/os-adapter-release}
mkdir -p keys

if [ "${1:-}" != --export ]; then
    if [ -e "$K/update-ed25519.key" ] || [ -e "$K/project-sb.key" ]; then
        echo "release-keys: $K already holds keys — not overwriting (--export rewrites keys/ from them)" >&2
        exit 1
    fi
    mkdir -p "$K"; chmod 700 "$K"
    umask 077
    openssl genpkey -algorithm ed25519 -out "$K/update-ed25519.key"
    openssl req -new -x509 -newkey rsa:2048 -nodes -sha256 -days 36500 \
        -subj "/CN=OS Adapter project (Secure Boot)/" \
        -keyout "$K/project-sb.key" -out "$K/project-sb.pem" >/dev/null 2>&1
    echo "[release-keys] private keys: $K (0700)"
fi
[ -f "$K/update-ed25519.key" ] && [ -f "$K/project-sb.pem" ] || { echo "release-keys: no keys in $K" >&2; exit 1; }
# the raw 32-byte Ed25519 public key = the last 32 bytes of its DER form
openssl pkey -in "$K/update-ed25519.key" -pubout -outform DER | tail -c 32 | od -An -v -tx1 | tr -d ' \n' > keys/update-ed25519.pub
echo >> keys/update-ed25519.pub
cp "$K/project-sb.pem" keys/project-sb.pem
openssl x509 -in "$K/project-sb.pem" -outform DER -out keys/project-sb.der
chmod 644 keys/update-ed25519.pub keys/project-sb.pem keys/project-sb.der
echo "[release-keys] public parts: keys/update-ed25519.pub · keys/project-sb.{der,pem}"
