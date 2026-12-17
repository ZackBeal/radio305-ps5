#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 ZackBeal
# Build the single-payload launcher dist/radio305.elf (+ .sha256):
# sr-launch with radio305-core.elf, slx.elf and the example configs embedded
# (tools/sr-launch/blobs.S). Build the other two payloads first.
set -euo pipefail
cd "$(dirname "$0")/../.."
root=$(pwd)
: "${PS5_PAYLOAD_SDK:=/opt/ps5-payload-sdk}"
export PS5_PAYLOAD_SDK
export LLVM_CONFIG="${LLVM_CONFIG:-/usr/bin/llvm-config}"
for f in dist/radio305-core.elf dist/soloist-ps5/slx.elf; do
  if [ ! -f "$f" ]; then
    echo "error: $f is missing; build it first" >&2
    echo "  scripts/build-ps5.sh       # dist/radio305-core.elf" >&2
    echo "  OUT=dist/soloist-ps5 port/slx/build-ps5.sh   # dist/soloist-ps5/slx.elf (git submodule update --init first)" >&2
    exit 1
  fi
done
SR_VERSION=$(git describe --tags --always --dirty 2>/dev/null || echo unknown)
[ -n "$SR_VERSION" ] || SR_VERSION=unknown
CA_DEFS=()
if [ -f third_party/ca-bundle/cacert.pem ]; then
  CA_DEFS=(-DSR_HAS_CA=1)
  echo "sr-launch: embedding third_party/ca-bundle/cacert.pem"
else
  echo "sr-launch: no third_party/ca-bundle/cacert.pem; building without a CA bundle"
fi
mkdir -p dist
"$PS5_PAYLOAD_SDK/bin/prospero-clang" -O2 -Wall -Wextra \
  -ffile-prefix-map="$root/=" -Wl,--build-id=md5 \
  -DSR_VERSION="\"$SR_VERSION\"" "${CA_DEFS[@]}" \
  -o dist/radio305.elf tools/sr-launch/launch.c tools/sr-launch/atomic_write.c tools/sr-launch/blobs.S -lkernel
(cd dist && sha256sum radio305.elf > radio305.elf.sha256 && cat radio305.elf.sha256)
