#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 ZackBeal
# Puts the pinned mbedTLS (3.6.8 LTS, HTTPS for album art) at third_party/mbedtls, unless it is
# already there (a checkout or a symlink to one). The release tarball is checked against its
# SHA-256 before anything is unpacked.
set -euo pipefail
cd "$(dirname "$0")/.."
VER=3.6.8
SHA=bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
URL=https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$VER/mbedtls-$VER.tar.bz2
if [ -f third_party/mbedtls/include/mbedtls/build_info.h ]; then
  echo "mbedtls: third_party/mbedtls is there"
  exit 0
fi
mkdir -p third_party
tmp=$(mktemp -d -p "${TMPDIR:-third_party}")
trap 'rm -rf "$tmp"' EXIT
curl --fail --silent --show-error --location --retry 3 "$URL" --output "$tmp/mbedtls.tar.bz2"
echo "$SHA  $tmp/mbedtls.tar.bz2" | sha256sum --check --quiet
tar -xjf "$tmp/mbedtls.tar.bz2" -C "$tmp"
rm -rf third_party/mbedtls
mv "$tmp/mbedtls-$VER" third_party/mbedtls
echo "mbedtls: $VER unpacked into third_party/mbedtls"
