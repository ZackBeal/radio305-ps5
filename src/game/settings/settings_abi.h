// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
#include <stdint.h>

/* Settings-injection stub ABI: layout inside our 256 KB RWX block in the game.
 *
 * The stub code image (settings.ld, linked at 0) is copied to
 * SR_OFF_SETTINGS_CODE; its linker-defined settings_state/settings_text land
 * at block offsets SR_OFF_SETTINGS_DATA/SR_OFF_SETTINGS_TEXT. The payload
 * fills the shared state and text table before enabling the hooks, then
 * patches tab_populate/text_lookup in the game to branch to the entries. */

/* Block offsets (strictly within the free range 0x28000..0x2FFFF). */
#define SR_OFF_SETTINGS_CODE 0x28000u /* 8 KiB cap */
#define SR_OFF_SETTINGS_DATA 0x2A000u /* 8 KiB cap */
#define SR_OFF_SETTINGS_TEXT 0x2C000u /* 16 KiB cap */
#define SR_OFF_SETTINGS_END  0x30000u
#define SR_SETTINGS_CODE_CAP 0x2000u
#define SR_SETTINGS_DATA_CAP 0x2000u
#define SR_SETTINGS_TEXT_CAP 0x4000u

#define SR_SETTINGS_MAGIC 0x31544553u /* 'SET1' */
#define SR_SETTINGS_MAX_ROWS 12u
#define SR_SETTINGS_MAX_TEXT 64u
#define SR_SETTINGS_STR_CAP 14336u
#define SR_SETTINGS_AUDIO_TAB_HASH 0xB86613FFu

/* Attribute index into SettingsShared::attrHashes (the game's per-attribute
 * hashes, filled in by the payload at install time). */
enum {
  SR_ATTR_CATEGORY = 0,
  SR_ATTR_SECTION = 1,
  SR_ATTR_TITLE = 2,
  SR_ATTR_DESC = 3,
  SR_ATTR_SORT = 4,
  SR_ATTR_WIDGET = 5,
  SR_ATTR_UMIN = 6,
  SR_ATTR_UMAX = 7,
  SR_ATTR_USTEP = 8,
  SR_ATTR_SMIN = 9,
  SR_ATTR_SMAX = 10,
  SR_ATTR_SSTEP = 11,
  SR_ATTR_NOSAVE = 12,
  SR_ATTR_COUNT = 13,
};

/* Member types (SettingsRowDesc::memberType). */
#define SR_TYPE_BOOL 0u
#define SR_TYPE_INT32 5u
#define SR_TYPE_UINT32 6u

/* Widget kinds (SettingsWidgetAttr::kind). */
#define SR_WIDGET_SLIDER 1u
#define SR_WIDGET_STEPPER 2u
#define SR_WIDGET_TOGGLE 6u

typedef struct SettingsWidgetAttr {
  uint8_t kind; /* SR_WIDGET_* */
  uint8_t pad[3];
  uint32_t aux;
} SettingsWidgetAttr;

/* Provider object handed to the game for one settings row: the game holds a
 * pointer to this and calls providerVtable[query](this, attrHash) for each
 * attribute it needs (see settings_prop_query in settings_stub.c). */
typedef struct SettingsRowDesc {
  uint64_t vtable; /* points to SettingsShared::providerVtable */
  uint32_t index;
  uint32_t enabled; /* 0 = row not added */
  uint32_t titleHash;
  uint32_t descHash;
  uint32_t sortKey;
  SettingsWidgetAttr widget;
  uint32_t uMin, uMax, uStep; /* SR_TYPE_UINT32 range */
  int32_t sMin, sMax, sStep;  /* SR_TYPE_INT32 range */
  uint8_t memberType;         /* SR_TYPE_* */
  uint8_t pad[3];
} SettingsRowDesc;

/* Shared state at SR_OFF_SETTINGS_DATA (linker symbol settings_state at
 * image +0x2000). Filled in by the payload; the stub only reads it and bumps
 * the diagnostic counters. */
