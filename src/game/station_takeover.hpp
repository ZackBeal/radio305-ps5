// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Takes over one of the game's radio stations for our audio, with data writes plus the "no track"
// hook (docs/gta6-radio-re.md: unlock, name, now-playing):
//
//  - unlock (engine-owned sort): a hidden station's asset gets its flags changed (owned bits only),
//    its order raised above the visible stations, its effect set to stereo, and the station's
//    reception set to 1.0. Then one byte (1) goes to the manager's list-dirty flag and the GAME
//    re-sorts its own list and recounts the wheel. We never shift the list or write the wheel
//    count ourselves. Only with the wheel closed. Undo restores only the owned bits and the
//    original order and effect, then asks for the same re-sort.
//  - phases: Idle, PendingApply (re-apply after the station dropped off the wheel), PendingSort
//    (waiting for the game to put the station back on the wheel; re-validates the asset flags,
//    retried after 2 s, at most 3 times, then backed off 10 s before applying again) and Ready (on
//    the wheel; a 1 s invariant check repairs the owned flag bits, rate limited to 5 repairs per
//    60 s, deferred while the radio wheel is open).
//  - the originals are captured once and kept in the persisted record (block + kOffState, magic
//    "TKV2") until the unlock is undone. The record is cleared only when both the name and the
//    unlock are restored. A record from an earlier build ("TKOV") is migrated once.
//  - evict hook: armed once the station is ours (EvictHook), disarmed when the station or its asset
//    changes, on release and on undo. Mandatory for Thrillbilly (the station is never Active
//    without it); optional for other hashes.
//  - name: the station's text objects point at our string "channel~n~title~n~artist". Two
//    buffers in our block: the new text goes into the spare one, then one pointer write per
//    object switches over, so the game never draws a half-written string.
//  - now-playing line: NoTrackHook answers "no track" for this station, so the game's own song
//    for it never shows under our text.
//
// step() makes all of this true and keeps it true (idempotent; a cheap re-check once a second).
// It runs on the thread that feeds the audio, so nothing in it may stall: the text lookup goes in
// slices (kScanSlice stores per call; at start, every 2 minutes, and when an object goes away).
// undo() puts everything back.
//
// Another mod already managing the station (the hook's entry holds someone else's bytes, as
// VI-Patch's does): step() stands aside and writes nothing. If that mod hooks in while the station
// is ours (mid-session), step() first puts back what is ours: the name text at once, the unlock
// once the radio wheel is closed (Status::SteppedAside meanwhile; the hook is theirs now and stays).
// A station the game itself shows on the wheel is used as it is (name + hook only; the list and the
// flags are never touched).
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "evict_hook.hpp"
#include "no_track.hpp"
#include "song_line.hpp"
#include "text_store.hpp"

namespace sr {

class GameMemory;

struct TakeoverAddrs {  // absolute addresses (module base + signature value) and field offsets
  uint64_t mgrGlobal = 0;  // radio_mgr: the global holding the radio manager pointer
  uint32_t count = 0, list = 0, wheel = 0, callbacks = 0, asset = 0;
  uint32_t listDirty = 0;  // radio_mgr.list_dirty (+0x978)
  uint32_t reception = 0;  // station.reception (+0x64C)
  uint64_t currentTrack = 0;  // station_current_track
  bool enableNoTrack = true;  // false: never install the no-track hook (still checks for foreign hooks)
  uint64_t textVtable = 0;    // module base + text_object_vtable
  TextStoreAddrs text;
  EvictAddrs evict{};         // emitter vtable +0x20 reception hook
};

class StationTakeover {
 public:
  // In our block: two text buffers, the no-track stub, our saved state.
  static constexpr uint64_t kOffText0 = 0x30000, kOffText1 = 0x30400, kTextMax = 0x400;
  static constexpr uint64_t kOffStub = 0x38000, kOffState = 0x38200;
  static constexpr unsigned kMaxTextObjects = 8;
  static constexpr unsigned kMaxText = kMaxTextObjects;
  static constexpr unsigned kScanSlice = 24;      // live text stores per step() (~5 ms on the console)
  static constexpr double kRescanS = 120;
  static constexpr uint32_t kThrillbillyHash = 0xFD094486u;

  enum class Status { Waiting, Active, SteppedAside };

  StationTakeover(GameMemory& mem, const TakeoverAddrs& a, uint64_t block, uint32_t stationHash,
                  const SongLineAddrs* songLine = nullptr);

  // What our station shows. Sink thread only (step() writes it to the game). hint: our own line
  // under an empty one, kept as it is (game markup allowed, e.g. ~INPUT_SCRIPT_RT~ glyphs).
  void setText(const std::string& channel, const std::string& title, const std::string& artist,
               const std::string& hint = "");
  Status step(double now);
  // Everything back: text pointers, the hook, the unlock (waits up to wheelWaitS for the wheel
  // to be closed; if it stays open the station stays on the wheel, playing its own music).
  // The record stays if anything could not be restored.
  void undo(double wheelWaitS, const std::function<void(double)>& sleepFor);
  const char* why() const { return why_; }
  uint64_t station() const { return st_; }
  bool songLineOurs() const { return songLayout_; }
  bool songLineChanged() const { return songChanged_; }  // since the last step()

  // "channel~n~title~n~artist[~n~~n~hint]"; channel, title and artist made safe for the game's
  // text format ('~' starts its markup).
  static std::string format(const std::string& channel, const std::string& title, const std::string& artist,
                            const std::string& hint = "");

