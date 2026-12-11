#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 ZackBeal
# dis.sh EBOOT VA [BYTES]: disassemble code at a module-relative VA (text segment: file = VA + 0x4000
# in the 01.002.001 eboot; the section headers are bogus, so llvm-objdump refuses the file).
set -euo pipefail
e=$1 va=$(( $2 )) n=$(( ${3:-256} )) off=$(( ${TEXT_FILE_OFF:-0x4000} ))
tmp=$(mktemp); trap 'rm -f "$tmp"' EXIT
dd if="$e" of="$tmp" bs=1 skip=$(( va + off )) count=$n status=none 2>/dev/null || \
  python3 -I -c "import sys;f=open(sys.argv[1],'rb');f.seek(int(sys.argv[2]));open(sys.argv[3],'wb').write(f.read(int(sys.argv[4])))" "$e" $(( va + off )) "$tmp" $n
objdump -D -b binary -m i386:x86-64 --adjust-vma=$va -M intel --no-show-raw-insn "$tmp" | sed -n '/<.data>:/,$p' | tail -n +2
