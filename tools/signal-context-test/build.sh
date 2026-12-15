#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 ZackBeal
#
# Builds signal-context-test into $OUT (required, outside the repo).
#   TARGET=host (default)  host cc (or $CC), x86_64 only
#   TARGET=ps5             $PS5_PAYLOAD_SDK/bin/prospero-clang -lkernel
#                          (SDK C runtime; sources call no kernel_* APIs)
# Compile only; see README.md.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd -P)
repo_root=$(cd "$here/../.." && pwd -P)

if [ -z "${OUT:-}" ]; then
  echo "error: OUT is required and must be outside the repository" >&2
  echo "  OUT=/path/outside/repo $0" >&2
  exit 2
fi

# Canonicalise OUT (resolving any ".." and symlinks) before checking it.
out_abs=$(realpath -m "$OUT" 2>/dev/null || echo "")
if [ -z "$out_abs" ]; then
  case "$OUT" in
    /*) out_abs=$OUT ;;
    *)  out_abs=$PWD/$OUT ;;
  esac
fi
case "$out_abs" in
  "$repo_root"|"$repo_root"/*)
    echo "error: OUT ($out_abs) is inside the repository ($repo_root); refusing" >&2
    exit 2
    ;;
esac

target=${TARGET:-host}
extra_ld=()
target_def=()
if [ "$target" = "host" ]; then
  cc=${CC:-cc}
  host_arch=$(uname -m 2>/dev/null || echo unknown)
  if [ "$host_arch" != "x86_64" ] && [ "$host_arch" != "amd64" ]; then
    echo "error: fault_sites.S is x86_64-only; host arch is '$host_arch'" >&2
    exit 2
  fi
elif [ "$target" = "ps5" ]; then
  : "${PS5_PAYLOAD_SDK:?error: TARGET=ps5 requires PS5_PAYLOAD_SDK in the environment}"
  cc=$PS5_PAYLOAD_SDK/bin/prospero-clang
  extra_ld=(-lkernel)
  target_def=(-DSCT_TARGET_PS5=1)
else
  echo "error: TARGET must be 'host' or 'ps5' (got '$target')" >&2
  exit 2
fi

if ! command -v "$cc" >/dev/null 2>&1; then
  echo "error: compiler not found/executable: $cc" >&2
  exit 2
fi

mkdir -p "$out_abs"
# Re-check after creation, in case a symlink component resolved late.
out_real=$(cd "$out_abs" && pwd -P)
case "$out_real" in
  "$repo_root"|"$repo_root"/*)
    echo "error: OUT resolved inside the repository ($out_real); refusing" >&2
    exit 2
    ;;
esac

out_bin="$out_real/signal-context-test"
# shellcheck disable=SC2086
"$cc" -O2 -g -std=c11 -Wall -Wextra ${CFLAGS:-} "${target_def[@]}" \
  -o "$out_bin" "$here/signal_context.c" "$here/fault_sites.S" "${extra_ld[@]}"

echo "built: $out_bin"
if command -v sha256sum >/dev/null 2>&1; then
  sha256sum "$out_bin"
fi