typedef struct SettingsShared {
  uint32_t magic; /* SR_SETTINGS_MAGIC once filled in */
  uint32_t enabled; /* 0 = pure pass-through, 1 = active */
  uint32_t targetTabHash; /* tab we inject rows into (audio tab) */
  uint32_t tabHashOff; /* offset of the selected tab hash inside settings_mgr (r12) */
  uint32_t rowCount; /* clamped to SR_SETTINGS_MAX_ROWS by the stub */
  uint32_t textCount; /* clamped to SR_SETTINGS_MAX_TEXT by the stub */
  uint32_t categoryPair[2]; /* returned by pointer {cat0, cat1} (not packed u64) */
  uint32_t sectionPair[2];
  uint32_t oneVal; /* returned for the NOSAVE attribute */
  uint32_t captureUnmatched; /* record missed text hashes (diagnostics) */
  uint32_t attrHashes[SR_ATTR_COUNT];
  uint32_t popCalls; /* tab_populate intercepts */
  uint32_t audioCalls; /* target-tab matches */
  uint32_t textHits; /* text_lookup hits in our table */
  uint32_t resetCalls; /* increments when NOSAVE is queried from commitRetAddr */
  uint32_t unmatchedIdx; /* next slot in unmatchedRing */
  uint32_t unmatchedRing[16];
  uint32_t pad0;
  uint64_t origTabEnumFn; /* (adder_ctx, enum_desc, a2, a3): 4 arguments */
  uint64_t addRowFn; /* (adder_ctx, wrapper) */
  uint64_t origTextLookupFn; /* stock text_lookup, tail-jumped to on miss */
  uint64_t commitRetAddr; /* return address of the stock commit (diagnostics) */
  uint64_t rowVtable; /* vtable the payload stamps into each wrapper */
  uint64_t providerVtable[4]; /* [0] = noop dtor, [1] = prop_query, ... */
  uint64_t textVtable[8]; /* cloned from live text_object_vtable with slots 0 and 1 replaced by settings_noop_dtor */
  uint8_t trampoline[32]; /* relocated 6-byte prologue + abs64 jmp for stock text_lookup */
  SettingsRowDesc rows[SR_SETTINGS_MAX_ROWS];
  uint8_t wrappers[SR_SETTINGS_MAX_ROWS][0x68]; /* opaque per-row game objects */
  int32_t values[SR_SETTINGS_MAX_ROWS];
} SettingsShared;

/* One injected text: &vtablePtr is the 16-byte TextObject {vtable, char*}
 * the game expects text_lookup to return. */
typedef struct SettingsTextEntry {
  uint32_t hash;
  uint32_t pad;
  uint64_t vtablePtr;
  uint64_t strPtr;
} SettingsTextEntry;

/* Text table at SR_OFF_SETTINGS_TEXT (linker symbol settings_text at
 * image +0x4000). Filled in by the payload. */
typedef struct SettingsTextTable {
  SettingsTextEntry entries[SR_SETTINGS_MAX_TEXT];
  char strings[SR_SETTINGS_STR_CAP];
} SettingsTextTable;

#ifdef __cplusplus
static_assert(sizeof(SettingsRowDesc) == 64, "SettingsRowDesc size");
static_assert(sizeof(SettingsTextEntry) == 24, "SettingsTextEntry size");
static_assert(sizeof(SettingsShared) <= SR_SETTINGS_DATA_CAP, "SettingsShared fits its cap");
static_assert(sizeof(SettingsTextTable) <= SR_SETTINGS_TEXT_CAP, "SettingsTextTable fits its cap");
static_assert(sizeof(((SettingsShared *)0)->wrappers[0]) == 0x68, "wrapper size");
#else
_Static_assert(sizeof(SettingsRowDesc) == 64, "SettingsRowDesc size");
_Static_assert(sizeof(SettingsTextEntry) == 24, "SettingsTextEntry size");
_Static_assert(sizeof(SettingsShared) <= SR_SETTINGS_DATA_CAP, "SettingsShared fits its cap");
_Static_assert(sizeof(SettingsTextTable) <= SR_SETTINGS_TEXT_CAP, "SettingsTextTable fits its cap");
_Static_assert(sizeof(((SettingsShared *)0)->wrappers[0]) == 0x68, "wrapper size");
#endif
