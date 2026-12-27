// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "native_sink.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <exception>

#include "../art/bc7.hpp"
#include "../art/cover_art.hpp"
#include "../art/no_artwork.hpp"
#include "../game/evict_hook.hpp"
#include "../game/mixer/mixer_bin.h"
#include "../health_snapshot.hpp"
#include "../heartbeat.hpp"
#include "../platform/platform.hpp"

namespace sr {

namespace {

static_assert(SongLine::kOffState + 0x100 <= StationIcon::kOffState);
static_assert(EvictHook::kOffEnd <= NativeSink::kOffTag);

double steadyNow() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Binds the SPSC sink-log producer slot for the lifetime of the sink thread.
struct SinkLogProducerGuard {
  SinkLogProducerGuard() { bindSinkLogProducerThread(); }
  ~SinkLogProducerGuard() { unbindSinkLogProducerThread(); }
};

// Strips a trailing " (paused)" suffix (the paused display marker), leaving the
// exact channel/folder/DLNA name otherwise intact.
std::string stripPausedSuffix(const std::string& name) {
  static constexpr const char kPaused[] = " (paused)";
  constexpr size_t kPausedLen = sizeof(kPaused) - 1;
  if (name.size() > kPausedLen && name.compare(name.size() - kPausedLen, kPausedLen, kPaused) == 0)
    return name.substr(0, name.size() - kPausedLen);
  return name;
}

// The health snapshot's input= comes from the channel's display name: strip a
// " (paused)" suffix and recognise the known input names; every music folder
// (local root or subfolder) is "local".
const char* channelInputName(const std::string& name) {
  const std::string n = stripPausedSuffix(name);
  std::string low;
  low.reserve(n.size());
  for (const unsigned char c : n) low.push_back(char(std::tolower(c)));
  if (low.find("spotify") != std::string::npos) return "spotify";
  if (low.find("dlna") != std::string::npos) return "dlna";
  if (low.find("airplay") != std::string::npos) return "airplay";
  return "local";
}

}  // namespace

void NativeSink::sleepS(double s) { mapper_.sleep(s); }

// Picks the signature table for the running game: the first whose live checks match. Tables
// without checks require an explicit opt-in. A table whose checks fail is never used.
bool NativeSink::chooseSigs() {
  if (!sigsOrigin_.empty()) return true;
  if (sigsRefused_) return false;
  const SigTable* unchecked = nullptr;
  std::string others;
  for (const auto& t : tables_) {
    const auto v = t.values.verify(mem_, kModuleBase);
    using K = SigValues::Verdict::Kind;
    if (v.kind == K::Unreadable) return false;  // the game isn't readable yet: decide later
    if (v.kind == K::Match) {
      if (!others.empty()) logSinkAsync(LogLevel::Info, "native: signatures:%s", others.c_str());
      logSinkAsync(LogLevel::Info, "native: signatures: %s (%d of %d live checks match)", t.origin.c_str(), v.matched, v.total);
      sigs_ = t.values;
      sigsOrigin_ = t.origin;
      sigsHaveChecks_ = v.total > 0;
      return true;
    }
    if (v.kind == K::NoChecks) {
      if (allowUnchecked_ && !unchecked && t.values.size()) unchecked = &t;
      if (!allowUnchecked_) logSinkAsync(LogLevel::Info, "native: signatures: %s skipped (no live checks)", t.origin.c_str());
      continue;
    }
    char b[160];
    std::snprintf(b, sizeof b, " %s is for another game version (%d of %d live checks match);", t.origin.c_str(),
                  v.matched, v.total);
    others += b;
  }
  if (!others.empty()) logSinkAsync(LogLevel::Info, "native: signatures:%s", others.c_str());
  if (unchecked) {
    logSinkAsync(LogLevel::Info, "native: signatures: %s has no live checks: using it because sigs_unchecked=1", unchecked->origin.c_str());
    sigs_ = unchecked->values;
    sigsOrigin_ = unchecked->origin;
    sigsHaveChecks_ = false;
    return true;
  }
  logSinkAsync(LogLevel::Info, "native: no signature table fits this game version: not installing (built for %s; a gta6-sigs.txt from "
       "sigscan export adds another version)", builtinSigsName());
  notify(std::string("Radio 305: this GTA VI version isn't supported (built for ") + builtinSigsName() + ")");
  sigsRefused_ = true;
  return false;
}

bool NativeSink::resolve() {
  if (resolved_) return true;
  if (!chooseSigs()) return false;
  const struct {
    const char* n;
    uint64_t* v;
  } need[] = {{"wave_player_vtable", &a_.vt}, {"wave_player_generate", &a_.gen}, {"mixer", &a_.mixer},
              {"mixer.pool", &a_.pool},       {"audio_engine", &a_.engine},     {"audio_engine.tick", &a_.tick},
              {"radio_mgr", &a_.mgr},         {"radio_mgr.count", &a_.count},   {"radio_mgr.list", &a_.list},
              {"station.asset", &a_.asset},   {"image.bss_end", &a_.bssEnd},    {"import.sceKernelMprotect", &a_.gotMprot},
              {"import.__error", &a_.gotErr}};
  for (const auto& x : need)
    if (!sigs_.get(x.n, *x.v)) {
      logSinkAsync(LogLevel::Info, "native: signature value '%s' missing (gta6-sigs.txt from sigscan export)", x.n);
      return false;
    }
  if (takeover_) {
    const struct {
      const char* n;
      uint64_t* v;
    } tk[] = {{"radio_mgr.wheel", &a_.wheel},          {"radio_mgr.callbacks", &a_.callbacks},
              {"station_current_track", &a_.currentTrack}, {"text_store.count", &a_.tCount},
              {"text_store.bitmap", &a_.tBitmap},      {"text_store.pool", &a_.tPool},
              {"text_store.stride", &a_.tStride},      {"pad0", &a_.pad0},
              {"pad.held", &a_.padHeld},               {"callback_vtable", &a_.cbVtable},
              {"radio_mgr.tuned", &a_.tuned},           {"text_object_vtable", &a_.textVtable},
              {"radio_mgr.list_dirty", &a_.listDirty}};
    for (const auto& x : tk)
      if (!sigs_.get(x.n, *x.v)) {
        logSinkAsync(LogLevel::Info, "native: signature value '%s' missing (the station takeover needs a newer gta6-sigs.txt)", x.n);
        return false;
      }
    // Station geofence protection (reception + emitter vtables + their immutable slot values):
    // required for Thrillbilly so we never run it without geofence protection; optional for
    // other stations (a missing value only disables the protection, logged once here).
    {
      const bool thrillbilly = hash_ == kStationHash;
      const struct {
        const char* n;
        uint64_t* v;
      } gf[] = {{"station.reception", &a_.reception}, {"emitter.veh_vtable", &a_.vehVt},
                {"emitter.veh_evict", &a_.vehEvict},   {"emitter.port_vtable", &a_.portVt},
                {"emitter.port_evict", &a_.portEvict}, {"emitter.evict_slot", &a_.evictSlot}};
      bool addrsOk = true;
      for (const auto& x : gf)
        if (!sigs_.get(x.n, *x.v)) {
          addrsOk = false;
          if (thrillbilly) {
            logSinkAsync(LogLevel::Info, "native: signature value '%s' missing (Thrillbilly geofence protection needs it; refresh gta6-sigs.txt)",
                 x.n);
            return false;
          }
          logSinkAsync(LogLevel::Info, "native: signature value '%s' missing: no geofence protection for station %08x", x.n, hash_);
        }
      auto findCheck = [this](uint64_t rva, uint64_t& out) {
        for (const auto& c : sigs_.checkEntries())
          if (c.first == rva) {
            out = kModuleBase + c.second;
            return true;
          }
        return false;
      };
      bool checksOk = addrsOk;
      for (int i = 0; addrsOk && i < 4; ++i) {
        if (!findCheck(a_.vehVt + uint64_t(i) * 8, a_.vehChecks[i]) ||
            !findCheck(a_.portVt + uint64_t(i) * 8, a_.portChecks[i])) {
          checksOk = false;
          break;
        }
      }
      if (!checksOk) {
        for (int i = 0; i < 4; ++i) a_.vehChecks[i] = a_.portChecks[i] = 0;
        if (thrillbilly) {
          logSinkAsync(LogLevel::Info, "native: immutable emitter slot checks missing (Thrillbilly geofence protection needs all 8; refresh "
               "gta6-sigs.txt)");
          return false;
        }
        if (addrsOk) logSinkAsync(LogLevel::Info, "native: immutable emitter slot checks missing: no geofence protection for station %08x", hash_);
      }
    }
    if (songLineOn_ && !loadTrackInfoAddrs(songLineAddrs_.track, kModuleBase, [this](const char* key, uint64_t& value) {
          if (sigs_.get(key, value)) return true;
          logSinkAsync(LogLevel::Info, "native: signature value '%s' missing: song_line disabled (refresh gta6-sigs.txt)", key);
          return false;
        }))
      songLineOn_ = false;
    // The icon (and live-label) signatures are optional and always resolved, whatever the
    // current settings, so both can be switched on live later: a missing value only disables
    // that feature (logged here), never the takeover.
    {
      const struct {
        const char* n;
        uint64_t* v;
      } ic[] = {{"radio_mgr.ui", &a_.ui},           {"radio_mgr.ui_count", &a_.uiCount}, {"icon_index.buckets", &a_.iconBuckets},
                {"icon_index.counts", &a_.iconCounts}, {"icon_index.pages", &a_.iconPages}, {"icon_slots", &a_.iconSlots},
                {"icon_texture_vtable", &a_.iconVt}};
      bool iconOk = true;
      for (const auto& x : ic)
        if (!sigs_.get(x.n, *x.v)) {
          logSinkAsync(LogLevel::Info, "native: signature value '%s' missing: no album art on the wheel icon", x.n);
          iconOk = false;
        }
      iconSigsOk_.store(iconOk);
    }
    // The settings menu signatures are optional too, and always resolved, whatever the
    // current settings, so the menu can be switched on live later: a missing value only
    // disables the menu (logged here), never the takeover. text_object_vtable (in tk[]
    // above, already required) is the last address the menu needs beyond these.
    {
      const struct {
        const char* n;
        uint64_t* v;
      } sm[] = {{"settings.text_lookup", &a_.setTextLookup}, {"settings.tab_hash_off", &a_.setTabHashOff},
                {"settings.tab_populate", &a_.setTabPopulate}, {"settings.tab_enum_fn", &a_.setTabEnumFn},
                {"settings.add_row", &a_.setAddRow},           {"settings.row_pool", &a_.setRowPool},
                {"settings.commit_ret", &a_.setCommitRet},     {"settings.row_vtable", &a_.setRowVtable},
                {"settings.attr_category", &a_.setAttrCategory}, {"settings.attr_section", &a_.setAttrSection},
                {"settings.attr_title", &a_.setAttrTitle},     {"settings.attr_desc", &a_.setAttrDesc},
                {"settings.attr_sort", &a_.setAttrSort},       {"settings.attr_widget", &a_.setAttrWidget},
                {"settings.attr_umin", &a_.setAttrUmin},       {"settings.attr_umax", &a_.setAttrUmax},
                {"settings.attr_ustep", &a_.setAttrUstep},     {"settings.attr_smin", &a_.setAttrSmin},
                {"settings.attr_smax", &a_.setAttrSmax},       {"settings.attr_sstep", &a_.setAttrSstep},
                {"settings.attr_nosave", &a_.setAttrNosave}};
      bool settingsOk = true;
      for (const auto& x : sm)
        if (!sigs_.get(x.n, *x.v)) {
          logSinkAsync(LogLevel::Info, "native: signature value '%s' missing: no Pause -> Settings menu", x.n);
          settingsOk = false;
        }
      settingsSigsOk_.store(settingsOk);
    }
    a_.events = 0;
    if (!sigs_.get("script_events", a_.events))
      logSinkAsync(LogLevel::Info, "native: signature value 'script_events' missing: no live label (the wheel shows a new song when reopened)");
  }
  // Each window must fit wholly inside its padding: the bss tail page after the bss end, or (only
  // for the audited image, cross-checked by its GOT entries and a checked signature file) the
  // RELRO segment's page padding.
  gaps_.clear();
  sharedGaps_ = 0;
  for (int i = 0; i < kGapChoices; ++i) {
    const uint64_t gap = gapFor(a_.bssEnd, i);
    if (!gap || gap > UINT64_MAX - kModuleBase - 0x100) continue;
    const bool tail = i < kBssGapChoices;
    if (!tail && (!sigsHaveChecks_ || a_.gotMprot != kAuditedGotMprotect || a_.gotErr != kAuditedGotError)) continue;
    const uint64_t lo = tail ? a_.bssEnd : kRelroFileEnd;
    const uint64_t hi = tail ? (a_.bssEnd + 0x3FFF) & ~0x3FFFull : kRelroMapEnd;
    if (gap < lo || gap + 0x100 > hi) continue;
    gaps_.push_back(kModuleBase + gap);
    if (tail) ++sharedGaps_;
  }
  if (gaps_.empty()) {
    logSinkAsync(LogLevel::Info, "native: no room for a bootstrap window (bss end %#llx)", (unsigned long long)a_.bssEnd);
    return false;
  }
  return resolved_ = true;
}

// The target station's sound id (station +0x8), from the radio manager's station list.
int NativeSink::targetSoundId() {
  uint64_t mgr = 0;
  uint32_t count = 0;
  if (!mem_.read(kModuleBase + a_.mgr, &mgr, 8) || !mgr || !mem_.read(mgr + a_.count, &count, 4) || !count ||
      count > 512)
    return -1;
  std::vector<uint64_t> list(count);
  if (!mem_.read(mgr + a_.list, list.data(), 8 * size_t(count))) return -1;
  for (uint64_t st : list) {
    uint64_t asset = 0;
    uint32_t hash = 0;
    uint16_t id = 0;
    if (st && mem_.read(st + a_.asset, &asset, 8) && asset && mem_.read(asset + 8, &hash, 4) && hash == hash_ &&
        mem_.read(st + 8, &id, 2))
      return id;
  }
  return -1;
}

bool NativeSink::isOurBlock(uint64_t b) {
  uint64_t tag[2] = {};
  if (mem_.read(b + kOffTag, tag, sizeof tag) && !std::memcmp(tag, kTag, 8) && tag[1] == b) return true;
  // Pre-tag legacy path: require full mixer-code byte-match AND state pointers; the
  // weak check (state pointers alone) could reuse a crashed partial install.
  std::vector<uint8_t> head(sizeof kMixer);
  uint64_t mixer = 0, engine = 0;
  return mem_.read(b, head.data(), head.size()) && std::memcmp(head.data(), kMixer, sizeof kMixer) == 0 &&
         mem_.read(b + kOffState + offsetof(MixerState, mixer), &mixer, 8) &&
         mem_.read(b + kOffState + offsetof(MixerState, engine), &engine, 8) && mixer == kModuleBase + a_.mixer &&
         engine == kModuleBase + a_.engine;
}

bool NativeSink::install(double now) {
  if (!resolve()) return false;
  auto why = [&](const char* r) {  // each reason once, until it changes
    if (lastWhy_ != r) logSinkAsync(LogLevel::Info, "native: not installed yet: %s", r);
    lastWhy_ = r;
    return false;
  };
  const int target = targetSoundId();
  if (target < 0) return why("radio not loaded (our station isn't in the list yet)");
  // 0xFFFF = no sound id yet (the station is listed before it's set up, e.g. early in a game start:
  // live 2026-12-10, our mixer then caught ~140 unrelated players a tick and silenced them).
  if (target == 0xFFFF) return why("our station has no sound id yet (the radio is still loading)");
  const uint64_t slotVa = kModuleBase + a_.vt;
  std::vector<uint64_t> blocks;
  for (int i = 0; i < kBlockChoices; ++i) blocks.push_back(kModuleBase + blockFor(a_.bssEnd, i));
  uint64_t old = 0;
  if (!mem_.read(slotVa, &old, 8) || !old) return why("wave player slot 0 unreadable");
  // Our mixer from an earlier run still installed (the payload died before uninstalling): take
  // it out of the chain first, so its block is never rewritten while the game runs it.
  if (std::find(blocks.begin(), blocks.end(), old) != blocks.end() && isOurBlock(old)) {
    uint64_t prev = 0;
    if (!mem_.read(old + kOffState + offsetof(MixerState, old), &prev, 8) || !prev)
      return why("slot 0 holds our block but its chain pointer is unreadable");
    logSinkAsync(LogLevel::Info, "native: an earlier mixer is still installed: unhooking it (chained to %#llx)", (unsigned long long)prev);
    mem_.write(slotVa, &prev, 8);
    sleepS(1);
    old = prev;
  }
  const bool isGen = old == kModuleBase + a_.gen;
  if (!isGen && !(old >= kModuleBase && old < kModuleBase + 0x10000000) && old < 0x100000000ull) {
    logSinkAsync(LogLevel::Info, "native: wave player slot 0 holds %#llx: unexpected, not installing", (unsigned long long)old);
    nextTry_ = now + 30;
    return false;
  }
  lastWhy_ = nullptr;

  BlockSpec spec;
  spec.slot = slotVa;
  spec.gaps = gaps_;
  spec.sharedGaps = sharedGaps_;
  spec.blocks = blocks;
  spec.ours = [this](uint64_t b) { return isOurBlock(b); };
  spec.size = kBlockSize;
  spec.gotMprotect = kModuleBase + a_.gotMprot;
  spec.gotError = kModuleBase + a_.gotErr;
  const uint64_t block = mapper_.map(spec);
  if (!block) {
    const std::string why = mapper_.why() ? mapper_.why() : "?";
    if (lastMapWhy_ != why)  // each reason once, until it changes
      logSinkAsync(LogLevel::Info, "native: no block in the game: %s%s", why.c_str(), mapper_.retryable() ? " (retrying)" : "");
    lastMapWhy_ = why;
    nextTry_ = now + (mapper_.retryable() ? 10 : 300);
    return false;
  }
  lastMapWhy_.clear();
  if (mapper_.reused()) logSinkAsync(LogLevel::Info, "native: reusing our block at %#llx", (unsigned long long)block);

  // A reused block that something still calls: another mod's hook (started after an earlier run
  // of ours) took our mixer as its "original". Installing in front of it would make
  // the two call each other forever. Stay behind it: refresh the mixer in place, slot untouched.
  if (mapper_.reused()) {
    uint32_t c0 = 0, c1 = 0;
    mem_.read(block + kOffState + offsetof(MixerState, calls), &c0, 4);
    sleepS(0.3);
    mem_.read(block + kOffState + offsetof(MixerState, calls), &c1, 4);
    if (c1 != c0) {
      std::vector<uint8_t> head(sizeof kMixer);
      uint64_t chain = 0;
      if (!mem_.read(block, head.data(), head.size()) || std::memcmp(head.data(), kMixer, sizeof kMixer) ||
          !mem_.read(block + kOffState + offsetof(MixerState, old), &chain, 8) || !chain) {
        logSinkAsync(LogLevel::Info, "native: an older mixer in our block is still called by %#llx: not touching it (restart the game)",
             (unsigned long long)old);
        nextTry_ = now + 300;
        return false;
      }
      const uint32_t tgt = uint32_t(target), on = 1;
      const float g = float(volume_.load()) / 100.0f / 32768.0f;
      const uint64_t mixerVa = kModuleBase + a_.mixer, engineVa = kModuleBase + a_.engine;
      uint32_t rpos = 0;
      mem_.read(block + kOffState + offsetof(MixerState, rpos), &rpos, 4);
      mem_.write(block + kOffState + offsetof(MixerState, mixer), &mixerVa, 8);
      mem_.write(block + kOffState + offsetof(MixerState, engine), &engineVa, 8);
      mem_.write(block + kOffState + offsetof(MixerState, target), &tgt, 4);
      mem_.write(block + kOffState + offsetof(MixerState, gain), &g, 4);
      mem_.write(block + kOffState + offsetof(MixerState, wpos), &rpos, 4);  // empty ring
      {  // publish the tag before enabling the mixer: a failed tag write leaves block_ == 0 cleanly
        uint64_t tag[2] = {0, block}, back[2] = {};
        std::memcpy(tag, kTag, 8);
        if (!mem_.write(block + kOffTag, tag, sizeof tag) || !mem_.read(block + kOffTag, back, sizeof back) ||
            std::memcmp(back, tag, sizeof tag)) {
          logSinkAsync(LogLevel::Info, "native: tag write on reused block failed");
          nextTry_ = now + 10;
          return false;
        }
      }
      mem_.write(block + kOffState + offsetof(MixerState, enabled), &on, 4);
      block_ = block, old_ = chain, pid_ = mem_.pid(), target_ = target, targetMisses_ = 0;
      w_ = rpos, lastRpos_ = rpos, lastRposT_ = now, offAir_ = false, lastOffAirTicks_ = 0, gainDirty_ = false;
      lastCalls_ = c1, lastTick_ = 0, behind_ = true, nextCheck_ = 0;
      statTicks_ = statHits_ = statUnder_ = statSil_ = statSw_ = 0;
      seenFlushGen_ = pipe_ ? pipe_->flushGeneration() : 0;
      logSinkAsync(LogLevel::Info, "native: our mixer is still called by %#llx (it chained to us): staying behind it, station sound id %d",
           (unsigned long long)old, target);
      return true;
    }
  }

  std::vector<uint8_t> back(sizeof kMixer);
  MixerState st{};
  st.old = old;
  st.mixer = kModuleBase + a_.mixer;
  st.engine = kModuleBase + a_.engine;
  st.poolOff = uint32_t(a_.pool);
  st.tickOff = uint32_t(a_.tick);
  st.target = uint32_t(target);
  st.gain = float(volume_.load()) / 100.0f / 32768.0f;
  st.enabled = 1;
  MixerState chk{};
  if (!mem_.write(block, kMixer, sizeof kMixer) || !mem_.read(block, back.data(), back.size()) ||
      std::memcmp(back.data(), kMixer, sizeof kMixer) || !mem_.write(block + kOffState, &st, sizeof st) ||
      !mem_.read(block + kOffState, &chk, sizeof chk) || std::memcmp(&chk, &st, sizeof st)) {
    logSinkAsync(LogLevel::Info, "native: writing the mixer failed");
    nextTry_ = now + 10;
    return false;
  }
  {  // publish tag after all state is written AND verified; before slot-0 sees it
    uint64_t tag[2] = {0, block}, back[2] = {};
    std::memcpy(tag, kTag, 8);
    if (!mem_.write(block + kOffTag, tag, sizeof tag) || !mem_.read(block + kOffTag, back, sizeof back) ||
        std::memcmp(back, tag, sizeof tag)) {
      logSinkAsync(LogLevel::Info, "native: tag write failed");
      nextTry_ = now + 10;
      return false;
    }
  }
  // One live write: the game picks it up on its next call. No stop needed for 8 aligned bytes.
  uint64_t now8 = 0;
  if (!mem_.write(slotVa, &block, 8) || !mem_.read(slotVa, &now8, 8) || now8 != block) {
    logSinkAsync(LogLevel::Info, "native: installing the mixer failed (slot holds %#llx)", (unsigned long long)now8);
    sr::healthSnapshot().noteWarn(sr::Component::Mixer);
    if (now8 == block) mem_.write(slotVa, &old, 8);
    nextTry_ = now + 10;
    return false;
  }
  block_ = block, old_ = old, pid_ = mem_.pid(), target_ = target, targetMisses_ = 0;
  w_ = 0, lastRpos_ = 0, lastRposT_ = now, offAir_ = false, lastOffAirTicks_ = 0, gainDirty_ = false;
  lastCalls_ = 0, lastTick_ = 0, behind_ = false, nextCheck_ = 0;
  statTicks_ = statHits_ = statUnder_ = statSil_ = statSw_ = 0;  // a new block counts from 0
  seenFlushGen_ = pipe_ ? pipe_->flushGeneration() : 0;
  logSinkAsync(LogLevel::Info, "native: mixer installed at %#llx (station sound id %d, chained to %#llx%s)", (unsigned long long)block, target,
       (unsigned long long)old, isGen ? ": GenerateFrame" : ": another mod's hook");
  return true;
}

std::string NativeSink::buildHint(bool skippable, PauseAction pause, bool multiInput,
                                  const std::string& customMulti, const std::string& customSingle, HintMode mode) {
  return NativeWheelHintAdapter::formatForNativeWheel(mode, mode != HintMode::Minimal,
                                                      {skippable, pause, multiInput, false, ""}, InputDevice::PlayStation,
                                                      customMulti, customSingle);
}

void NativeSink::setHintMode(HintMode m) {
  const HintMode c = clampHintMode(int(m));
  hintMode_.store(int(c));
  std::lock_guard<std::mutex> l(textMu_);
  if (hintCtrl_.setMode(c)) ++textGen_;
}

void NativeSink::setChannel(const std::string& name) {
  {
    std::lock_guard<std::mutex> l(textMu_);
    channel_ = name;
    hintCtrl_.setInputId(stripPausedSuffix(name));
    ++textGen_;
  }
  sr::healthSnapshot().noteInput(channelInputName(name));
}

// textMu_ held: the controller's capabilities from the current state. Its own debounce settles
// a change (a new capability re-expands the Auto hint); textGen_ moves only if the line did.
void NativeSink::applyCapsLocked() {
  const HintCapabilities caps{skippable_, pauseAction_, channels_.load() > 1, false, ""};
  if (hintCtrl_.setCapabilities(int64_t(steadyNow() * 1000), caps)) ++textGen_;
}

void NativeSink::setChannelCount(int n) {
  std::lock_guard<std::mutex> l(textMu_);
  if (channels_.load() == n) return;
  channels_ = n;
  applyCapsLocked();
}

void NativeSink::setMultiInput(bool on) { setChannelCount(on ? 2 : 1); }

void NativeSink::setSkippable(bool on) {
  std::lock_guard<std::mutex> l(textMu_);
  if (skippable_ == on) return;
  skippable_ = on;
  applyCapsLocked();
}

void NativeSink::setControls(bool skippable, PauseAction pause) {
  std::lock_guard<std::mutex> l(textMu_);
  if (skippable_ == skippable && pauseAction_ == pause) return;
  skippable_ = skippable;
  pauseAction_ = pause;
  applyCapsLocked();
}

void NativeSink::onNowPlaying(const NowPlaying& np) {
  {
    std::lock_guard<std::mutex> l(textMu_);
    title_ = np.title, artist_ = np.artist;
    ++textGen_;
  }
  sr::healthSnapshot().noteTrack(np.title, np.artist);
}

// The station takeover, once our block is in the game: made per game session, stepped from
// the sink thread (it throttles its own checks; a new song goes out at once).
void NativeSink::checkHintFile(double now) {
  if (hintMode() == HintMode::Off) return;  // no hint: no file reads
  if (now < nextHintCheck_) return;
  nextHintCheck_ = now + 1;
  struct stat st {};
  const long long stamp = ::stat(kHintFile, &st) ? -1 : (long long)st.st_mtime * 1000003 + (long long)st.st_size;
  if (stamp == hintStamp_) return;
  hintStamp_ = stamp;
  std::string text, lines[2];
  if (stamp >= 0 && readFile(kHintFile, text)) {
    size_t p = 0;
    for (int i = 0; i < 2 && p < text.size(); ++i) {
      size_t e = text.find('\n', p);
      if (e == std::string::npos) e = text.size();
      lines[i] = text.substr(p, e - p);
      while (!lines[i].empty() && (lines[i].back() == '\r' || lines[i].back() == ' ')) lines[i].pop_back();
      if (lines[i].size() > 200) lines[i].resize(200);
      p = e + 1;
    }
  }
  {  // the file's two lines are the controller's custom override (the reads above ran unlocked)
    std::lock_guard<std::mutex> l(textMu_);
    if (hintCtrl_.setCustomOverride(lines[0], lines[1])) ++textGen_;
  }
  logSinkAsync(LogLevel::Info, "native: wheel hint %s", stamp >= 0 ? ("from " + std::string(kHintFile) + ": \"" + lines[0] + "\"").c_str() : "back to the built-in one");
}

// Sink thread only (via step()/stepTakeover): a setLiveLabel change takes effect here, where
// wr_ is owned. Off drops it; Watch/On rebuild it, but only with its signature resolved.
void NativeSink::applyLiveLabel() {
  int want = liveLabel_.load();
  if (want < 0 || want > int(WheelRefresh::Mode::On)) want = int(WheelRefresh::Mode::Off);
  if (want == appliedLiveLabel_) return;
  appliedLiveLabel_ = want;
  wr_.reset();
  if (want == int(WheelRefresh::Mode::Off)) return;
  if (!a_.events) {
    logSinkAsync(LogLevel::Info, "native: live label: 'script_events' signature missing: no live label");
    return;
  }
  wr_ = std::make_unique<WheelRefresh>(
      mem_, WheelRefresh::Addrs{kModuleBase + a_.events, kModuleBase + a_.mgr, uint32_t(a_.list), uint32_t(a_.wheel)},
      WheelRefresh::Mode(want));
}

void NativeSink::stepTakeover(double now) {
  if (!tk_) {
    TakeoverAddrs t;
    t.mgrGlobal = kModuleBase + a_.mgr;
    t.count = uint32_t(a_.count), t.list = uint32_t(a_.list), t.wheel = uint32_t(a_.wheel);
    t.callbacks = uint32_t(a_.callbacks), t.asset = uint32_t(a_.asset);
    t.currentTrack = kModuleBase + a_.currentTrack;
    t.textVtable = kModuleBase + a_.textVtable;
    t.listDirty = uint32_t(a_.listDirty), t.reception = uint32_t(a_.reception);
    t.text = {kModuleBase + a_.tCount, kModuleBase + a_.tBitmap, kModuleBase + a_.tPool, kModuleBase + a_.tStride};
    if (a_.vehVt && a_.vehEvict && a_.portVt && a_.portEvict && a_.evictSlot)
      t.evict = {kModuleBase + a_.vehVt,   kModuleBase + a_.vehEvict, kModuleBase + a_.portVt,
                 kModuleBase + a_.portEvict, uint32_t(a_.evictSlot),    uint32_t(a_.asset),
                 uint32_t(a_.reception),     {a_.vehChecks[0], a_.vehChecks[1], a_.vehChecks[2], a_.vehChecks[3]},
                 {a_.portChecks[0], a_.portChecks[1], a_.portChecks[2], a_.portChecks[3]}};
    if (songLineOn_) {
      songLineAddrs_.mgrGlobal = t.mgrGlobal;
      songLineAddrs_.tuned = a_.tuned;
      songLineAddrs_.textVtable = t.textVtable;
      songLineAddrs_.text = t.text;
    }
    tk_ = std::make_unique<StationTakeover>(mem_, t, block_, hash_, songLineOn_ ? &songLineAddrs_ : nullptr);
    tkTextGen_ = 0, tkWhy_ = nullptr;
    {  // a new game session: the hint controller forgets its Auto learning and the wheel state
      std::lock_guard<std::mutex> l(textMu_);
      if (hintCtrl_.resetSession()) ++textGen_;
    }
    wr_.reset();
    icon_.reset();
    appliedLiveLabel_ = -1;  // a new game session gets a fresh WheelRefresh below
    appliedIconOn_ = -1;
    applyLiveLabel();
  } else {
    applyLiveLabel();  // a live setLiveLabel change (also picked up from step())
  }
  if (onInput_) checkHintFile(now);
  syncText(now);
  const StationTakeover::Status was = tkStatus_;
  tkStatus_ = tk_->step(now);
  if (wr_ && tk_->songLineChanged()) wr_->request();
  if (tkStatus_ == StationTakeover::Status::SteppedAside && was != tkStatus_ && icon_) {
    icon_->restore();  // another mod took the station: its own icon back too (one 64 KB write)
    icon_.reset();
  }
  if (tk_->why() != tkWhy_ && tk_->why()) logSinkAsync(LogLevel::Info, "native: station takeover: %s", tk_->why());
  tkWhy_ = tk_->why();
}

// The radio wheel is open (its script's station callback is registered: count > 0 and an entry
// of the callback class; none for the weapon wheel, phone, map or pause menu) and our station is
// the one tuned / highlighted in it.
bool NativeSink::wheelCallbackOpen(uint64_t& mgr) {
  uint64_t arr = 0;
  uint32_t count = 0;
  mgr = 0;
  if (!tk_ || !tk_->station() || !mem_.read(kModuleBase + a_.mgr, &mgr, 8) || !mgr ||
      !mem_.read(mgr + a_.callbacks + 0x14, &count, 4) || !count || count > 16 ||
      !mem_.read(mgr + a_.callbacks + 0x18, &arr, 8) || !arr)
    return false;
  uint64_t ent[4] = {};
  const uint32_t n = std::min<uint32_t>(count, 4);
  if (!mem_.read(arr, ent, 8 * size_t(n))) return false;
  for (uint32_t i = 0; i < n; ++i) {
    uint64_t vt = 0;
    if (ent[i] && mem_.read(ent[i], &vt, 8) && vt == kModuleBase + a_.cbVtable) return true;
  }
  return false;
}

// The tuned station is our station. Only asked while wheelCallbackOpen() holds, with its mgr.
bool NativeSink::wheelStationIsOurs(uint64_t mgr) {
  uint64_t tuned = 0;
  return tk_ && tk_->station() && mem_.read(mgr + a_.tuned, &tuned, 8) && tuned == tk_->station();
}

// Sink thread (stepTakeover). The text goes out once it has held for 0.1 s: a channel switch sets
// the name, then the song (one write, never "new channel / old song"). The trigger hint is the
// controller's pre-armed line, only while we handle the triggers and the hint is on; never rebuilt.
void NativeSink::syncText(double now) {
  std::lock_guard<std::mutex> l(textMu_);
  if (tkTextGen_ != textGen_ && pendGen_ != textGen_) pendGen_ = textGen_, pendSince_ = now;
  if (tkTextGen_ != textGen_ && now - pendSince_ >= 0.1) {
    const std::string hint = (onInput_ && hintMode() != HintMode::Off) ? hintCtrl_.wheelLine() : std::string();
    tk_->setText(channel_, title_, artist_, hint);
    tkTextGen_ = textGen_;
    if (wr_) wr_->request();  // the open wheel keeps its label until told to rebuild it
  }
}

// Every 20 ms with the station ours: the wheel state, and the pad only while it matters.
void NativeSink::pollInput(double now) {
  if (!onInput_ || now < nextPoll_) return;
  nextPoll_ = now + (wasOpen_ || gesture_.active() ? 0.01 : 0.02);  // every loop while the wheel is open
  // One read of the radio manager serves both: the callback (wheel open), then the tuned station
  // (on our station), which is read only while the callback is registered.
  uint64_t mgr = 0;
  const bool wheelCb = tkStatus_ == StationTakeover::Status::Active && wheelCallbackOpen(mgr);
  const bool open = wheelCb && wheelStationIsOurs(mgr);
  if (open != wasOpen_) logSinkAsync(LogLevel::Info, "native: radio wheel %s on our station", open ? "open" : "closed");
  wasOpen_ = open;
  {  // the hint controller's wheel state (its dwell and session counts), every poll
    std::lock_guard<std::mutex> l(textMu_);
    if (hintCtrl_.update(int64_t(now * 1000), wheelCb, open, gesture_.active())) ++textGen_;
  }
  if (!open) {
    // Wheel closed (or not on our station): cancel any active gesture even if the pad read
    // would fail; the pad is only needed while the wheel is open.
    if (wr_) wr_->step(now, false, tk_ ? tk_->station() : 0, 0);
    gesture_.feed(int64_t(now * 1000), false, 0);
    return;
  }
  uint32_t held = 0;
  if (!mem_.read(kModuleBase + a_.pad0 + a_.padHeld, &held, 4)) return;  // failed read while open: no synthesized release
  if (wr_) wr_->step(now, true, tk_ ? tk_->station() : 0, held);
  const TriggerGesture::Event e = gesture_.feed(int64_t(now * 1000), true, held);
  if (e == TriggerGesture::Event::None) return;
  static const char* const kName[] = {"", "L2: previous", "R2: next", "L2+R2: next input", "Triangle: play/pause"};
  static_assert(sizeof(kName) / sizeof(kName[0]) == static_cast<size_t>(TriggerGesture::Event::TogglePause) + 1,
                "kName out of sync");
  logSinkAsync(LogLevel::Info, "native: wheel %s", kName[int(e)]);
  {
    std::lock_guard<std::mutex> l(textMu_);
    if (hintCtrl_.onGesture(int64_t(now * 1000), e)) ++textGen_;
  }
  {
    std::lock_guard<std::mutex> l(inputMu_);
    if (inputQ_.size() < 8) inputQ_.push_back(e);
  }
  inputCv_.notify_one();
}

// Loudness of what goes to the game, in 100 ms slices (RMS, dBFS): the quietest and loudest
// slice per stats window, and every sudden jump (> 8 dB over the last ~3 s average, above
// -40 dBFS) with its time, so a level spike someone hears can be told apart from the game's own
// mixing (which happens after us).
void NativeSink::meter(const int16_t* s, size_t frames, double now) {
  for (size_t i = 0; i < frames; ++i) {
    const double l = s[2 * i], r = s[2 * i + 1];
    lvSum_ += l * l + r * r;
    if (++lvN_ < 4800) continue;
    const double db = 10.0 * std::log10(lvSum_ / (2.0 * lvN_) / (32768.0 * 32768.0) + 1e-12);
    lvSum_ = 0, lvN_ = 0;
    lvMin_ = std::min(lvMin_, db), lvMax_ = std::max(lvMax_, db);
    if (db < -50) lvNextLog_ = std::max(lvNextLog_, now + 3);  // silence (a skip, a song's start): not a spike
    if (lvAvg_ > -200 && db > -40 && db > lvAvg_ + 8 && now >= lvNextLog_) {
      logSinkAsync(LogLevel::Info, "native: LEVEL JUMP +%.1f dB (%.1f dBFS after ~%.1f dBFS)", db - lvAvg_, db, lvAvg_);
      ++lvJumps_, lvNextLog_ = now + 1;
    }
    lvAvg_ = lvAvg_ < -200 ? db : lvAvg_ + (db - lvAvg_) * 0.033;  // ~3 s (30 slices)
  }
}

void NativeSink::uninstall() {
  if (!block_) return;
  if (icon_ && mem_.attached() && mem_.pid() == pid_) icon_->restore();
  icon_.reset();
  if (settingsMenu_) {
    if (mem_.attached() && mem_.pid() == pid_) settingsMenu_->remove(true);
    settingsMenu_.reset();
  }
  if (tk_ && mem_.attached() && mem_.pid() == pid_) tk_->undo(2.0, [this](double s) { sleepS(s); });
  tk_.reset();
  if (mem_.attached() && mem_.pid() == pid_) {
    const uint64_t slotVa = kModuleBase + a_.vt;
    uint64_t cur = 0;
    bool restored = false;
    if (mem_.read(slotVa, &cur, 8) && cur == block_) restored = mem_.write(slotVa, &old_, 8);
    // Threads already inside the mixer finish first; then nothing new mixes even if the slot
    // couldn't be put back (another mod chained in front of us): pass-through only.
    sleepS(1);
    const uint32_t off = 0;
    mem_.write(block_ + kOffState + offsetof(MixerState, enabled), &off, 4);
    logf("native: mixer uninstalled %s, disabled; block kept at %#llx", restored ? "ok" : "(slot changed: left chained)",
         (unsigned long long)block_);
  }
  block_ = 0;
}

bool NativeSink::writeFrames(const int16_t* f, uint32_t n) {
  while (n) {
    const uint32_t at = w_ & (kRingFrames - 1);
    const uint32_t k = std::min(n, kRingFrames - at);
    if (!mem_.write(block_ + kOffRing + uint64_t(at) * 4, f, size_t(k) * 4)) return false;
    w_ += k, f += size_t(k) * 2, n -= k;
  }
  return mem_.write(block_ + kOffState + offsetof(MixerState, wpos), &w_, 4);
}

void NativeSink::step(double now) {
  sr::SinkTickScope beat;  // RAII: pulses the heartbeat counter on every completed iteration
  // Health snapshot producer: one mutex lock + a scalar POD copy, never I/O.
  const auto publishHealth = [this](uint32_t ticks, double playersPerTick, uint32_t underruns) {
    sr::SinkNote n;
    n.stationHash = hash_;
    n.soundId = target_;
    n.mixer = !block_ ? sr::MixerHealth::Off : behind_ ? sr::MixerHealth::Standby : sr::MixerHealth::Installed;
    n.block = block_;
    n.ticks5s = ticks;
    n.playersPerTick = playersPerTick;
    n.underruns5s = underruns;
    sr::healthSnapshot().noteSink(n);
  };
  if (!mem_.attached()) {
    block_ = 0;
    if (now >= nextTry_) {
      nextTry_ = now + 3;
      if (mem_.attach()) logSinkAsync(LogLevel::Info, "native: game attached");
      publishHealth(0, 0.0, 0);
    }
    return;
  }
  if (block_ && mem_.pid() != pid_) {  // a new game process: the old block went with the old one
    logSinkAsync(LogLevel::Info, "native: game restarted");
    block_ = 0;
    publishHealth(0, 0.0, 0);
  }
  if (!block_) {
    // A new game process (or no block yet): the old process died, so its hooks are gone
    // with it; reset() without remove() (nothing left to undo in that process).
    if (tk_) {  // a new block (or game) gets a new takeover; its saved state is in the block
      tk_.reset();
      std::lock_guard<std::mutex> l(textMu_);
      if (hintCtrl_.resetSession()) ++textGen_;  // and a new hint session
    }
    icon_.reset();
    settingsMenu_.reset();
    settingsRetryAt_ = 0, settingsRefused_ = false, settingsRetryLogged_ = false;
    if (now >= nextTry_) {
      nextTry_ = now + 3;
      if (!install(now)) mem_.attach();  // a closed game can keep "reading" zeros: look it up again
      publishHealth(0, 0.0, 0);
    }
    return;
  }
  const uint64_t slotVa = kModuleBase + a_.vt;
  if (now >= nextCheck_) {  // still ours? (another mod may hook again at game start)
    nextCheck_ = now + 1;
    uint64_t cur = 0;
    if (!mem_.read(slotVa, &cur, 8) || !cur) {
      logSinkAsync(LogLevel::Info, "native: game gone");
      block_ = 0;
      publishHealth(0, 0.0, 0);
      mem_.attach();
      return;
    }
    // The station's sound id can change (set late, or the radio rebuilt): follow it; 0xFFFF (none)
    // matches nothing in the mixer.
    const int t = targetSoundId();
    if (t >= 0) {
      targetMisses_ = 0;
      if (t != target_) {
        const uint32_t v = uint32_t(t);
        if (mem_.write(block_ + kOffState + offsetof(MixerState, target), &v, 4)) {
          logSinkAsync(LogLevel::Info, "native: our station's sound id changed %d -> %d", target_, t);
          target_ = t;
        }
      }
    } else {
      if (targetMisses_ < 3) ++targetMisses_;
      if (targetMisses_ >= 3 && target_ != 0xFFFF) {
        // The station disappeared from the radio list for 3 consecutive checks (e.g. during a radio
        // reload): clear the mixer target to the non-matching sentinel 0xFFFF (mixer.c skips it) so
        // a reassigned sound id is never hijacked, until the station returns with a valid id.
        // Only reset the miss count when the write succeeds, so a transient failure retries on
        // the very next 1 s check instead of restarting the 3-miss grace period.
        const uint32_t sentinel = 0xFFFFu;
        if (mem_.write(block_ + kOffState + offsetof(MixerState, target), &sentinel, 4)) {
          logSinkAsync(LogLevel::Info, "native: our station disappeared from the radio list: mixer target %d cleared to sentinel 0xFFFF", target_);
          target_ = 0xFFFF;
          targetMisses_ = 0;
        }
      }
    }
    // Another hook in slot 0: if it still calls us (it took our mixer as its "original"),
    // putting ourselves in front of it would make the two call each other forever. Chain in
    // front only once it's proven to bypass us: the game's mixer ticks, our calls don't.
    uint32_t calls = 0, tick = 0;
    uint64_t eng = 0;
    mem_.read(block_ + kOffState + offsetof(MixerState, calls), &calls, 4);
    if (mem_.read(kModuleBase + a_.engine, &eng, 8) && eng) mem_.read(eng + a_.tick, &tick, 4);
    if (cur == block_) {
      behind_ = false;
    } else if (calls != lastCalls_) {
      if (!behind_) logSinkAsync(LogLevel::Info, "native: slot 0 now %#llx, which still calls our mixer: staying behind it", (unsigned long long)cur);
      behind_ = true;
    } else if (tick != lastTick_) {
      logSinkAsync(LogLevel::Info, "native: slot 0 replaced by %#llx, which bypasses us: chaining in front of it", (unsigned long long)cur);
      mem_.write(block_ + kOffState + offsetof(MixerState, old), &cur, 8);
      old_ = cur;
      mem_.write(slotVa, &block_, 8);
      behind_ = false;
    }
    lastCalls_ = calls, lastTick_ = tick;
  }
  if (takeover_) applyLiveLabel();  // a setLiveLabel change, on this (the sink) thread
  if (takeover_) stepTakeover(now), pollInput(now), stepIcon(now), stepSettings(now);
  if (now >= nextStats_) {  // the audio's health, every 5 s (one read): players per tick, underruns, limiter
    nextStats_ = now + 5;
    MixerState ms{};
    if (mem_.read(block_ + kOffState, &ms, sizeof ms)) {
      const uint32_t dt = ms.ticks - statTicks_, dh = ms.hits - statHits_, du = ms.under - statUnder_;
      const uint32_t dsil = ms.silenced - statSil_, dsw = ms.switches - statSw_;
      if (statTicks_ && (dsil || dsw))
        logSinkAsync(LogLevel::Info, "native: a second player of our station: %u call(s) given silence, %u owner change(s)", dsil, dsw);
      statSil_ = ms.silenced, statSw_ = ms.switches;
      const float lim = leveler_.takeMinLimiter();
      const int peak = leveler_.takePeak();
      // logged when something is off (a second player, underruns, a jump, hard limiting), else once a minute
      const bool odd = dt && (dh != dt || du || lvJumps_ || lim < 0.7f);
      if (statTicks_ && (dt || du) && (odd || now >= nextSummary_)) nextSummary_ = now + 60, logSinkAsync(LogLevel::Info, "native: 5 s: %u ticks, %.2f players/tick, %u underrun(s), input peak %.1f dBFS, limiter down to %.1f dB, "
             "output %.0f..%.0f dBFS (100 ms RMS), %u jump(s)",
             dt, dt ? double(dh) / double(dt) : 0.0, du, peak ? 20.0 * std::log10(double(peak) / 32768.0) : -99.0,
             20.0 * std::log10(double(lim)), lvMin_ < 900 ? lvMin_ : -99.0, lvMax_ > -900 ? lvMax_ : -99.0, lvJumps_);
      lvMin_ = 999, lvMax_ = -999, lvJumps_ = 0;
      statTicks_ = ms.ticks, statHits_ = ms.hits, statUnder_ = ms.under;
      publishHealth(dt, dt ? double(dh) / double(dt) : 0.0, du);
    }
  }
  if (gainDirty_.exchange(false)) {
    const float g = float(volume_.load()) / 100.0f / 32768.0f;
    mem_.write(block_ + kOffState + offsetof(MixerState, gain), &g, 4);
  }
  uint32_t rpos = 0;
  if (!mem_.read(block_ + kOffState + offsetof(MixerState, rpos), &rpos, 4)) return;
  const uint64_t gen = pipe_->flushGeneration();
  if (gen != seenFlushGen_) {  // skip / seek: drop what is queued in the game
    seenFlushGen_ = gen;
    w_ = rpos;
    mem_.write(block_ + kOffState + offsetof(MixerState, wpos), &w_, 4);
  }
  uint32_t queued = w_ - rpos;
  if (queued > kRingFrames) {
    w_ = rpos;
    mem_.write(block_ + kOffState + offsetof(MixerState, wpos), &w_, 4);
    queued = 0;
  }
  // Off air: the station isn't being played (not tuned, on foot, paused). Keep the stream
  // running in real time instead of stalling it, like a real radio station.
  if (offAir_) {
    // The game still runs our mixer while off air: its tick counter moves even when the ring
    // is empty (a FLUSH zeroed wpos == rpos) and rpos never advances. Any new tick means our
    // player is actually reached and playing/underrunning again, so clear off air instead of
    // draining into scratch_ forever. hits is not used: it also advances on second-owner
    // silence and when the engine/mixer pool pointer is null (mixer.c only bumps ticks once
    // our player is reached).
    uint32_t ticks = 0;
    if (mem_.read(block_ + kOffState + offsetof(MixerState, ticks), &ticks, 4) && ticks != lastOffAirTicks_) {
      lastOffAirTicks_ = ticks;
      lastRpos_ = rpos, lastRposT_ = now, offAir_ = false;
      SR_LOGT(LogLevel::Info, 5000, "native: back on air");
    }
  }
  if (rpos != lastRpos_) {
    if (offAir_) SR_LOGT(LogLevel::Info, 5000, "native: back on air");
    lastRpos_ = rpos, lastRposT_ = now, offAir_ = false;
  } else if (!offAir_ && queued >= kHighWater / 2 && now - lastRposT_ > 1.5) {
    uint32_t ticks = 0;
    if (mem_.read(block_ + kOffState + offsetof(MixerState, ticks), &ticks, 4)) lastOffAirTicks_ = ticks;
    offAir_ = true, drainT_ = now;
    SR_LOGT(LogLevel::Info, 5000, "native: off air (station not playing), stream keeps running");
  } else if (queued < kHighWater / 2) {
    lastRposT_ = now;
  }
  if (offAir_) {
    const size_t frames = std::min<size_t>(size_t((now - drainT_) * 48000.0), scratch_.size() / 2);
    drainT_ = now;
    if (frames) pipe_->pullAvailable(scratch_.data(), frames);
    return;
  }
  if (queued < kHighWater) {
    const size_t got = pipe_->pullAvailable(scratch_.data(), std::min<size_t>(kHighWater - queued, scratch_.size() / 2));
    if (got) leveler_.process(scratch_.data(), got), meter(scratch_.data(), got, now);
    if (got && !writeFrames(scratch_.data(), uint32_t(got))) {
      logSinkAsync(LogLevel::Info, "native: ring write failed");
      block_ = 0;
      publishHealth(0, 0.0, 0);
    }
  }
}

// ---- album art on the wheel icon ----
void NativeSink::onCoverArt(const std::vector<uint8_t>& rgba) {
  if (rgba.size() == kIconBytes) queueArt(rgba);
}
void NativeSink::setFolderPicture(const std::vector<uint8_t>& rgba) {
  queueArt(rgba.size() == kIconBytes ? rgba : noArtworkPicture());  // no picture anywhere: our "no artwork" one
}
void NativeSink::queueArt(const std::vector<uint8_t>& rgba) {
  {
    std::lock_guard<std::mutex> l(artMu_);
    artIn_ = rgba, artPending_ = true;  // latest wins
  }
  artCv_.notify_one();
}

// Sink thread only (via step()/stepIcon): a setIcon/setWheelIcon change takes effect here,
// where icon_ is owned. On->Off puts the station's own icon back; Off->On bumps the art
// generation so the cached picture (art_, encoded by artThread_ even while off) is pushed again.
void NativeSink::applyWheelIcon() {
  const int want = iconOn_.load() ? 1 : 0;
  if (want == appliedIconOn_) return;
  const bool wasOn = appliedIconOn_ == 1;
  appliedIconOn_ = want;
  if (!want) {
    if (icon_) icon_->restore();
    icon_.reset();
  } else if (!wasOn) {
    ++artGen_;
  }
}

// Sink thread: the icon follows the takeover (same game session, same block).
void NativeSink::stepIcon(double now) {
  applyWheelIcon();
  if (!iconOn_.load() || !iconSigsOk_.load() || tkStatus_ != StationTakeover::Status::Active) return;
  if (!icon_) {
    icon_ = std::make_unique<StationIcon>(
        mem_,
        StationIcon::Addrs{kModuleBase + a_.mgr, uint32_t(a_.ui), uint32_t(a_.uiCount), kModuleBase + a_.iconBuckets,
                           kModuleBase + a_.iconCounts, kModuleBase + a_.iconPages, kModuleBase + a_.iconSlots,
                           kModuleBase + a_.iconVt, block_ + kOffState},
        block_, hash_, std::string(kDataDir) + "/icon-orig.bin");
    iconGen_ = ~0ull, iconWhy_ = nullptr;
  }
  if (iconGen_ != artGen_.load()) {
    std::lock_guard<std::mutex> l(artMu_);
    icon_->setPicture(art_);
    iconGen_ = artGen_.load();
  }
  icon_->step(now, wasOpen_);
  if (icon_->why() != iconWhy_ && icon_->why()) logSinkAsync(LogLevel::Info, "native: icon: %s", icon_->why());
  iconWhy_ = icon_->why();
}

// Sink thread: the Pause -> Settings rows (SettingsMenu), after the icon. The configured
// readLive and options are copied out under settingsMu_ first, so that lock is never held
// across a GameMemory call or readLive: install()/step() and readLive all run unlocked
// here. A changed row is only queued here (merged per field under settingsWorkMu_);
// onChanged itself runs on settingsThread_, never on this thread.
void NativeSink::stepSettings(double now) {
  if (!settingsMenuOn_.load()) {
    if (settingsMenu_ && settingsMenu_->status() == SettingsMenu::Status::Active) settingsMenu_->remove(true);
    settingsMenu_.reset();
    return;
  }
  if (!settingsSigsOk_.load() || !block_) return;
  SettingsMenuOptions opts;
  SettingsValues initial;
  std::function<SettingsValues()> readLive;
  {
    std::lock_guard<std::mutex> l(settingsMu_);
    if (!settingsConfigured_) return;
    readLive = settingsReadLive_;
    if (!settingsMenu_) opts = settingsOpts_, initial = settingsInitial_;
  }
  if (!settingsMenu_) {
    if (settingsRefused_ || now < settingsRetryAt_) return;
    SettingsAddrs sa;
    sa.textLookup = kModuleBase + a_.setTextLookup;
    sa.tabHashOff = a_.setTabHashOff;  // an offset inside the settings manager, not an RVA
    sa.tabPopulate = kModuleBase + a_.setTabPopulate;
    sa.tabEnumFn = kModuleBase + a_.setTabEnumFn;
    sa.addRow = kModuleBase + a_.setAddRow;
    sa.rowPool = kModuleBase + a_.setRowPool;
    sa.commitRet = kModuleBase + a_.setCommitRet;
    sa.rowVtable = kModuleBase + a_.setRowVtable;
    sa.textObjectVtable = kModuleBase + a_.textVtable;
    sa.attrGlobals[SR_ATTR_CATEGORY] = kModuleBase + a_.setAttrCategory;
    sa.attrGlobals[SR_ATTR_SECTION] = kModuleBase + a_.setAttrSection;
    sa.attrGlobals[SR_ATTR_TITLE] = kModuleBase + a_.setAttrTitle;
    sa.attrGlobals[SR_ATTR_DESC] = kModuleBase + a_.setAttrDesc;
    sa.attrGlobals[SR_ATTR_SORT] = kModuleBase + a_.setAttrSort;
    sa.attrGlobals[SR_ATTR_WIDGET] = kModuleBase + a_.setAttrWidget;
    sa.attrGlobals[SR_ATTR_UMIN] = kModuleBase + a_.setAttrUmin;
    sa.attrGlobals[SR_ATTR_UMAX] = kModuleBase + a_.setAttrUmax;
    sa.attrGlobals[SR_ATTR_USTEP] = kModuleBase + a_.setAttrUstep;
    sa.attrGlobals[SR_ATTR_SMIN] = kModuleBase + a_.setAttrSmin;
    sa.attrGlobals[SR_ATTR_SMAX] = kModuleBase + a_.setAttrSmax;
    sa.attrGlobals[SR_ATTR_SSTEP] = kModuleBase + a_.setAttrSstep;
    sa.attrGlobals[SR_ATTR_NOSAVE] = kModuleBase + a_.setAttrNosave;
    settingsMenu_ = std::make_unique<SettingsMenu>(mem_, block_, sa, initial, opts);
    settingsMenu_->install();
    if (settingsMenu_->status() == SettingsMenu::Status::Active) {
      logSinkAsync(LogLevel::Info, "native: settings menu installed (Audio tab, Radio 305 section; chained tab=%d text=%d)",
           settingsMenu_->chainedTabPopulate() ? 1 : 0, settingsMenu_->chainedTextLookup() ? 1 : 0);
    } else if (settingsMenu_->status() == SettingsMenu::Status::Refused) {
      logSinkAsync(LogLevel::Info, "native: settings menu refused: %s", settingsMenu_->lastError());
      settingsMenu_.reset();
      settingsRefused_ = true;
      return;
    } else {  // Retryable (or still idle): the game is not ready for the menu yet.
      if (!settingsRetryLogged_) {
        logSinkAsync(LogLevel::Info, "native: settings menu not ready yet: %s (retrying)", settingsMenu_->lastError());
        settingsRetryLogged_ = true;
      }
      settingsMenu_.reset();
      settingsRetryAt_ = now + 2.0;
      return;
    }
  }
  if (settingsMenu_ && settingsMenu_->status() == SettingsMenu::Status::Active && readLive) {
    SettingsValues live = readLive();
    SettingsValues changed = live;
    uint32_t mask = 0;
    if (!settingsMenu_->step(now, live, changed, &mask) || !mask) return;
    {
      std::lock_guard<std::mutex> l(settingsWorkMu_);
      if (mask & SettingsMenu::kChangedVolume) pendingSettingsVals_.volume = changed.volume;
      if (mask & SettingsMenu::kChangedBoostDb) pendingSettingsVals_.boostDb = changed.boostDb;
      if (mask & SettingsMenu::kChangedMusicBoostDb) pendingSettingsVals_.musicBoostDb = changed.musicBoostDb;
      if (mask & SettingsMenu::kChangedAirPlayBoostDb) pendingSettingsVals_.airplayBoostDb = changed.airplayBoostDb;
      if (mask & SettingsMenu::kChangedSpotifyInput) pendingSettingsVals_.spotifyInput = changed.spotifyInput;
      if (mask & SettingsMenu::kChangedLocalInput) pendingSettingsVals_.localInput = changed.localInput;
      if (mask & SettingsMenu::kChangedDlnaInput) pendingSettingsVals_.dlnaInput = changed.dlnaInput;
      if (mask & SettingsMenu::kChangedAirPlayInput) pendingSettingsVals_.airplayInput = changed.airplayInput;
      if (mask & SettingsMenu::kChangedWheelIcon) pendingSettingsVals_.wheelIcon = changed.wheelIcon;
      if (mask & SettingsMenu::kChangedWheelHint) pendingSettingsVals_.wheelHint = changed.wheelHint;
      if (mask & SettingsMenu::kChangedLiveLabel) pendingSettingsVals_.liveLabel = changed.liveLabel;
      if (mask & SettingsMenu::kChangedCoverSource) pendingSettingsVals_.coverSource = changed.coverSource;
      pendingSettingsMask_ |= mask;
    }
    settingsWorkCv_.notify_one();
  }
}

bool NativeSink::prepare(PcmPipeline& pipe) {
  pipe_ = &pipe;
  scratch_.resize(size_t(kHighWater) * 2);
  seenFlushGen_ = pipe.flushGeneration();
  // The table is chosen against the running game; before it's readable, install() decides later.
  if (!chooseSigs()) return !sigsRefused_;
  return resolve();
}

bool NativeSink::start(PcmPipeline& pipe) {
  if (running_.load()) return true;
  if (!prepare(pipe)) return false;
  running_ = true;
  try {
    if (onInput_ || onTick_)
      inputThread_ = std::thread([this] {  // wheel commands (e.g. Soloist's next) off the audio thread
        std::unique_lock<std::mutex> l(inputMu_);
        auto nextTick = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (running_) {
          inputCv_.wait_for(l, std::chrono::milliseconds(500), [this] { return !running_ || !inputQ_.empty(); });
          while (running_ && !inputQ_.empty()) {
            const TriggerGesture::Event e = inputQ_.front();
            inputQ_.pop_front();
            l.unlock();
            onInput_(e);
            l.lock();
          }
          if (!running_) break;
          if (std::chrono::steady_clock::now() >= nextTick) {
            nextTick = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            l.unlock();
            if (onTick_) onTick_();
            l.lock();
          }
        }
      });
    {
      std::lock_guard<std::mutex> l(settingsWorkMu_);
      settingsStop_ = false;
      pendingSettingsMask_ = 0;
    }
    if (takeover_)  // settings changes are applied here, never on the sink thread (config fsync)
      settingsThread_ = std::thread([this] {  // queued by stepSettings on the sink thread
        std::unique_lock<std::mutex> l(settingsWorkMu_);
        while (true) {
          settingsWorkCv_.wait(l, [this] { return settingsStop_ || pendingSettingsMask_ != 0; });
          if (pendingSettingsMask_ == 0 && settingsStop_) break;
          SettingsValues vals;
          uint32_t mask = pendingSettingsMask_;
          pendingSettingsMask_ = 0;
          std::swap(vals, pendingSettingsVals_);
          std::function<void(const SettingsValues&, uint32_t)> onChanged;
          {
            std::lock_guard<std::mutex> sl(settingsMu_);
            onChanged = settingsOnChanged_;
          }
          l.unlock();
          if (onChanged) onChanged(vals, mask);
          l.lock();
        }
      });
    if (takeover_)  // always with the takeover, even if the icon starts off: toggling it on live must work
      artThread_ = std::thread([this] {  // cover -> 256x256 -> BC7 in the game's layout, never on the sink thread
        std::unique_lock<std::mutex> l(artMu_);
        while (running_) {
          artCv_.wait(l, [this] { return !running_ || artPending_; });
          if (!running_) break;
          std::vector<uint8_t> in;
          in.swap(artIn_);
          artPending_ = false;
          l.unlock();
          std::shared_ptr<const std::vector<uint8_t>> pic;
          if (!in.empty()) {
            std::vector<uint8_t> big(size_t(bc7::kIconSide) * bc7::kIconSide * 4);
            squareResample(in.data(), kIconSize, kIconSize, big.data(), bc7::kIconSide);
            const double t0 = steadyNow();
            pic = std::make_shared<const std::vector<uint8_t>>(bc7::encodeIcon(big.data()));
            logf("native: icon: picture encoded (256x256 BC7) in %.0f ms", (steadyNow() - t0) * 1000);
          }
          l.lock();
          art_ = std::move(pic);
          ++artGen_;
        }
      });
    thread_ = std::thread([this] {
      SinkLogProducerGuard logProducer;
      while (running_) {
        step(steadyNow());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      uninstall();
    });
  } catch (const std::exception& e) {
    logf("native: sink thread start failed: %s", e.what());
    stop();  // join any threads that did start
    return false;
  }
  logf("native: sink started, waiting for the game's radio");
  return true;
}

void NativeSink::stop() {
  if (!running_.exchange(false)) return;
  {
    std::lock_guard<std::mutex> l(inputMu_);
  }
  inputCv_.notify_all();
  if (inputThread_.joinable()) inputThread_.join();
  {
    std::lock_guard<std::mutex> l(artMu_);
  }
  artCv_.notify_all();
  if (artThread_.joinable()) artThread_.join();
  // Join the sink thread before stopping the settings worker: stepSettings()
  // runs only there, so once it is joined pendingSettingsMask_ cannot grow any
  // more. Only then set settingsStop_, so the settings loop drains any edit
  // queued just before running_ cleared instead of losing it.
  if (thread_.joinable()) thread_.join();
  {
    std::lock_guard<std::mutex> l(settingsWorkMu_);
    settingsStop_ = true;
  }
  settingsWorkCv_.notify_all();
  if (settingsThread_.joinable()) settingsThread_.join();
}

}  // namespace sr
