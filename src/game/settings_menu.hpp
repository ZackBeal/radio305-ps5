// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Radio 305 rows in the game's own Settings menu (Audio tab): the payload
// fills the shared state and text table in its block (settings/settings_abi.h),
// patches the tab populate and text lookup entries to branch to the settings
// stub, and the stub appends our rows when the Audio tab is populated.
//
// Install is guarded the way no_track.hpp is: both hook sites are validated
// before either is patched, the stub and text are written and read back
// before any game code changes, each patch is one 8-byte write that is read
// back, and a failed second patch rolls the first one back. Status::Retryable
// means the game is not ready yet (pool, attribute hashes or text vtable
// missing); Status::Refused means the bytes we found are not ones we may
// patch. An entry that already jumps to our stub is reused (its saved
// original must still be there); an entry that jumps elsewhere is chained
// (our stub calls it as the original). remove() disables the stub, waits for
// in-flight calls to drain, and puts our original bytes back only where the
// entry still holds exactly the patch we wrote.
#include <cstdint>
#include <string>
#include <vector>

#include "settings/settings_abi.h"

namespace sr {

class GameMemory;

struct SettingsAddrs {
  uint64_t textLookup = 0;        // base + settings.text_lookup
  uint64_t tabHashOff = 0;        // settings.tab_hash_off (offset, e.g. 0x22C)
  uint64_t tabPopulate = 0;       // base + settings.tab_populate
  uint64_t tabEnumFn = 0;         // base + settings.tab_enum_fn
  uint64_t addRow = 0;            // base + settings.add_row
  uint64_t rowPool = 0;           // base + settings.row_pool
  uint64_t commitRet = 0;         // base + settings.commit_ret
  uint64_t rowVtable = 0;         // base + settings.row_vtable
  uint64_t textObjectVtable = 0;  // base + text_object_vtable
  uint64_t attrGlobals[SR_ATTR_COUNT] = {};  // base + settings.attr_* in SR_ATTR_* order
  bool complete() const;  // all pointers non-zero, tabHashOff > 0 && tabHashOff < 0x10000
};

struct SettingsValues {
  int32_t volume = 100;          // 0..100
  int32_t boostDb = 0;           // -24..+18
  int32_t musicBoostDb = 0;      // -24..+18
  int32_t airplayBoostDb = 6;    // -24..+18
  bool spotifyInput = true;      // spotify=1|0
  bool localInput = true;        // music=1|0
  bool dlnaInput = false;        // dlna=1|0
  bool airplayInput = false;     // airplay=1|0
  bool wheelIcon = true;         // wheel_icon=1|0
  int32_t wheelHint = 2;  // 0=Off, 1=Minimal, 2=Auto, 3=Always.
  int32_t liveLabel = 2;         // 0=Off, 1=Watch, 2=Active
  int32_t coverSource = 0;       // 0=None, 1=Deezer, 2=MusicBrainz
};

struct SettingsMenuOptions {
  bool hasOnlineCovers = true;
  bool captureUnmatched = false;
};

struct SettingsStats {
  uint32_t popCalls = 0, audioCalls = 0, textHits = 0, resetCalls = 0;
};

class SettingsMenu {
 public:
  static constexpr uint32_t kChangedVolume = 1u << 0;
  static constexpr uint32_t kChangedBoostDb = 1u << 1;
  static constexpr uint32_t kChangedMusicBoostDb = 1u << 2;
  static constexpr uint32_t kChangedSpotifyInput = 1u << 3;
  static constexpr uint32_t kChangedLocalInput = 1u << 4;
  static constexpr uint32_t kChangedDlnaInput = 1u << 5;
  static constexpr uint32_t kChangedWheelIcon = 1u << 6;
  static constexpr uint32_t kChangedWheelHint = 1u << 7;
  static constexpr uint32_t kChangedLiveLabel = 1u << 8;
  static constexpr uint32_t kChangedCoverSource = 1u << 9;
  static constexpr uint32_t kChangedAirPlayInput = 1u << 10;
  static constexpr uint32_t kChangedAirPlayBoostDb = 1u << 11;

  enum class Status { Idle, Active, Retryable, Refused, Removed };

  SettingsMenu(GameMemory& mem, uint64_t blockBase, SettingsAddrs addrs, SettingsValues initial,
               SettingsMenuOptions opts = {});
  ~SettingsMenu() = default;  // caller calls remove() explicitly while mem is alive

  // True on Active. Status::Retryable if pool/attrs not ready yet, Refused on bad bytes/reach.
  bool install(bool sleepQuiesce = true);
  // Polls the game-side values (rate limited to 0.1 s). A game-side change is clamped and
  // stored into outChanged (returns true); a host-side change is written back to the game.
  bool step(double now, const SettingsValues& hostLive, SettingsValues& outChanged,
            uint32_t* outMask = nullptr);
  void remove(bool sleepDrain = true);

  Status status() const { return status_; }
  const char* lastError() const { return lastError_.c_str(); }
  SettingsStats stats() const;
  bool chainedTabPopulate() const { return chainedTabPopulate_; }
  bool chainedTextLookup() const { return chainedTextLookup_; }

  static uint32_t joaat(const char* s);  // lowercase RAGE joaat

 private:
  enum class RowKind {
    Volume,
    SpotifyGain,
    LocalGain,
    AirPlayGain,
    SpotifyInput,
    LocalInput,
    DlnaInput,
    AirPlayInput,
    CoverSource,
    WheelIcon,
    WheelHint,
    LiveLabel
  };
  struct RowInfo {
    RowKind kind;
    std::string title;
    std::string desc;
    uint8_t memberType;
    uint8_t widgetKind;
    uint32_t sortKey;
    int32_t minVal;
    int32_t maxVal;
    int32_t stepVal;
    uint32_t widgetAux = 0;
  };

  uint64_t codeVa() const { return blockBase_ + SR_OFF_SETTINGS_CODE; }
  uint64_t dataVa() const { return blockBase_ + SR_OFF_SETTINGS_DATA; }
  uint64_t textVa() const { return blockBase_ + SR_OFF_SETTINGS_TEXT; }

  static int32_t valueOf(const SettingsValues& v, RowKind kind);
  static void assignValue(SettingsValues& v, RowKind kind, int32_t value);

  GameMemory& mem_;
  uint64_t blockBase_;
  SettingsAddrs addrs_;
  SettingsMenuOptions opts_;
  std::vector<RowInfo> rows_;
  int32_t lastSynced_[SR_SETTINGS_MAX_ROWS] = {};
  double nextPoll_ = 0;
  uint32_t seenPopCalls_ = 0;
  uint32_t seenAudioCalls_ = 0;
  uint32_t seenUnmatched_ = 0;
  Status status_ = Status::Idle;
  std::string lastError_;
  bool chainedTabPopulate_ = false;
  bool chainedTextLookup_ = false;
  bool reusedTab_ = false;
  bool reusedText_ = false;
  bool stockText_ = false;
  bool patchedTab_ = false;
  bool patchedText_ = false;
  uint8_t origTabBytes_[8] = {};
  uint8_t origTextBytes_[8] = {};
  uint8_t patchedTabBytes_[8] = {};
  uint8_t patchedTextBytes_[8] = {};
};

}  // namespace sr
