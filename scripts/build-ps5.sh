#!/usr/bin/env bash
# Cross-build spotify-radio.elf with the pinned ps5-payload-sdk (v0.50, see docs/BUILDING.md).
# Output: dist/spotify-radio.elf + dist/spotify-radio.elf.sha256
set -euo pipefail
cd "$(dirname "$0")/.."
# Local paths (SDK, VM) can go in .env.local at the repo root (git-ignored).
here_root=$(cd "$(dirname "$0")/.." && pwd)
[ -f "$here_root/.env.local" ] && . "$here_root/.env.local"
: "${PS5_PAYLOAD_SDK:=/opt/ps5-payload-sdk}"
export PS5_PAYLOAD_SDK
# Some hosts have a partial LLVM (an llvm-config-NN without its ld.lld) that the SDK
# would pick first; use the complete system LLVM instead.
export LLVM_CONFIG="${LLVM_CONFIG:-/usr/bin/llvm-config}"
BUILD="${BUILD:-build-ps5}"
"$PS5_PAYLOAD_SDK/bin/prospero-cmake" -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_VERBOSE_MAKEFILE=OFF "$@" >/dev/null
cmake --build "$BUILD"
mkdir -p dist
cp "$BUILD/spotify-radio.elf" dist/
(cd dist && sha256sum spotify-radio.elf > spotify-radio.elf.sha256 && cat spotify-radio.elf.sha256)
