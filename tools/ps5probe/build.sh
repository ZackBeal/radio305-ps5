#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 ZackBeal
# Builds ps5probe.elf (with target.elf embedded) using the pinned PS5 payload SDK.
set -euo pipefail
# Local paths (SDK, VM) can go in .env.local at the repo root (git-ignored).
here_root=$(cd "$(dirname "$0")/../.." && pwd)
[ -f "$here_root/.env.local" ] && . "$here_root/.env.local"
export PS5_PAYLOAD_SDK=${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}
export LLVM_CONFIG=${LLVM_CONFIG:-/usr/bin/llvm-config}
here=$(cd "$(dirname "$0")" && pwd)
out=${OUT:-$here/../../dist/ps5probe}
mkdir -p "$out"
CC=$PS5_PAYLOAD_SDK/bin/prospero-clang
$CC -Wall -O2 -o "$out/target.elf" "$here/target.c"
$CC -Wall -O2 -DTARGET_ELF_PATH="\"$out/target.elf\"" -o "$out/ps5probe.elf" "$here/probe.c" -lkernel
sha256sum "$out/ps5probe.elf" "$out/target.elf"
