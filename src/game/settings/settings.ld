/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 ZackBeal */
/* Flat code image at 0 (entry.S first, then the C stub), capped at 8 KiB;
 * settings_state/settings_text sit at +0x2000/+0x4000, where the payload's
 * block offsets SR_OFF_SETTINGS_DATA/SR_OFF_SETTINGS_TEXT put them. */
SECTIONS {
  . = 0;
  .text : { *(.text.entry) *(.text*) *(.rodata*) }
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
  settings_state = 0x2000;
  settings_text = 0x4000;
}
