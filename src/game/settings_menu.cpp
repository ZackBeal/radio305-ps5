// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "settings_menu.hpp"

#include <chrono>
#include <cstddef>
#include <cstring>
#include <limits>
#include <thread>
#include <utility>

#include "../platform/platform.hpp"
#include "game_memory.hpp"
#include "settings/settings_bin.h"

namespace sr {

static_assert(sizeof(kSettingsStub) <= SR_SETTINGS_CODE_CAP, "settings stub fits its cap");

namespace {

int32_t clampVal(int32_t v, int32_t lo, int32_t hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

void putU32(uint8_t* dst, uint32_t v) { std::memcpy(dst, &v, sizeof v); }
void putU64(uint8_t* dst, uint64_t v) { std::memcpy(dst, &v, sizeof v); }
void putU8(uint8_t* dst, uint8_t v) { std::memcpy(dst, &v, sizeof v); }
uint32_t getU32(const uint8_t* src) {
  uint32_t v = 0;
  std::memcpy(&v, src, sizeof v);
  return v;
}
uint64_t getU64(const uint8_t* src) {
  uint64_t v = 0;
  std::memcpy(&v, src, sizeof v);
  return v;
}

bool rel32For(uint64_t sitePlus5, uint64_t target, int32_t& out) {
  const int64_t d = int64_t(target) - int64_t(sitePlus5);
  if (d < std::numeric_limits<int32_t>::min() || d > std::numeric_limits<int32_t>::max()) return false;
  out = int32_t(d);
  return true;
}

// Target of an E8/E9 rel32 at bytes[0..4].
uint64_t relTarget(uint64_t site, const uint8_t bytes[8]) {
  int32_t rel = 0;
  std::memcpy(&rel, bytes + 1, sizeof rel);
  return uint64_t(int64_t(site) + 5 + int64_t(rel));
}

}  // namespace

bool SettingsAddrs::complete() const {
  if (!textLookup || !tabPopulate || !tabEnumFn || !addRow || !rowPool || !commitRet || !rowVtable ||
      !textObjectVtable)
    return false;
  for (size_t i = 0; i < size_t(SR_ATTR_COUNT); ++i)
    if (!attrGlobals[i]) return false;
  return tabHashOff > 0 && tabHashOff < 0x10000;
}

uint32_t SettingsMenu::joaat(const char* s) {
  if (!s) return 0;
  uint32_t hash = 0;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
    uint32_t c = *p;
    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';  // ASCII case fold, like the game
    hash += c;
    hash += hash << 10;
    hash ^= hash >> 6;
  }
  hash += hash << 3;
  hash ^= hash >> 11;
  return hash + (hash << 15);
}

int32_t SettingsMenu::valueOf(const SettingsValues& v, RowKind kind) {
  switch (kind) {
    case RowKind::Volume: return v.volume;
    case RowKind::SpotifyGain: return v.boostDb;
    case RowKind::LocalGain: return v.musicBoostDb;
    case RowKind::AirPlayGain: return v.airplayBoostDb;
    case RowKind::SpotifyInput: return v.spotifyInput ? 1 : 0;
    case RowKind::LocalInput: return v.localInput ? 1 : 0;
    case RowKind::DlnaInput: return v.dlnaInput ? 1 : 0;
    case RowKind::AirPlayInput: return v.airplayInput ? 1 : 0;
    case RowKind::CoverSource: return v.coverSource;
    case RowKind::WheelIcon: return v.wheelIcon ? 1 : 0;
    case RowKind::WheelHint: return v.wheelHint;
    case RowKind::LiveLabel: return v.liveLabel;
  }
  return 0;
}

void SettingsMenu::assignValue(SettingsValues& v, RowKind kind, int32_t value) {
  switch (kind) {
    case RowKind::Volume: v.volume = int32_t(value); break;
    case RowKind::SpotifyGain: v.boostDb = int32_t(value); break;
    case RowKind::LocalGain: v.musicBoostDb = int32_t(value); break;
    case RowKind::AirPlayGain: v.airplayBoostDb = int32_t(value); break;
    case RowKind::SpotifyInput: v.spotifyInput = value != 0; break;
    case RowKind::LocalInput: v.localInput = value != 0; break;
    case RowKind::DlnaInput: v.dlnaInput = value != 0; break;
    case RowKind::AirPlayInput: v.airplayInput = value != 0; break;
    case RowKind::CoverSource: v.coverSource = int32_t(value); break;
    case RowKind::WheelIcon: v.wheelIcon = value != 0; break;
    case RowKind::WheelHint: v.wheelHint = int32_t(value); break;
    case RowKind::LiveLabel: v.liveLabel = int32_t(value); break;
  }
}

SettingsMenu::SettingsMenu(GameMemory& mem, uint64_t blockBase, SettingsAddrs addrs, SettingsValues initial,
                           SettingsMenuOptions opts)
    : mem_(mem), blockBase_(blockBase), addrs_(addrs), opts_(std::move(opts)) {
  // Row order is the menu order: volumes and their gains, inputs, covers, then wheel options.
  const auto nextSortKey = [this]() { return uint32_t(rows_.size()) + 1; };
  rows_.push_back({RowKind::Volume, "Radio Volume", "Radio volume (0 to 100)", SR_TYPE_UINT32, SR_WIDGET_SLIDER,
                   nextSortKey(), 0, 100, 5, 0});
  rows_.push_back({RowKind::SpotifyGain, "Spotify Gain (dB)", "Gain for Spotify playback in decibels", SR_TYPE_INT32,
                   SR_WIDGET_SLIDER, nextSortKey(), -24, 18, 1, 0});
  rows_.push_back({RowKind::LocalGain, "Local Music Gain (dB)", "Gain for local music playback in decibels",
                   SR_TYPE_INT32, SR_WIDGET_SLIDER, nextSortKey(), -24, 18, 1, 0});
  rows_.push_back({RowKind::AirPlayGain, "AirPlay Gain (dB)", "Gain for AirPlay playback in decibels", SR_TYPE_INT32,
                   SR_WIDGET_SLIDER, nextSortKey(), -24, 18, 1, 0});
  rows_.push_back({RowKind::SpotifyInput, "Spotify Input",
                   "Enable Spotify via Soloist on Radio 305 (switch inputs on the radio wheel)", SR_TYPE_BOOL,
                   SR_WIDGET_TOGGLE, nextSortKey(), 0, 1, 1, 0});
  rows_.push_back({RowKind::LocalInput, "Local Music Input",
                   "Enable local music folders on Radio 305 (switch inputs on the radio wheel)", SR_TYPE_BOOL,
                   SR_WIDGET_TOGGLE, nextSortKey(), 0, 1, 1, 0});
  rows_.push_back({RowKind::DlnaInput, "DLNA Input",
                   "Enable DLNA MediaRenderer casting on Radio 305 (default off)", SR_TYPE_BOOL, SR_WIDGET_TOGGLE,
                   nextSortKey(), 0, 1, 1, 0});
  rows_.push_back({RowKind::AirPlayInput, "AirPlay Input",
                   "Enable AirPlay 1 audio receiver input on the radio wheel", SR_TYPE_BOOL, SR_WIDGET_TOGGLE,
                   nextSortKey(), 0, 1, 1, 0});
  if (opts_.hasOnlineCovers)
    rows_.push_back({RowKind::CoverSource, "Online Covers",
                     "Online album art for local songs: 1=None, 2=Deezer, 3=MusicBrainz", SR_TYPE_UINT32,
                     SR_WIDGET_STEPPER, nextSortKey(), 0, 2, 1, joaat("R305_COVERS")});
  rows_.push_back({RowKind::WheelIcon, "Wheel Album Art", "Show album art on the radio wheel icon", SR_TYPE_BOOL,
                   SR_WIDGET_TOGGLE, nextSortKey(), 0, 1, 1, 0});
  rows_.push_back({RowKind::WheelHint, "Wheel Button Hint",
                   "Radio wheel button hints: 1=Off, 2=Minimal, 3=Auto, 4=Always", SR_TYPE_UINT32,
                   SR_WIDGET_STEPPER, nextSortKey(), 0, 3, 1, joaat("R305_WHEELHINT")});
  rows_.push_back({RowKind::LiveLabel, "Live Label Mode",
                   "Update open radio wheel label live: 1=Off, 2=Watch, 3=Active", SR_TYPE_UINT32, SR_WIDGET_STEPPER,
                   nextSortKey(), 0, 2, 1, joaat("R305_LIVELABEL")});
  for (size_t i = 0; i < rows_.size() && i < size_t(SR_SETTINGS_MAX_ROWS); ++i)
    lastSynced_[i] = clampVal(valueOf(initial, rows_[i].kind), rows_[i].minVal, rows_[i].maxVal);
}

bool SettingsMenu::install(bool sleepQuiesce) {
  if (status_ == Status::Active) return true;
  chainedTabPopulate_ = false;
  chainedTextLookup_ = false;
  reusedTab_ = false;
  reusedText_ = false;
  stockText_ = false;
  patchedTab_ = false;
  patchedText_ = false;
  seenPopCalls_ = 0;
  seenAudioCalls_ = 0;
  seenUnmatched_ = 0;

  const auto fail = [this](Status st, const char* why) {
    status_ = st;
    lastError_ = why;
    logf("settings menu: %s", why);
    return false;
  };

  if (!addrs_.complete()) return fail(Status::Refused, "settings addresses are incomplete");
  if (rows_.empty() || rows_.size() > size_t(SR_SETTINGS_MAX_ROWS))
    return fail(Status::Refused, "settings row count is out of range");

  const uint64_t codeVa = this->codeVa();
  const uint64_t dataVa = this->dataVa();
  const uint64_t textVa = this->textVa();
  const uint64_t ourTextVa = codeVa + kSettingsTextLookupEntryOff;
  const uint64_t ourTabVa = codeVa + kSettingsTabPopulateEntryOff;
  const uint64_t noopVa = codeVa + kSettingsNoopDtorOff;

  // Both entries must reach our stub before we write anything anywhere.
  int32_t relText = 0, relTab = 0;
  if (!rel32For(addrs_.textLookup + 5, ourTextVa, relText))
    return fail(Status::Refused, "text lookup stub is out of rel32 reach");
  if (!rel32For(addrs_.tabPopulate + 5, ourTabVa, relTab))
    return fail(Status::Refused, "tab populate stub is out of rel32 reach");

  // Row pool: parsed now so we never ask the game to add rows it has no room for.
  uint64_t poolPtr = 0;
  if (!mem_.read(addrs_.rowPool, &poolPtr, sizeof poolPtr))
    return fail(Status::Retryable, "settings row pool is unreadable");
  if (poolPtr == 0) return fail(Status::Retryable, "settings row pool is not ready yet");
  uint8_t poolHdr[48] = {};
  if (!mem_.read(poolPtr, poolHdr, sizeof poolHdr))
    return fail(Status::Retryable, "settings row pool header is unreadable");
  const uint64_t poolBase = getU64(poolHdr + 0);
  const uint32_t stride = getU32(poolHdr + 8);
  const uint32_t cap = getU32(poolHdr + 0xC);
  const uint32_t used = getU32(poolHdr + 0x10);
  if (cap == 0) return fail(Status::Retryable, "settings row pool capacity is not ready yet");
  if (stride != 0x90 || cap < 32 || cap > 4096 || used > cap || poolBase < 0x10000)
    return fail(Status::Refused, "settings row pool header looks wrong");
  if (uint64_t(used) + rows_.size() >= cap)
    return fail(Status::Refused, "settings row pool has no room for our rows");

  uint32_t attrHashes[SR_ATTR_COUNT] = {};
  for (size_t i = 0; i < size_t(SR_ATTR_COUNT); ++i) {
    if (!mem_.read(addrs_.attrGlobals[i], &attrHashes[i], sizeof attrHashes[i]) || attrHashes[i] == 0)
      return fail(Status::Retryable, "settings attribute hashes are not ready yet");
  }

  uint64_t liveTextVtable[8] = {};
  if (!mem_.read(addrs_.textObjectVtable, liveTextVtable, sizeof liveTextVtable) || liveTextVtable[2] == 0)
    return fail(Status::Retryable, "text object vtable is not ready yet");
  uint64_t textVtable[8];
  std::memcpy(textVtable, liveTextVtable, sizeof textVtable);
  textVtable[0] = noopVa;
  textVtable[1] = noopVa;

  // Validate BOTH hook sites before patching either (no_track guardrail).
  uint8_t origText[8] = {}, origTab[8] = {};
  if (!mem_.read(addrs_.textLookup, origText, sizeof origText))
    return fail(Status::Retryable, "text lookup entry is unreadable");
  if (!mem_.read(addrs_.tabPopulate, origTab, sizeof origTab))
    return fail(Status::Retryable, "tab populate entry is unreadable");
  std::memcpy(origTextBytes_, origText, sizeof origText);
  std::memcpy(origTabBytes_, origTab, sizeof origTab);

  uint64_t origTextFn = 0;
  uint8_t trampoline[20] = {};
  static constexpr uint8_t kStockText[6] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57};
  if (!std::memcmp(origText, kStockText, sizeof kStockText)) {
    stockText_ = true;
    std::memcpy(trampoline, origText, 6);
    static constexpr uint8_t kAbsJmp[6] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
    std::memcpy(trampoline + 6, kAbsJmp, sizeof kAbsJmp);
    const uint64_t resume = addrs_.textLookup + 6;
    std::memcpy(trampoline + 12, &resume, sizeof resume);
    origTextFn = dataVa + offsetof(SettingsShared, trampoline);
  } else if (origText[0] == 0xE9) {
    const uint64_t prev = relTarget(addrs_.textLookup, origText);
    if (prev == ourTextVa) {
      reusedText_ = true;
      uint32_t magic = 0;
      uint64_t saved = 0;
      if (!mem_.read(dataVa, &magic, sizeof magic) || magic != SR_SETTINGS_MAGIC ||
          !mem_.read(dataVa + offsetof(SettingsShared, origTextLookupFn), &saved, sizeof saved) || saved == 0)
        return fail(Status::Refused, "existing settings state for text lookup is not ours");
      origTextFn = saved;
    } else if (prev != 0 && prev != addrs_.textLookup) {
      origTextFn = prev;  // somebody else's hook: our stub tail-jumps to it on a miss
      chainedTextLookup_ = true;
    } else {
      return fail(Status::Refused, "text lookup entry holds unexpected bytes");
    }
  } else {
    return fail(Status::Refused, "text lookup entry holds unexpected bytes");
  }

