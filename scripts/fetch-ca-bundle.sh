#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 ZackBeal
# Puts the pinned Mozilla CA bundle (from curl.se) at
# third_party/ca-bundle/cacert.pem, unless it is already there. The download
# is checked against its SHA-256 before it is kept.
#
# Pinned: cacert-2026-12-03.pem (189475 bytes, MPL-2.0). To update, change DATE and SHA256
# together (curl.se publishes cacert-<date>.pem.sha256) and note it in THIRD_PARTY.md.
set -euo pipefail
cd "$(dirname "$0")/.."
DATE=2026-12-03
SHA256=e356a5219f234da64b8589947e3a6f1ed9fc0906358c8d354d804bf3c0ff2f12
if [ "$DATE" = TODO ] || [ "$SHA256" = TODO ]; then
  echo "error: DATE and SHA256 in scripts/fetch-ca-bundle.sh are still TODO" >&2
  echo "pin a dated bundle from https://curl.se/ca/cacert-YYYY-MM-DD.pem and its SHA-256 first" >&2
  exit 1
fi
URL=https://curl.se/ca/cacert-$DATE.pem
if [ -f third_party/ca-bundle/cacert.pem ]; then
  echo "ca-bundle: third_party/ca-bundle/cacert.pem is there"
  exit 0
fi
mkdir -p third_party/ca-bundle
tmp=$(mktemp -d -p "${TMPDIR:-third_party}")
trap 'rm -rf "$tmp"' EXIT
curl --fail --silent --show-error --location --retry 3 "$URL" --output "$tmp/cacert.pem"
echo "$SHA256  $tmp/cacert.pem" | sha256sum --check --quiet
mv "$tmp/cacert.pem" third_party/ca-bundle/cacert.pem
echo "ca-bundle: $DATE bundle stored in third_party/ca-bundle/cacert.pem"