  struct Text {
    uint64_t object = 0, original = 0;  // original 0 = unknown (never written back)
  };

  // Our persisted record, version 2 (magic "TKV2"). No reception snapshot: undo never restores
  // a stale reception value.
  struct Saved {
    char magic[4] = {'T', 'K', 'V', '2'};
    uint8_t version = 2, unlocked = 0, origFlags = 0, ownedMask = 0;
    uint32_t hash = 0, origOrder = 0, origEffect = 0, nText = 0;
    uint64_t station = 0, asset = 0;
    Text texts[kMaxText]{};
    // All zeros in the magic: no record (what a finished restore leaves in the block).
    static Saved blank() {
      Saved s;
      for (char& c : s.magic) c = 0;
      return s;
    }
  };
  static_assert(kOffState + sizeof(Saved) <= SongLine::kOffState);
  static_assert(kOffState + sizeof(Saved) <= EvictHook::kOffStub);
  static_assert(kOffText1 + kTextMax <= SongLine::kOffText && SongLine::kOffText + 4 * SongLine::kTextSize <= kOffStub);

 private:
  // Earlier build's record ("TKOV"), kept for the one-time migration. Exact previous layout.
  struct SavedV1 {
    char magic[4];  // "TKOV"
    uint32_t hash;
    uint64_t station;
    uint32_t unlocked, origIndex, wheelAfter, origOrder, origEffect;
    uint8_t origFlags, active, pad[2];
    uint32_t nText, pad2;
    uint64_t textObj[kMaxTextObjects], textOrig[kMaxTextObjects];
  };
  static_assert(sizeof(SavedV1) == 176, "legacy TKOV layout");

  enum class Phase { Idle, PendingApply, PendingSort, Ready };

  struct Mgr {
    uint64_t ptr = 0;
    uint32_t count = 0, wheel = 0;
    int index = -1;
    uint64_t station = 0, asset = 0;
  };
  bool readMgr(Mgr& g);
  bool wheelOpen(uint64_t mgr);
  bool ownership(const Mgr& g, double now);  // false: waiting (the rest of step() waits too)
  bool unlock(const Mgr& g, double now);     // capture (first time only) + engine-owned sort request
  bool pickOrder(const Mgr& g, uint32_t& no);
  void pendingSort(const Mgr& g, double now);
  void repair(const Mgr& g, double now);
  bool undoUnlock(const Mgr& g);             // true: nothing of ours is owed in the asset any more
  bool evictRemove();                        // false: the hook could not be removed (keep the unlock)
  bool armEvict(const Mgr& g, double now);   // true: armed; false: refused or backing off
  bool disarmEvict();                        // false: disarm still pending (retry next step)
  bool restoreTexts(int& back);              // true when no text object is left on our buffers
  bool loadState();                          // false: block state unreadable, retry next step
  bool migrate(const Mgr& g);  // false: transient read failure, retry next step
  bool release(const Mgr& g);  // another mod took over: ours back; false = the unlock waits for the wheel
  void adopt(const std::vector<uint64_t>& objs);
  void pointAll();
  bool writeText();
  bool save();
  Status stepStation(double now);
  uint64_t buf(int i) const { return block_ + (i ? kOffText1 : kOffText0); }
  const char* wait(const char* r) { return whyStore_.clear(), why_ = r; }
  const char* wait(const std::string& r) { whyStore_ = r; return why_ = whyStore_.c_str(); }

  GameMemory& m_;
  TakeoverAddrs a_;
  uint64_t block_;
  uint32_t hash_;
  NoTrackHook hook_;
  TextObjectScan scan_;
  Saved s_ = Saved::blank();
  SavedV1 legacy_{};
  bool hasLegacy_ = false;
  Phase phase_ = Phase::Idle;
  double sortSince_ = 0;
  unsigned sortRetries_ = 0;
  double sortBackoffSince_ = 0;  // nonzero while PendingSort waits out its 10 s backoff
  std::vector<double> repairs_;   // times of the recent invariant repairs
  bool repairBackoff_ = false;
  bool repairWheelLogged_ = false;  // deferred repair while the wheel is open, logged once
  int unsupported_ = -1;          // last flags logged as unsupported (once per value)
  std::unique_ptr<EvictHook> evict_;
  std::string evictWhy_;
  bool evictDisarmPending_ = false;  // a prior disarm failed: retry until it succeeds
  bool evictRemoved_ = false;        // slots already restored by release() (skip repeated remove)
  double evictRetryAt_ = 0;          // next arm attempt after a refusal (10 s backoff)
  uint64_t evictTryStation_ = 0, evictTryAsset_ = 0;  // last target arm() was tried on
  uint64_t obsStation_ = 0, obsAsset_ = 0;            // observed station/asset (independent of s_)
  uint8_t textBuf_ = 0;  // the text buffer the station's objects show (not persisted: the next write goes to the other)
  uint64_t st_ = 0;
  int index_ = -1;  // the station's list index last time (the cheap check)
  std::string want_, shown_;
  std::optional<SongLine> songLine_;
  std::string fallback_, compact_;
  bool songLayout_ = false, songChanged_ = false;
  bool loaded_ = false, aside_ = false, active_ = false, releasing_ = false;
  double next_ = 0, nextScan_ = 0;
  const char* why_ = "not started";
  std::string whyStore_;  // stable storage for runtime wait() strings
};

}  // namespace sr