  if (origTab[0] != 0xE8) return fail(Status::Refused, "tab populate entry holds unexpected bytes");
  uint64_t origTabFn = 0;
  {
    const uint64_t prev = relTarget(addrs_.tabPopulate, origTab);
    if (prev == addrs_.tabEnumFn) {
      origTabFn = addrs_.tabEnumFn;
    } else if (prev == ourTabVa) {
      reusedTab_ = true;
      uint32_t magic = 0;
      uint64_t saved = 0;
      if (!mem_.read(dataVa, &magic, sizeof magic) || magic != SR_SETTINGS_MAGIC ||
          !mem_.read(dataVa + offsetof(SettingsShared, origTabEnumFn), &saved, sizeof saved) || saved == 0)
        return fail(Status::Refused, "existing settings state for tab populate is not ours");
      origTabFn = saved;
    } else if (prev != 0 && prev != addrs_.tabPopulate) {
      origTabFn = prev;  // somebody else's hook: our stub calls it as the stock step
      chainedTabPopulate_ = true;
    } else {
      return fail(Status::Refused, "tab populate entry holds unexpected bytes");
    }
  }

  // Build the text table: section title first, then each row title and desc.
  std::vector<std::string> texts;
  texts.reserve(1 + 2 * rows_.size());
  texts.push_back("Radio 305");
  for (const RowInfo& r : rows_) {
    texts.push_back(r.title);
    texts.push_back(r.desc);
  }
  const uint32_t sectionHash = joaat("Radio 305");
  std::vector<uint32_t> hashes(texts.size(), 0);
  size_t strOff = 0;
  for (size_t i = 0; i < texts.size(); ++i) {
    hashes[i] = joaat(texts[i].c_str());
    for (size_t j = 0; j < i; ++j)
      if (hashes[j] == hashes[i]) return fail(Status::Refused, "settings text hashes collide");
    if (strOff + texts[i].size() + 1 > size_t(SR_SETTINGS_STR_CAP))
      return fail(Status::Refused, "settings text does not fit its table");
    strOff += texts[i].size() + 1;
  }
  // Stepper aux hashes are looked up by the game too: they must not collide with a text
  // hash or with each other, or a lookup could resolve to the wrong string.
  for (const RowInfo& r : rows_) {
    if (r.widgetAux == 0) continue;
    for (uint32_t h : hashes)
      if (h == r.widgetAux) return fail(Status::Refused, "settings aux hash collides");
  }
  for (size_t i = 0; i < rows_.size(); ++i) {
    if (rows_[i].widgetAux == 0) continue;
    for (size_t j = 0; j < i; ++j)
      if (rows_[j].widgetAux == rows_[i].widgetAux) return fail(Status::Refused, "settings aux hash collides");
  }
  if (texts.size() > size_t(SR_SETTINGS_MAX_TEXT))
    return fail(Status::Refused, "settings text does not fit its table");

