// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
/* Settings injection inside GTA VI, our half of the ABI in settings_abi.h.
 *
 * Two game functions are patched to branch here (see entry.S):
 *   - tab_populate calls our entry before its stock enum step: we run the
 *     stock step first (pure pass-through while disabled), then, if the tab
 *     being populated is our target, append our rows to the adder.
 *   - text_lookup jumps to our entry: a hit in our text table returns our
 *     TextObject; a miss tail-jumps to the stock function untouched.
 *
 * Rows are SettingsRowDesc providers: once added, the game queries each
 * attribute through the provider vtable (settings_prop_query below).
 *
 * Freestanding: no imports, no libc. settings_state/settings_text are placed
 * by settings.ld at image +0x2000/+0x4000 (= block SR_OFF_SETTINGS_DATA /
 * SR_OFF_SETTINGS_TEXT). The payload fills them in before enabling us. */
#include <stddef.h>
#include <stdint.h>

#include "settings_abi.h"

extern SettingsShared settings_state __attribute__((visibility("hidden")));
extern SettingsTextTable settings_text __attribute__((visibility("hidden")));

typedef void (*SettingsTabEnumFn)(void *enumSource, void *enumDesc, uint64_t a2, uint64_t a3);
typedef void (*SettingsAddRowFn)(void *adderCtx, void *wrapper);

static void *find_adder_ctx(void *enumDesc, uint64_t addRowFn, uint32_t tabHash, void *settingsMgr) {
  void *p = enumDesc;
  for (int i = 0; i < 6; ++i) {
    if (!p) return 0;
    p = *(void *const *)p;
  }
  if (!p) return 0;
  if (*(const uint64_t *)((const unsigned char *)p + 0x08) != addRowFn) return 0;
  void *ctx = *(void *const *)p;
  if (!ctx) return 0;
  if (*(const uint32_t *)((const unsigned char *)ctx + 0x10) != tabHash) return 0;
  if (*(const uint64_t *)((const unsigned char *)ctx + 0x18) != (uint64_t)(uintptr_t)settingsMgr)
    return 0;
  return ctx;
}

void settings_tab_populate_c(void *enumSource, void *enumDesc, uint64_t a2, uint64_t a3, void *settingsMgr) {
  SettingsShared *st = &settings_state;
  /* volatile: bumped on the game thread, read back by the payload */
  (*(volatile uint32_t *)&st->popCalls)++;
  if (st->origTabEnumFn) ((SettingsTabEnumFn)(uintptr_t)st->origTabEnumFn)(enumSource, enumDesc, a2, a3);
  if (!st->enabled || !st->addRowFn || !settingsMgr) return;
  if (*(const volatile uint32_t *)((const unsigned char *)settingsMgr + st->tabHashOff) != st->targetTabHash)
    return;
  void *adderCtx = find_adder_ctx(enumDesc, st->addRowFn, st->targetTabHash, settingsMgr);
  if (!adderCtx) return;
  (*(volatile uint32_t *)&st->audioCalls)++;
  if (st->captureUnmatched) (*(volatile uint32_t *)&st->unmatchedIdx) = 0;
  uint32_t n = st->rowCount;
  if (n > SR_SETTINGS_MAX_ROWS) n = SR_SETTINGS_MAX_ROWS;
  for (uint32_t i = 0; i < n; ++i) {
    if (!st->rows[i].enabled) continue;
    ((SettingsAddRowFn)(uintptr_t)st->addRowFn)(adderCtx, (void *)st->wrappers[i]);
  }
}

uint64_t settings_text_lookup_c(uint32_t hash, uint64_t *outOrig) {
  SettingsShared *st = &settings_state;
  if (outOrig) *outOrig = st->origTextLookupFn; /* always: the entry tail-jumps here on a miss */
  if (!st->enabled || hash == 0) return 0;
  uint32_t n = st->textCount;
  if (n > SR_SETTINGS_MAX_TEXT) n = SR_SETTINGS_MAX_TEXT;
  for (uint32_t i = 0; i < n; ++i) {
    if (settings_text.entries[i].hash != hash) continue;
    (*(volatile uint32_t *)&st->textHits)++;
    return (uint64_t)(uintptr_t)&settings_text.entries[i].vtablePtr;
  }
  if (st->captureUnmatched && st->audioCalls > 0) {
    uint32_t idx = st->unmatchedIdx;
    if (idx < 16u) {
      st->unmatchedRing[idx] = hash;
      (*(volatile uint32_t *)&st->unmatchedIdx) = idx + 1u;
    }
  }
  return 0;
}

/* Provider query(this, attrHash): one attribute of one row. The game
 * dereferences the returned pointer, so attributes are returned by pointer
 * (pairs by pointer to {val0, val1}, not packed u64). Unknown attributes
 * (and range attributes that do not match the member type) answer 0,
 * like a row that simply has no such attribute. */
const void *settings_prop_query(const SettingsRowDesc *row, uint32_t attrHash) {
  SettingsShared *st = &settings_state;
  if (!row || attrHash == 0 || st->magic != SR_SETTINGS_MAGIC) return 0;
  if (attrHash == st->attrHashes[SR_ATTR_CATEGORY])
    return (const void *)&st->categoryPair[0];
  if (attrHash == st->attrHashes[SR_ATTR_SECTION])
    return (const void *)&st->sectionPair[0];
  if (attrHash == st->attrHashes[SR_ATTR_TITLE]) return (const void *)&row->titleHash;
  if (attrHash == st->attrHashes[SR_ATTR_DESC]) return (const void *)&row->descHash;
  if (attrHash == st->attrHashes[SR_ATTR_SORT]) return (const void *)&row->sortKey;
  if (attrHash == st->attrHashes[SR_ATTR_WIDGET]) return (const void *)&row->widget;
  if (attrHash == st->attrHashes[SR_ATTR_UMIN])
    return row->memberType == SR_TYPE_UINT32 ? (const void *)&row->uMin : 0;
  if (attrHash == st->attrHashes[SR_ATTR_UMAX])
    return row->memberType == SR_TYPE_UINT32 ? (const void *)&row->uMax : 0;
  if (attrHash == st->attrHashes[SR_ATTR_USTEP])
    return row->memberType == SR_TYPE_UINT32 ? (const void *)&row->uStep : 0;
  if (attrHash == st->attrHashes[SR_ATTR_SMIN])
    return row->memberType == SR_TYPE_INT32 ? (const void *)&row->sMin : 0;
  if (attrHash == st->attrHashes[SR_ATTR_SMAX])
    return row->memberType == SR_TYPE_INT32 ? (const void *)&row->sMax : 0;
  if (attrHash == st->attrHashes[SR_ATTR_SSTEP])
    return row->memberType == SR_TYPE_INT32 ? (const void *)&row->sStep : 0;
  if (attrHash == st->attrHashes[SR_ATTR_NOSAVE]) {
    if ((uint64_t)(uintptr_t)__builtin_return_address(0) == st->commitRetAddr)
      (*(volatile uint32_t *)&st->resetCalls)++;
    return (const void *)&st->oneVal;
  }
  return 0;
}
