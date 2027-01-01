#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 ZackBeal
# Rebuilds only the C runtime (crt/) of an unpacked PS5 payload SDK v0.50 from a pinned later
# commit, for the kernel offsets of firmware 14.23, 14.40 and 14.42 (no SDK release has them yet).
# Between v0.50 and that commit the only code changes are in crt/. The source tarball is checked
# against its SHA-256 before anything is unpacked. Writes into $PS5_PAYLOAD_SDK/target/lib.
set -euo pipefail
REV=ca939c8d983adfce23df9d58d803695452424e3b
SHA=b5cb9d45de323d43f94c7de0cca31dbb73db8c8ed62700bbcf82dadd60a28cb8
URL=https://github.com/ps5-payload-dev/sdk/archive/$REV.tar.gz
: "${PS5_PAYLOAD_SDK:?set it to an unpacked PS5 payload SDK v0.50}"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
curl --fail --silent --show-error --location --retry 3 "$URL" --output "$tmp/sdk.tar.gz"
echo "$SHA  $tmp/sdk.tar.gz" | sha256sum --check --quiet
mkdir "$tmp/src"
tar -xzf "$tmp/sdk.tar.gz" -C "$tmp/src" --strip-components=1
make -C "$tmp/src/crt" install DESTDIR="$PS5_PAYLOAD_SDK" LLVM_CONFIG="${LLVM_CONFIG:-/usr/bin/llvm-config}"
echo "ps5 sdk: crt rebuilt from $REV"