  SettingsTextTable textTable{};
  std::memset(&textTable, 0, sizeof textTable);
  strOff = 0;
  for (size_t i = 0; i < texts.size(); ++i) {
    SettingsTextEntry& e = textTable.entries[i];
    e.hash = hashes[i];
    e.pad = 0;
    e.vtablePtr = dataVa + offsetof(SettingsShared, textVtable);
    e.strPtr = textVa + offsetof(SettingsTextTable, strings) + strOff;
    std::memcpy(textTable.strings + strOff, texts[i].c_str(), texts[i].size() + 1);
    strOff += texts[i].size() + 1;
  }

  // Build the shared state (enabled stays 0 until both patches read back).
  SettingsShared shared{};
  std::memset(&shared, 0, sizeof shared);
  shared.magic = SR_SETTINGS_MAGIC;
  shared.enabled = 0;
  shared.targetTabHash = SR_SETTINGS_AUDIO_TAB_HASH;
  shared.tabHashOff = uint32_t(addrs_.tabHashOff);
  shared.rowCount = uint32_t(rows_.size());
  shared.textCount = uint32_t(texts.size());
  shared.categoryPair[0] = SR_SETTINGS_AUDIO_TAB_HASH;
  shared.categoryPair[1] = 0;
  shared.sectionPair[0] = sectionHash;
  shared.sectionPair[1] = 100;
  shared.oneVal = 1;
  shared.captureUnmatched = opts_.captureUnmatched ? 1 : 0;
  for (size_t i = 0; i < size_t(SR_ATTR_COUNT); ++i) shared.attrHashes[i] = attrHashes[i];
  shared.origTabEnumFn = origTabFn;
  shared.addRowFn = addrs_.addRow;
  shared.origTextLookupFn = origTextFn;
  shared.commitRetAddr = addrs_.commitRet;
  shared.rowVtable = addrs_.rowVtable;
  shared.providerVtable[0] = noopVa;
  shared.providerVtable[1] = codeVa + kSettingsPropQueryOff;
  shared.providerVtable[2] = 0;
  shared.providerVtable[3] = 0;
  std::memcpy(shared.textVtable, textVtable, sizeof textVtable);
  if (stockText_) std::memcpy(shared.trampoline, trampoline, sizeof trampoline);

  for (size_t i = 0; i < rows_.size(); ++i) {
    const RowInfo& r = rows_[i];
    SettingsRowDesc& d = shared.rows[i];
    d.vtable = dataVa + offsetof(SettingsShared, providerVtable);
    d.index = uint32_t(i);
    d.enabled = 1;
    d.titleHash = joaat(r.title.c_str());
    d.descHash = joaat(r.desc.c_str());
    d.sortKey = r.sortKey;
    d.widget.kind = r.widgetKind;
    d.widget.pad[0] = d.widget.pad[1] = d.widget.pad[2] = 0;
    d.widget.aux = r.widgetAux;
    if (r.memberType == SR_TYPE_UINT32) {
      d.uMin = uint32_t(r.minVal);
      d.uMax = uint32_t(r.maxVal);
      d.uStep = uint32_t(r.stepVal);
    } else if (r.memberType == SR_TYPE_INT32) {
      d.sMin = r.minVal;
      d.sMax = r.maxVal;
      d.sStep = r.stepVal;
    }
    d.memberType = r.memberType;
    d.pad[0] = d.pad[1] = d.pad[2] = 0;

    uint8_t* w = shared.wrappers[i];
    const uint64_t wrapperVa = dataVa + offsetof(SettingsShared, wrappers) + i * 0x68;
    putU64(w + 0x00, wrapperVa + 0x18);
    putU64(w + 0x08, 0);
    putU64(w + 0x10, dataVa + offsetof(SettingsShared, values) + i * sizeof(int32_t));
    putU64(w + 0x18, addrs_.rowVtable);
    putU64(w + 0x20, wrapperVa + 0x28);
    putU64(w + 0x28, dataVa + offsetof(SettingsShared, rows) + i * sizeof(SettingsRowDesc));
    putU32(w + 0x30, d.titleHash);
    putU64(w + 0x38, 0);
    putU8(w + 0x44, r.memberType);
    putU8(w + 0x45, 0);
    putU8(w + 0x46, 0x04);  // skip the default-compare/reset at 0x19EA20
    shared.values[i] = lastSynced_[i];
  }

  // Safe reuse quiesce: disable the old stub first so in-flight game threads
  // drain, then verify the code already in place is this build's stub. Never
  // overwrite live executable code that differs from ours.
  const bool reusing = reusedText_ || reusedTab_;
  bool preserveTrampoline = false;
  uint8_t oldTrampoline[sizeof(shared.trampoline)] = {};
  auto disableAndVerify = [&]() -> bool {
    const uint32_t zero = 0;
    uint32_t back = 1;
    return mem_.write(dataVa + offsetof(SettingsShared, enabled), &zero, sizeof zero) &&
           mem_.read(dataVa + offsetof(SettingsShared, enabled), &back, sizeof back) && back == 0;
  };
  auto restoreHook = [&](uint64_t addr, const uint8_t orig[8], const char* name) {
    uint8_t back[8] = {};
    const bool ok = mem_.write(addr, orig, 8) && mem_.read(addr, back, 8) && std::memcmp(back, orig, 8) == 0;
    if (!ok) logf("settings menu: rollback of %s did not read back", name);
    return ok;
  };
  if (reusing) {
    if (!disableAndVerify())
      return fail(Status::Refused, "could not disable reused settings stub");
    if (sleepQuiesce) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    uint8_t stubBack[sizeof(kSettingsStub)] = {};
    if (!mem_.read(codeVa, stubBack, sizeof stubBack) ||
        std::memcmp(stubBack, kSettingsStub, sizeof stubBack) != 0)
      return fail(Status::Refused, "reused settings stub code differs from current build");
    const uint64_t trampolineVa = dataVa + offsetof(SettingsShared, trampoline);
    if (reusedText_ && origTextFn >= trampolineVa &&
        origTextFn < trampolineVa + sizeof(shared.trampoline)) {
      if (!mem_.read(trampolineVa, oldTrampoline, sizeof oldTrampoline))
        return fail(Status::Refused, "reused settings trampoline is unreadable");
      std::memcpy(shared.trampoline, oldTrampoline, sizeof oldTrampoline);
      preserveTrampoline = true;
    }
  }

  // Refusal helper for the reuse path: re-disable the stub, then fail.
  auto failReuse = [&](const char* msg) {
    if (!disableAndVerify()) logf("settings menu: could not re-disable stub after reuse failure");
    return fail(Status::Refused, msg);
  };
  // Schema guard, on both paths. A live block from an older build can hold cached widgets for
  // the same row index with other member/widget/range types. Once the Audio tab has populated
  // (audioCalls > 0) those widgets are bound to the old types, so a changed row layout is refused,
  // not rewritten. This also covers a clean remove() followed by a fresh install: remove() keeps
  // magic and audioCalls in the block. Runs before any write on the !reusing path. Unreadable
  // existing state is refused on both paths (fail closed: the guard cannot be checked).
  {
    SettingsShared oldShared{};
    const bool readOld = mem_.read(dataVa, &oldShared, sizeof oldShared);
    if (!readOld) {
      if (reusing) return failReuse("reused settings state is unreadable");
      return fail(Status::Refused, "existing settings state is unreadable");
    }
    if (oldShared.magic == SR_SETTINGS_MAGIC && oldShared.audioCalls > 0) {
      bool compatible = oldShared.rowCount == shared.rowCount;
      for (uint32_t i = 0; compatible && i < shared.rowCount && i < SR_SETTINGS_MAX_ROWS; ++i) {
        const SettingsRowDesc& o = oldShared.rows[i];
        const SettingsRowDesc& n = shared.rows[i];
        compatible = o.titleHash == n.titleHash && o.sortKey == n.sortKey && o.memberType == n.memberType &&
                     o.uMin == n.uMin && o.uMax == n.uMax && o.uStep == n.uStep &&
                     o.sMin == n.sMin && o.sMax == n.sMax && o.sStep == n.sStep &&
                     o.widget.kind == n.widget.kind && o.widget.aux == n.widget.aux;
      }
      if (!compatible) {
        if (reusing)
          return failReuse("reused settings block has incompatible row schema after Audio tab populated");
        return fail(Status::Refused,
                    "existing settings block has incompatible row schema after Audio tab populated");
      }
      if (!reusing) {
        // A compatible clean reinstall rewrites the whole block: carry the populated marker over,
        // so a later clean remove() + incompatible reinstall still hits this guard.
        shared.audioCalls = oldShared.audioCalls;
        seenAudioCalls_ = oldShared.audioCalls;
      }
    }
  }

  // Stub, text, state (disabled) first; game code is patched only after read-backs.
  // On reuse the verified stub is already in place and is not rewritten.
  if (!reusing) {
    if (!mem_.write(codeVa, kSettingsStub, sizeof kSettingsStub))
      return fail(Status::Refused, "settings stub write failed");
    uint8_t stubBack[sizeof(kSettingsStub)] = {};
    if (!mem_.read(codeVa, stubBack, sizeof stubBack) || std::memcmp(stubBack, kSettingsStub, sizeof stubBack))
      return fail(Status::Refused, "settings stub did not read back");
  }
  if (!reusing) {
    if (!mem_.write(textVa, &textTable, sizeof textTable) || !mem_.write(dataVa, &shared, sizeof shared))
      return fail(Status::Refused, "settings stub write failed");
    SettingsTextTable textBack{};
    SettingsShared sharedBack{};
    if (!mem_.read(textVa, &textBack, sizeof textBack) ||
        std::memcmp(&textBack, &textTable, sizeof textBack) != 0)
      return fail(Status::Refused, "settings text table did not read back");
    if (!mem_.read(dataVa, &sharedBack, sizeof sharedBack) ||
        std::memcmp(&sharedBack, &shared, sizeof sharedBack) != 0)
      return fail(Status::Refused, "settings shared state did not read back");
  } else {
    // Even with enabled=0 and a drain, settings_text_lookup_c still reads
    // origTextLookupFn and tail-jumps into trampoline (when stock) on every
    // text_lookup call, and settings_tab_populate_c still reads
    // origTabEnumFn and bumps popCalls on every tab_populate call. Writing
    // those live fields, or memcmp-ing popCalls, would race concurrent game
    // threads, so on reuse write and verify only the non-live slices.
    // With enabled==0 verified and live origTabEnumFn/origTextLookupFn/trampoline untouched,
    // leaving reused hooks in pure pass-through is safer than restoring orphaned rows from a dead session.
    auto verifySlice = [&](std::size_t offset, std::size_t size) {
      const uint8_t* src = reinterpret_cast<const uint8_t*>(&shared) + offset;
      uint8_t back[sizeof(SettingsShared)] = {};
      return mem_.read(dataVa + offset, back, size) && std::memcmp(back, src, size) == 0;
    };
    auto writeVerifySlice = [&](std::size_t offset, std::size_t size) {
      const uint8_t* src = reinterpret_cast<const uint8_t*>(&shared) + offset;
      if (!mem_.write(dataVa + offset, src, size)) return false;
      return verifySlice(offset, size);
    };
    if (!mem_.write(textVa, &textTable, sizeof textTable))
      return failReuse("settings stub write failed");
    {
      SettingsTextTable textBack{};
      if (!mem_.read(textVa, &textBack, sizeof textBack) ||
          std::memcmp(&textBack, &textTable, sizeof textBack) != 0)
        return failReuse("settings text table did not read back");
    }
    if (!writeVerifySlice(0, offsetof(SettingsShared, popCalls)))
      return failReuse("settings shared state did not read back");
    if (!reusedTab_) {
      if (!writeVerifySlice(offsetof(SettingsShared, origTabEnumFn), sizeof shared.origTabEnumFn))
        return failReuse("settings shared state did not read back");
    } else if (!verifySlice(offsetof(SettingsShared, origTabEnumFn), sizeof shared.origTabEnumFn)) {
      return failReuse("settings shared state did not read back");
    }
    if (!writeVerifySlice(offsetof(SettingsShared, addRowFn), sizeof shared.addRowFn))
      return failReuse("settings shared state did not read back");
    if (!reusedText_) {
      if (!writeVerifySlice(offsetof(SettingsShared, origTextLookupFn), sizeof shared.origTextLookupFn))
        return failReuse("settings shared state did not read back");
    } else if (!verifySlice(offsetof(SettingsShared, origTextLookupFn), sizeof shared.origTextLookupFn)) {
      return failReuse("settings shared state did not read back");
    }
    if (!writeVerifySlice(offsetof(SettingsShared, commitRetAddr),
                          offsetof(SettingsShared, trampoline) - offsetof(SettingsShared, commitRetAddr)))
      return failReuse("settings shared state did not read back");
    if (!preserveTrampoline) {
      if (!writeVerifySlice(offsetof(SettingsShared, trampoline), sizeof shared.trampoline))
        return failReuse("settings shared state did not read back");
    } else if (!verifySlice(offsetof(SettingsShared, trampoline), sizeof shared.trampoline)) {
      return failReuse("settings shared state did not read back");
    }
    if (!writeVerifySlice(offsetof(SettingsShared, rows),
                          sizeof(SettingsShared) - offsetof(SettingsShared, rows)))
      return failReuse("settings shared state did not read back");
  }
  if (preserveTrampoline) {
    uint8_t trampBack[sizeof oldTrampoline] = {};
    if (!mem_.read(dataVa + offsetof(SettingsShared, trampoline), trampBack, sizeof trampBack) ||
        std::memcmp(trampBack, oldTrampoline, sizeof trampBack) != 0)
      return fail(Status::Refused, "settings trampoline did not read back");
  } else if (stockText_) {
    uint8_t trampBack[sizeof trampoline] = {};
    if (!mem_.read(dataVa + offsetof(SettingsShared, trampoline), trampBack, sizeof trampBack) ||
        std::memcmp(trampBack, trampoline, sizeof trampBack))
      return fail(Status::Refused, "settings trampoline did not read back");
  }

  if (!reusedText_) {
    uint8_t curText[8] = {};
    if (!mem_.read(addrs_.textLookup, curText, sizeof curText) ||
        std::memcmp(curText, origTextBytes_, sizeof curText) != 0)
      return fail(Status::Refused, "text lookup entry changed before patching");
    uint8_t patched[8] = {};
    patched[0] = 0xE9;
    std::memcpy(patched + 1, &relText, sizeof relText);
    std::memcpy(patched + 5, origText + 5, 3);
    std::memcpy(patchedTextBytes_, patched, sizeof patched);
    uint8_t back[8] = {};
    const bool ok = mem_.write(addrs_.textLookup, patched, sizeof patched) &&
                    mem_.read(addrs_.textLookup, back, sizeof back) && !std::memcmp(back, patched, sizeof back);
    if (!ok) {
      restoreHook(addrs_.textLookup, origText, "text lookup entry");
      return fail(Status::Refused, "text lookup patch did not read back: original bytes written back");
    }
    patchedText_ = true;
  } else {
    std::memcpy(patchedTextBytes_, origText, sizeof origText);
  }

  if (!reusedTab_) {
    uint8_t curTab[8] = {};
    if (!mem_.read(addrs_.tabPopulate, curTab, sizeof curTab) ||
        std::memcmp(curTab, origTabBytes_, sizeof curTab) != 0) {
      if (patchedText_) restoreHook(addrs_.textLookup, origTextBytes_, "text lookup entry");
      patchedText_ = false;
      return fail(Status::Refused,
                  "tab populate entry changed before patching: original bytes written back");
    }
    uint8_t patched[8] = {};
    patched[0] = 0xE8;
    std::memcpy(patched + 1, &relTab, sizeof relTab);
    std::memcpy(patched + 5, origTab + 5, 3);
    std::memcpy(patchedTabBytes_, patched, sizeof patched);
    const bool wrote = mem_.write(addrs_.tabPopulate, patched, sizeof patched);
    uint8_t back[8] = {};
    const bool ok = wrote && mem_.read(addrs_.tabPopulate, back, sizeof back) &&
                    !std::memcmp(back, patched, sizeof back);
    if (!ok) {
      restoreHook(addrs_.tabPopulate, origTab, "tab populate entry");  // we attempted the patch: put it back
      if (patchedText_) restoreHook(addrs_.textLookup, origTextBytes_, "text lookup entry");
      patchedTab_ = false;
      patchedText_ = false;
      return fail(Status::Refused, "tab populate patch did not read back: original bytes written back");
    }
    patchedTab_ = true;
  } else {
    std::memcpy(patchedTabBytes_, origTab, sizeof origTab);
  }

  const uint32_t one = 1;
  uint32_t enabledBack = 0;
  const bool enabledOk = mem_.write(dataVa + offsetof(SettingsShared, enabled), &one, sizeof one) &&
                         mem_.read(dataVa + offsetof(SettingsShared, enabled), &enabledBack, sizeof enabledBack) &&
                         enabledBack == 1;
  if (!enabledOk) {
    const bool disabled = disableAndVerify();
    if (sleepQuiesce) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (disabled) {
      if (patchedTab_) restoreHook(addrs_.tabPopulate, origTabBytes_, "tab populate entry");
      if (patchedText_) restoreHook(addrs_.textLookup, origTextBytes_, "text lookup entry");
    } else {
      logf("settings menu: could not re-disable stub after failed enable");
    }
    patchedTab_ = false;
    patchedText_ = false;
    return fail(Status::Refused, "settings state could not be enabled");
  }

  status_ = Status::Active;
  lastError_.clear();
  nextPoll_ = 0;
  logf("settings menu: on (Audio tab, %u rows, text lookup %s, tab populate %s)", unsigned(rows_.size()),
       chainedTextLookup_ ? "chained" : (reusedText_ ? "reused" : "patched"),
       chainedTabPopulate_ ? "chained" : (reusedTab_ ? "reused" : "patched"));
  return true;
}

bool SettingsMenu::step(double now, const SettingsValues& hostLive, SettingsValues& outChanged,
                        uint32_t* outMask) {
  if (outMask) *outMask = 0;
  if (status_ != Status::Active) return false;
  if (now > 0 && now < nextPoll_) return false;
  nextPoll_ = now + 0.1;

  // A tearing-down game can return zeros for values[] before the sink
  // notices it gone. Validate the header before reading values, and again
  // after, so a mid-step teardown cannot look like user edits.
  uint32_t hdr[2] = {};
  if (!mem_.read(dataVa(), hdr, sizeof hdr) || hdr[0] != SR_SETTINGS_MAGIC || hdr[1] != 1) return false;

  uint32_t counters[3] = {};
  uint32_t audioCalls = 0;
  if (mem_.read(dataVa() + offsetof(SettingsShared, popCalls), counters, sizeof counters)) {
    audioCalls = counters[1];
    if (counters[1] > seenAudioCalls_) {
      logf("settings menu: Audio tab populated (pop=%u audio=%u textHits=%u)", counters[0], counters[1],
           counters[2]);
      seenPopCalls_ = counters[0];
      seenAudioCalls_ = counters[1];
      seenUnmatched_ = 0;
    } else if (seenPopCalls_ == 0 && counters[0] > 0) {
      logf("settings menu: tab populate seen (pop=%u audio=%u textHits=%u)", counters[0], counters[1],
           counters[2]);
      seenPopCalls_ = counters[0];
    }
    if (opts_.captureUnmatched && counters[1] > 0) {
      uint32_t unmatchedIdx = 0;
      if (mem_.read(dataVa() + offsetof(SettingsShared, unmatchedIdx), &unmatchedIdx, sizeof unmatchedIdx)) {
        const uint32_t capped = unmatchedIdx > 16 ? 16 : unmatchedIdx;
        if (capped > seenUnmatched_) {
          uint32_t ring[16] = {};
          if (mem_.read(dataVa() + offsetof(SettingsShared, unmatchedRing), ring, sizeof ring)) {
            const uint32_t count = capped - seenUnmatched_;
            std::string msg =
                "settings menu: unmatched text hashes (" + std::to_string(count) + "):";
            const char* digits = "0123456789abcdef";
            for (uint32_t i = seenUnmatched_; i < capped; ++i) {
              msg += " 0x";
              for (int shift = 28; shift >= 0; shift -= 4) msg += digits[(ring[i] >> shift) & 0xFu];
            }
            logf("%s", msg.c_str());
            seenUnmatched_ = capped;
          }
        }
      }
    }
  }

  const uint64_t valuesVa = dataVa() + offsetof(SettingsShared, values);
  int32_t gameVals[SR_SETTINGS_MAX_ROWS] = {};
  if (!mem_.read(valuesVa, gameVals, sizeof gameVals)) return false;

  uint32_t hdr2[2] = {};
  if (!mem_.read(dataVa(), hdr2, sizeof hdr2) || hdr2[0] != SR_SETTINGS_MAGIC || hdr2[1] != 1) return false;

  bool changed = false;
  for (size_t i = 0; i < rows_.size(); ++i) {
    const RowInfo& r = rows_[i];
    const int32_t raw = gameVals[i];
    // GTA writes 1 byte to a BOOL row (+0x50): only the low byte is the value.
    const int32_t gameVal = r.memberType == SR_TYPE_BOOL ? ((raw & 0xFF) != 0 ? 1 : 0) : raw;
    // Only a populated Audio tab could have legitimately changed values[].
    // With audioCalls == 0, fall through to the host-side sync below.
    if (audioCalls > 0 && gameVal != lastSynced_[i]) {
      const int32_t clamped = clampVal(gameVal, r.minVal, r.maxVal);
      assignValue(outChanged, r.kind, clamped);
      if (outMask) {
        switch (r.kind) {
          case RowKind::Volume: *outMask |= kChangedVolume; break;
          case RowKind::SpotifyGain: *outMask |= kChangedBoostDb; break;
          case RowKind::LocalGain: *outMask |= kChangedMusicBoostDb; break;
          case RowKind::AirPlayGain: *outMask |= kChangedAirPlayBoostDb; break;
          case RowKind::SpotifyInput: *outMask |= kChangedSpotifyInput; break;
          case RowKind::LocalInput: *outMask |= kChangedLocalInput; break;
          case RowKind::DlnaInput: *outMask |= kChangedDlnaInput; break;
          case RowKind::AirPlayInput: *outMask |= kChangedAirPlayInput; break;
          case RowKind::CoverSource: *outMask |= kChangedCoverSource; break;
          case RowKind::WheelIcon: *outMask |= kChangedWheelIcon; break;
          case RowKind::WheelHint: *outMask |= kChangedWheelHint; break;
          case RowKind::LiveLabel: *outMask |= kChangedLiveLabel; break;
        }
      }
      lastSynced_[i] = clamped;
      changed = true;
      if (clamped != raw) {
        const int32_t back = clamped;
        mem_.write(valuesVa + i * sizeof(int32_t), &back, sizeof back);
      }
    } else {
      const int32_t hostVal = valueOf(hostLive, r.kind);
      if (hostVal != lastSynced_[i]) {
        const int32_t clamped = clampVal(hostVal, r.minVal, r.maxVal);
        mem_.write(valuesVa + i * sizeof(int32_t), &clamped, sizeof clamped);
        lastSynced_[i] = clamped;
      }
    }
  }
  return changed;
}

void SettingsMenu::remove(bool sleepDrain) {
  if (status_ != Status::Active) return;
  const uint64_t dataVa = this->dataVa();
  const uint32_t zero = 0;
  mem_.write(dataVa + offsetof(SettingsShared, enabled), &zero, sizeof zero);
  if (sleepDrain) std::this_thread::sleep_for(std::chrono::milliseconds(50));

  // Tab populate first, then text lookup. A hook somebody else has since
  // replaced is left intact: restoring over it would break their chain.
  const auto restore = [this](uint64_t addr, const uint8_t patchedBytes[8], const uint8_t orig[8], bool didPatch,
                              const char* name) {
    if (!didPatch) return;
    uint8_t cur[8] = {};
    if (!mem_.read(addr, cur, sizeof cur)) {
      logf("settings menu: %s entry unreadable on remove: left alone", name);
      return;
    }
    if (std::memcmp(cur, patchedBytes, sizeof cur)) {
      logf("settings menu: %s entry is someone else's now: left alone", name);
      return;
    }
    if (!mem_.write(addr, orig, 8)) logf("settings menu: %s entry restore failed", name);
  };
  restore(addrs_.tabPopulate, patchedTabBytes_, origTabBytes_, patchedTab_, "tab populate");
  restore(addrs_.textLookup, patchedTextBytes_, origTextBytes_, patchedText_, "text lookup");

  status_ = Status::Removed;
  logf("settings menu: off");
}

SettingsStats SettingsMenu::stats() const {
  SettingsStats s;
  const uint64_t base = dataVa() + offsetof(SettingsShared, popCalls);
  mem_.read(base, &s.popCalls, sizeof s.popCalls);
  mem_.read(base + offsetof(SettingsShared, audioCalls) - offsetof(SettingsShared, popCalls), &s.audioCalls,
            sizeof s.audioCalls);
  mem_.read(base + offsetof(SettingsShared, textHits) - offsetof(SettingsShared, popCalls), &s.textHits,
            sizeof s.textHits);
  mem_.read(base + offsetof(SettingsShared, resetCalls) - offsetof(SettingsShared, popCalls), &s.resetCalls,
            sizeof s.resetCalls);
  return s;
}

}  // namespace sr
