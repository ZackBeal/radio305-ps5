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

// M2: every required core signature key must be present before a table may be chosen (a partial
// external export can still match a few checks while missing the audio engine or sound id).
bool hasRequiredKeys(const SigValues& v) {
  static const char* const kKeys[] = {
      "wave_player_vtable", "wave_player_generate", "wave_player.sound_id", "wave_player.channels",
      "wave_player.buffers", "mixer",
      "mixer.pool", "audio_engine", "audio_engine.tick", "radio_mgr",
      "radio_mgr.count", "radio_mgr.list", "station.asset", "image.bss_end",
      "import.sceKernelMprotect", "import.__error"};
  uint64_t tmp = 0;
  for (const char* k : kKeys)
    if (!v.get(k, tmp)) return false;
  return true;
}

}  // namespace

void NativeSink::sleepS(double s) { mapper_.sleep(s); }

// Picks the signature table for the running game: the first whose live checks match. Tables
// without checks require an explicit opt-in. A table whose checks fail is never used, and a
// mismatch is final only after kSigStartupGraceS of the game being readable (a game still
// starting can show another version's bytes for a moment). now < 0 (prepare()) never starts that
// timer, never latches a refusal and never picks the unchecked fallback on a mismatch.
bool NativeSink::chooseSigs(double now) {
  followGame();
  if (!mem_.attached() || !GameMemory::isPlausibleImageBase(base_)) return false;
  if (!sigsOrigin_.empty()) return true;
  if (sigsRefused_) return false;
  using K = SigValues::Verdict::Kind;
  const SigTable* unchecked = nullptr;
  std::string report;  // one entry per table that didn't match or has no checks (for the log)
  bool sawMismatch = false;
  for (const auto& t : tables_) {
    // M6: a built-in table is only evaluated for its own Title ID; never fall through from one
    // title's built-in to another title's built-in just because 75% of the checks matched.
    if (t.builtin && !t.titleId.empty() && !attachedTitleId_.empty() && t.titleId != attachedTitleId_) {
      report += " " + t.origin + " skipped (title id " + t.titleId + " != " + attachedTitleId_ + ");";
      continue;
    }
    // A checked external table that names another Title ID is never used for this game.
    if (!t.builtin && t.values.checks() > 0 && !attachedTitleId_.empty()) {
      const std::string mid = t.values.meta("title_id");
      if (!mid.empty() && mid != attachedTitleId_) {
        logSinkAsync(LogLevel::Warn, "native: signatures: %s skipped (title_id '%s' does not match attached title '%s')",
                     t.origin.c_str(), mid.c_str(), attachedTitleId_.c_str());
        report += " " + t.origin + " skipped (title_id '" + mid + "' != " + attachedTitleId_ + ");";
        continue;
      }
    }
    const auto v = t.values.verify(mem_, base_);
    if (!mem_.attached()) {  // a late failed read detached the game: decide later, grace starts over
      sigFirstMismatchT_ = -1.0, sigRetryLogged_ = false;
      return false;
    }
    if (v.kind == K::Unreadable) {  // the game isn't readable yet: decide later
      sigFirstMismatchT_ = -1.0, sigRetryLogged_ = false;
      return false;
    }
    if (v.kind == K::Match) {
      sigFirstMismatchT_ = -1.0, sigRetryLogged_ = false;
      if (!hasRequiredKeys(t.values)) {  // M2: partial export that happens to match checks
        logSinkAsync(LogLevel::Warn,
                     "native: signatures: %s matched %d of %d live checks but is missing required signature values: skipping",
                     t.origin.c_str(), v.matched, v.total);
        report += " " + t.origin + " skipped (missing required signature values);";
        continue;
      }
      if (!report.empty()) logSinkAsync(LogLevel::Info, "native: signatures:%s", report.c_str());
      logSinkAsync(LogLevel::Info, "native: signatures: %s (%d of %d live checks match)", t.origin.c_str(), v.matched, v.total);
      sigs_ = t.values;
      sigsOrigin_ = t.origin;
      sigsHaveChecks_ = v.total > 0;
      sigsAllChecksMatched_ = v.total >= SigValues::kMinVerifyChecks && v.matched == v.total;
      sigsAudited_ = t.audited && sigsAllChecksMatched_;
      sigsBuiltinAudited_ = t.builtin && t.audited && sigsAllChecksMatched_;
      return true;
    }
    if (v.kind == K::NoChecks) {
      if (t.builtin) {  // built-in without live checks is never accepted, even as the fallback
        report += " " + t.origin + " skipped (built-in without live checks);";
        continue;
      }
      if (!allowUnchecked_) {
        report += " " + t.origin + " skipped (no live checks);";
        continue;
      }
      if (!hasRequiredKeys(t.values)) {
        logSinkAsync(LogLevel::Warn,
                     "native: signatures: %s has no live checks and is missing required signature values: skipping",
                     t.origin.c_str());
        report += " " + t.origin + " skipped (missing required signature values);";
        continue;
      }
      if (!attachedTitleId_.empty()) {  // M5: an unchecked table must name the running Title ID
        const std::string mid = t.values.meta("title_id");
        if (mid != attachedTitleId_) {
          logSinkAsync(LogLevel::Warn,
                       "native: signatures: %s skipped (title_id '%s' does not match attached title '%s')",
                       t.origin.c_str(), mid.c_str(), attachedTitleId_.c_str());
          report += " " + t.origin + " skipped (title_id '" + mid + "' != " + attachedTitleId_ + ");";
          continue;
        }
      }
      if (!unchecked && t.values.size()) unchecked = &t;
      continue;
    }
    sawMismatch = true;
    char b[160];
    std::snprintf(b, sizeof b, " %s is for another game version (%d of %d live checks match);", t.origin.c_str(),
                  v.matched, v.total);
    report += b;
  }
  if (sawMismatch) {
    if (now < 0.0) return false;  // prepare(): no timer, no refusal, no fallback yet
    if (sigFirstMismatchT_ < 0.0) sigFirstMismatchT_ = now;
    if (now - sigFirstMismatchT_ < kSigStartupGraceS) {
      if (!sigRetryLogged_) {
        sigRetryLogged_ = true;
        logSinkAsync(LogLevel::Info, "native: signatures:%s (waiting up to %.0f s for the game to settle)", report.c_str(), kSigStartupGraceS);
      }
      return false;  // holds back both the unchecked fallback and the refusal
    }
  }
  sigFirstMismatchT_ = -1.0, sigRetryLogged_ = false;
  if (!report.empty()) logSinkAsync(LogLevel::Info, "native: signatures:%s", report.c_str());
  if (unchecked) {
    logSinkAsync(LogLevel::Info, "native: signatures: %s has no live checks: using it because sigs_unchecked=1", unchecked->origin.c_str());
    sigs_ = unchecked->values;
    sigsOrigin_ = unchecked->origin;
    sigsHaveChecks_ = false;
    sigsAllChecksMatched_ = false;
    sigsAudited_ = false;
    sigsBuiltinAudited_ = false;
    return true;
  }
  const std::string attached =
      attachedTitleId_.empty() ? std::string() : " (attached title " + attachedTitleId_ + ")";
  logSinkAsync(LogLevel::Info, "native: no signature table fits this game version%s: not installing (built for %s; a "
       "gta6-sigs.txt from sigscan export adds another version)", attached.c_str(), builtinSigsName());
  notify(std::string("Radio 305: this GTA VI version isn't supported") +
         (attachedTitleId_.empty() ? std::string() : " (" + attachedTitleId_ + ")") + " (built for " + builtinSigsName() + ")");
  sigsRefused_ = true;
  return false;
}

// One game-code entry reads as real bytes, not a refused, stale or zero-filled buffer: on affected
// firmware mdbg_copyout can report success without copying (the prefill stays) or fill zeros.
bool NativeSink::probeCodeEntry(uint64_t va) {
  uint8_t buf[8];
  std::memset(buf, 0xAA, sizeof buf);
  if (!mem_.probeCode(va, buf, sizeof buf)) return false;
  bool allAA = true, allZero = true;
  for (uint8_t b : buf) {
    if (b != 0xAA) allAA = false;
    if (b != 0x00) allZero = false;
  }
  return !allAA && !allZero;
}

// The module-relative values of the chosen table into a_, and the absolute addresses derived from
// them (gaps, block candidates). Re-run after a game change; a finished resolve stays until then.
bool NativeSink::resolve(double now) {
  followGame();
  if (resolved_) return true;
  if (!chooseSigs(now)) return false;
  const struct {
    const char* n;
    uint64_t* v;
  } need[] = {{"wave_player_vtable", &a_.vt}, {"wave_player_generate", &a_.gen}, {"wave_player.sound_id", &a_.soundId},
              {"wave_player.channels", &a_.channels}, {"wave_player.buffers", &a_.buffers},
              {"mixer", &a_.mixer},           {"mixer.pool", &a_.pool},        {"audio_engine", &a_.engine},
              {"audio_engine.tick", &a_.tick}, {"radio_mgr", &a_.mgr},          {"radio_mgr.count", &a_.count},
              {"radio_mgr.list", &a_.list},    {"station.asset", &a_.asset},    {"image.bss_end", &a_.bssEnd},
              {"import.sceKernelMprotect", &a_.gotMprot}, {"import.__error", &a_.gotErr}};
  for (const auto& x : need)
    if (!sigs_.get(x.n, *x.v)) {
      if (!std::strcmp(x.n, "wave_player.sound_id"))
        logSinkAsync(LogLevel::Info, "native: signature value 'wave_player.sound_id' missing (this build needs 0x34): not installing");
      else
        logSinkAsync(LogLevel::Info, "native: signature value '%s' missing (gta6-sigs.txt from sigscan export)", x.n);
      return false;
    }
  // B2: the wave player's station sound id field offset is fixed for this game build.
  if (a_.soundId != 0x34) {
    logSinkAsync(LogLevel::Info, "native: wave_player.sound_id is %#llx, expected 0x34 for this game version: not installing",
                 (unsigned long long)a_.soundId);
    return false;
  }
  // The channel count (+0x78) and buffer id array (+0x8) are fixed by mixer.c's ABI as well.
  if (a_.channels != 0x78) {
    logSinkAsync(LogLevel::Info, "native: wave_player.channels is %#llx, expected 0x78 for this game version: not installing",
                 (unsigned long long)a_.channels);
    return false;
  }
  if (a_.buffers != 0x8) {
    logSinkAsync(LogLevel::Info, "native: wave_player.buffers is %#llx, expected 0x8 for this game version: not installing",
                 (unsigned long long)a_.buffers);
    return false;
  }
  // Module-relative values must stay in user space with room for their bytes (a wrapping or
  // escaping address would reach foreign memory). Struct offsets narrowed to uint32_t must fit.
  auto rvaOk = [this](uint64_t r) {
    uint64_t t = 0;
    return addVa(r, 8, t);
  };
  for (const uint64_t r : {a_.vt, a_.gen, a_.mixer, a_.engine, a_.mgr, a_.bssEnd, a_.gotMprot, a_.gotErr}) {
    if (!rvaOk(r)) {
      logSinkAsync(LogLevel::Info, "native: signature address %#llx is out of range: not installing", (unsigned long long)r);
      return false;
    }
  }
  for (const uint64_t o : {a_.pool, a_.tick, a_.count, a_.list, a_.asset}) {
    if (o > UINT32_MAX) {
      logSinkAsync(LogLevel::Info, "native: signature offset %#llx is out of range: not installing", (unsigned long long)o);
      return false;
    }
  }
  // Audited image facts: a table with live checks is treated as audited only when every live
  // check matched and the image's core RVAs, Title ID, bss end, both libkernel GOT entries, the
  // wave player vtable/GenerateFrame, audio engine, radio manager and mixer match the values of
  // an audited build (kAuditedBuilds). station_current_track must confirm it when the table was
  // not already marked audited. PPSA01547 01.003.001 and PPSA38500 01.003.001 share a bss end,
  // so pick by the attached title id as well (falling back to the first bss-end match).
  const AuditedBuild* ab = auditedBuildForBss(a_.bssEnd, attachedTitleId_);
  auto matchesAuditedCore = [this](const AuditedBuild& b) {
    if (!sigsAllChecksMatched_) return false;
    if (!attachedTitleId_.empty() && attachedTitleId_ != b.titleId) return false;
    const std::string mid = sigs_.meta("title_id");
    if (!mid.empty() && mid != b.titleId) return false;
    return a_.bssEnd == b.bssEnd && a_.gotMprot == b.gotMprot && a_.gotErr == b.gotErr && a_.vt == b.waveVtable &&
           a_.gen == b.waveGenerate && a_.engine == b.audioEngine && a_.mgr == b.radioMgr && a_.mixer == b.mixer;
  };
  uint64_t currentTrack = 0;
  const bool hasTrack = sigs_.get("station_current_track", currentTrack);
  const bool coreOk = ab && matchesAuditedCore(*ab);
  const bool fullAuditedOk = coreOk && hasTrack && currentTrack == ab->currentTrack;
  // Require 100% live checks and the core image facts. When the table carries station_current_track
  // it must match the audited build (a mismatch demotes even a table marked audited); an older
  // table without it keeps its checked/audited status from chooseSigs().
  sigsAudited_ = fullAuditedOk || (coreOk && !hasTrack && sigsAudited_);
  if (takeover_) {
    // M3: on an unaudited table the NoTrackHook (station_current_track patch) needs the export's
    // dual-verification marker; otherwise disable it while keeping mixer/unlock/name active.
    noTrackOn_ = sigsAudited_ || sigs_.meta("notrack_dual") == "1";
    if (!noTrackOn_)
      logSinkAsync(LogLevel::Info, "native: NoTrackHook disabled on unaudited table without meta.notrack_dual=1; "
                   "keeping mixer/unlock/name active");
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
    for (const auto& x : tk) {
      if (!sigs_.get(x.n, *x.v)) {
        logSinkAsync(LogLevel::Info, "native: signature value '%s' missing (the station takeover needs a newer gta6-sigs.txt)", x.n);
        return false;
      }
    }
    // Required takeover addresses (required: out of range means refuse) and struct offsets.
    if (!rvaOk(a_.currentTrack)) {
      logSinkAsync(LogLevel::Info, "native: takeover address %#llx is out of range: not installing",
                   (unsigned long long)a_.currentTrack);
      return false;
    }
    for (const uint64_t r : {a_.textVtable, a_.tCount, a_.tBitmap, a_.tPool, a_.tStride, a_.pad0, a_.cbVtable}) {
      if (!rvaOk(r)) {
        logSinkAsync(LogLevel::Info, "native: takeover address %#llx is out of range: not installing", (unsigned long long)r);
        return false;
      }
    }
    for (const uint64_t o : {a_.wheel, a_.callbacks, a_.listDirty, a_.padHeld, a_.tuned}) {
      if (o > UINT32_MAX) {
        logSinkAsync(LogLevel::Info, "native: takeover offset %#llx is out of range: not installing", (unsigned long long)o);
        return false;
      }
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
      // Out-of-range geofence values: the protection is off (Thrillbilly refuses to run without it).
      if (!(rvaOk(a_.vehVt) && rvaOk(a_.vehEvict) && rvaOk(a_.portVt) && rvaOk(a_.portEvict) && a_.evictSlot <= UINT32_MAX &&
            a_.reception <= UINT32_MAX)) {
        if (thrillbilly) {
          logSinkAsync(LogLevel::Info, "native: station geofence values out of range (Thrillbilly geofence protection needs them): not installing");
          return false;
        }
        logSinkAsync(LogLevel::Info, "native: station geofence values out of range: no geofence protection for station %08x", hash_);
        a_.vehVt = a_.vehEvict = a_.portVt = a_.portEvict = a_.evictSlot = a_.reception = 0;
        addrsOk = false;
      }
      auto findCheck = [this](uint64_t rva, uint64_t& out) {
        for (const auto& c : sigs_.checkEntries())
          if (c.first == rva) return addVa(c.second, 8, out);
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
    if (songLineOn_ && !loadTrackInfoAddrs(songLineAddrs_.track, base_, [this](const char* key, uint64_t& value) {
          if (!sigs_.get(key, value)) {
            logSinkAsync(LogLevel::Info, "native: signature value '%s' missing: song_line disabled (refresh gta6-sigs.txt)", key);
            return false;
          }
          // loadTrackInfoAddrs adds the image base to these module-relative values; the others are
          // struct offsets narrowed to uint32_t. Out of range disables the song line.
          static constexpr const char* kRvas[] = {"audio_engine", "track_info.stream_vtable", "track_info.clock_fn",
                                                  "track_info.handle_banks"};
          bool rva = false;
          for (const char* r : kRvas) rva = rva || !std::strcmp(key, r);
          uint64_t tmp = 0;
          if (rva ? !addVa(value, 8, tmp) : value > UINT32_MAX) {
            logSinkAsync(LogLevel::Info, "native: signature value '%s' out of range: song_line disabled", key);
            return false;
          }
          return true;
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
      if (iconOk && !(rvaOk(a_.iconBuckets) && rvaOk(a_.iconCounts) && rvaOk(a_.iconPages) && rvaOk(a_.iconSlots) &&
                      rvaOk(a_.iconVt) && a_.ui <= UINT32_MAX && a_.uiCount <= UINT32_MAX)) {
        logSinkAsync(LogLevel::Info, "native: icon signature values out of range: no album art on the wheel icon");
        iconOk = false;
      }
      if (iconOk) {  // Q4: structural spacing guard for the icon_index tables
        const bool spacingOk =
            a_.iconCounts > a_.iconPages && a_.iconBuckets > a_.iconCounts &&
            (a_.iconCounts - a_.iconPages) <= 0x10000 && (a_.iconBuckets - a_.iconCounts) <= 0x10000;
        if (!spacingOk) {
          logSinkAsync(LogLevel::Warn,
                       "native: icon_index spacing invalid (pages %#llx, counts %#llx, buckets %#llx): no album art on the wheel icon",
                       (unsigned long long)a_.iconPages, (unsigned long long)a_.iconCounts,
                       (unsigned long long)a_.iconBuckets);
          iconOk = false;
        }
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
      bool setRvasOk = a_.setTabHashOff <= UINT32_MAX;  // an offset inside the settings manager
      for (const uint64_t r :
           {a_.setTextLookup, a_.setTabPopulate, a_.setTabEnumFn, a_.setAddRow, a_.setRowPool, a_.setCommitRet, a_.setRowVtable,
            a_.setAttrCategory, a_.setAttrSection, a_.setAttrTitle, a_.setAttrDesc, a_.setAttrSort, a_.setAttrWidget,
            a_.setAttrUmin, a_.setAttrUmax, a_.setAttrUstep, a_.setAttrSmin, a_.setAttrSmax, a_.setAttrSstep, a_.setAttrNosave})
        setRvasOk = setRvasOk && rvaOk(r);
      if (settingsOk && !setRvasOk) {
        logSinkAsync(LogLevel::Info, "native: settings signature values out of range: no Pause -> Settings menu");
        settingsOk = false;
      }
      if (!sigsAudited_) {  // M7: never run the unverified wrapper/closure assumptions on an unaudited build
        logSinkAsync(LogLevel::Info, "native: settings_menu is disabled on unaudited game builds");
        settingsOk = false;
      }
      settingsSigsOk_.store(settingsOk);
    }
    a_.events = 0;
    if (!sigs_.get("script_events", a_.events))
      logSinkAsync(LogLevel::Info, "native: signature value 'script_events' missing: no live label (the wheel shows a new song when reopened)");
    if (a_.events && !rvaOk(a_.events)) {  // out of range: no live label (applyLiveLabel checks a_.events)
      logSinkAsync(LogLevel::Info, "native: signature value 'script_events' out of range: no live label");
      a_.events = 0;
    }
  }
  // The code probe, once per game session, after the table's signatures are verified and before
  // anything reads or writes game code (NoTrackHook's entry, SettingsMenu's two hooks). Only
  // mdbg is tried (GameMemory::probeCode) and a failed probe keeps the attachment. On failure
  // both code-hooking features stay off; the mixer, takeover, wheel text/icon/input continue.
  if (takeover_ && !codeProbed_) {
    codeProbed_ = true;
    bool ok = true;
    for (const uint64_t r : {a_.currentTrack, a_.setTextLookup, a_.setTabPopulate}) {
      uint64_t va = 0;
      if (ok && r && addVa(r, 8, va)) ok = probeCodeEntry(va);
    }
    codeReadable_ = ok;
    if (!ok)
      logSinkAsync(LogLevel::Info, "native: this console does not let the game's code be read: song-line hook and settings menu off");
  }
  if (!codeReadable_) {  // (a resolve that runs again sets both flags from the table once more)
    noTrackOn_ = false;
    settingsSigsOk_.store(false);
  }
  // Each window must fit wholly inside its padding: the bss tail page after the bss end, or (only
  // for the audited image, cross-checked by its GOT entries and a checked signature file) the
  // RELRO segment's page padding.
  // Block candidates (absolute), in blockFor's order. The bss end must leave room for all of them
  // (checked before the arithmetic), and each must be a plausible address.
  candidateBlocks_.clear();
  // Worst case: 0x3FFF (align) + 0x3FFFF (block align) + 0x80000 = 0xC3FFE, so the margin is 0xC4000.
  if (a_.bssEnd > UINT64_MAX - 0xC4000ull - uint64_t(kBlockChoices) * kBlockSize) {
    logSinkAsync(LogLevel::Info, "native: bss end %#llx out of range: no block candidates", (unsigned long long)a_.bssEnd);
    return false;
  }
  for (int i = 0; i < kBlockChoices; ++i) {
    uint64_t b = 0;
    if (addVa(blockFor(a_.bssEnd, i), kBlockSize, b)) candidateBlocks_.push_back(b);
  }
  if (candidateBlocks_.size() != size_t(kBlockChoices)) {
    logSinkAsync(LogLevel::Info, "native: block candidates do not fit the image: not installing");
    candidateBlocks_.clear();
    return false;
  }
  // Q5: every candidate must be safely inside rel32 reach of the image (not just the first).
  for (const uint64_t b : candidateBlocks_) {
    const int64_t rel = int64_t(b) - int64_t(base_);
    if (rel <= -0x70000000LL || rel >= 0x70000000LL) {
      logSinkAsync(LogLevel::Info, "native: block candidate %#llx is out of rel32 reach of the image base %#llx: not installing",
                   (unsigned long long)b, (unsigned long long)base_);
      candidateBlocks_.clear();
      return false;
    }
  }
  gaps_.clear();
  sharedGaps_ = 0;
  const bool relroAllowed = sigsAudited_ && coreOk && (!hasTrack || currentTrack == ab->currentTrack);
  // Fail closed for any build with skipBssTail by title ID as well as by the exact audited build:
  // when bss_end (or anything else) differs, ab is null and the tail would otherwise look free.
  // Scoped to the same 16 KiB .bss page as the skipBssTail build, so a near-shift of bss_end
  // (e.g. 0xE6E1DB0) still fails closed, while a completely different 16 KiB page is unaffected.
  bool skipBss = ab && ab->skipBssTail;
  if (!skipBss) {
    const std::string metaTitle = sigs_.meta("title_id");
    const uint64_t aPage = a_.bssEnd & ~0x3FFFull;
    for (const auto& b : kAuditedBuilds) {
      if (b.skipBssTail && (attachedTitleId_ == b.titleId || metaTitle == b.titleId) &&
          aPage == (b.bssEnd & ~0x3FFFull)) {
        skipBss = true;
        break;
      }
    }
  }
  for (int i = 0; i < kGapChoices; ++i) {
    const uint64_t gap = gapFor(a_.bssEnd, i);
    uint64_t gapVa = 0;
    if (!gap || !addVa(gap, 0x100, gapVa)) continue;
    const bool tail = i < kBssGapChoices;
    if (tail && skipBss) continue;
    if (!tail && !relroAllowed) continue;
    const uint64_t lo = tail ? a_.bssEnd : ab->relroFileEnd;
    const uint64_t hi = tail ? (a_.bssEnd + 0x3FFF) & ~0x3FFFull : ab->relroMapEnd;
    if (gap < lo || gap + 0x100 > hi) continue;
    gaps_.push_back(gapVa);
    if (tail) ++sharedGaps_;
  }
  // Safe .bss pocket windows (PPSA01547: beside ps5-fg-ng PR #281's reserved .bss area), appended
  // after the RELRO windows for the compiled-in audited table only (an external/synthetic table
  // must never add them, even when it matches the image facts). Not counted as shared, so
  // BlockMapper tries the RELRO windows first and emptyWindow() still zero-checks every byte live.
  if (relroAllowed && sigsBuiltinAudited_ && ab) {
    const uint64_t lo = a_.bssEnd, hi = (a_.bssEnd + 0x3FFF) & ~0x3FFFull;
    for (int i = 0; i < kSafeBssGapChoices; ++i) {
      const uint64_t gap = ab->safeBssGaps[i];
      uint64_t gapVa = 0;
      if (!gap || !addVa(gap, 0x100, gapVa)) continue;
      if (gap < lo || gap + 0x100 > hi) continue;
      gaps_.push_back(gapVa);
    }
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
  if (!mem_.read(base_ + a_.mgr, &mgr, 8) || !mgr || !mem_.read(mgr + a_.count, &count, 4) || !count ||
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
  // A block of ours is always readable; never read a mapping that isn't (see BlockMapper).
  const int prot = kern_.protection(b, kBlockSize);
  if (prot >= 0 && !(prot & 1)) return false;
  uint64_t tag[2] = {};
  if (mem_.read(b + kOffTag, tag, sizeof tag) && !std::memcmp(tag, kTag, 8) && tag[1] == b) return true;
  // Pre-tag legacy path: require full mixer-code byte-match AND state pointers; the
  // weak check (state pointers alone) could reuse a crashed partial install.
  std::vector<uint8_t> head(sizeof kMixer);
  uint64_t mixer = 0, engine = 0;
  return mem_.read(b, head.data(), head.size()) && std::memcmp(head.data(), kMixer, sizeof kMixer) == 0 &&
         mem_.read(b + kOffState + offsetof(MixerState, mixer), &mixer, 8) &&
         mem_.read(b + kOffState + offsetof(MixerState, engine), &engine, 8) && mixer == base_ + a_.mixer &&
         engine == base_ + a_.engine;
}

bool NativeSink::install(double now) {
  if (!resolve(now)) return false;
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
  const uint64_t slotVa = base_ + a_.vt;
  const uint64_t genVa = base_ + a_.gen;
  // Without live checks in the table, the game's own mprotect GOT entry must agree with the
  // kernel's libkernel symbol. Checked before anything is touched (the earlier-mixer unhook, the
  // mapper, which may reuse a block through that entry). Fail closed: no symbol or a mismatch.
  if (!sigsHaveChecks_) {
    const uint64_t lk = kern_.libkernelSymbol(BlockMapper::kNidMprotect);
    uint64_t got = 0;
    if (!lk || !mem_.read(base_ + a_.gotMprot, &got, 8) || got != lk) {
      logSinkAsync(LogLevel::Info, "native: no live checks in this table, and the game's mprotect GOT entry does not match libkernel (or the symbol is unavailable): not installing");
      nextTry_ = now + 30;
      return false;
    }
  }
  uint64_t old = 0;
  if (!mem_.read(slotVa, &old, 8) || !old) return why("wave player slot 0 unreadable");
  // Our mixer from an earlier run still installed (the payload died before uninstalling): take
  // it out of the chain first, so its block is never rewritten while the game runs it.
  if (std::find(candidateBlocks_.begin(), candidateBlocks_.end(), old) != candidateBlocks_.end() && isOurBlock(old)) {
    uint64_t prev = 0;
    if (!mem_.read(old + kOffState + offsetof(MixerState, old), &prev, 8) || !prev)
      return why("slot 0 holds our block but its chain pointer is unreadable");
    if (!isValidChainTarget(prev, genVa, old, true)) {
      logSinkAsync(LogLevel::Info, "native: an earlier mixer chains to %#llx, which is not usable: not unhooking it", (unsigned long long)prev);
      nextTry_ = now + 30;
      return false;
    }
    uint64_t readBack = 0;
    if (!mem_.read(slotVa, &readBack, 8) || readBack != old) {  // re-read: the slot must still hold our block
      logSinkAsync(LogLevel::Info, "native: slot 0 changed before the earlier mixer could be unhooked: retrying");
      nextTry_ = now + 3;
      return false;
    }
    logSinkAsync(LogLevel::Info, "native: an earlier mixer is still installed: unhooking it (chained to %#llx)", (unsigned long long)prev);
    mem_.write(slotVa, &prev, 8);
    readBack = 0;
    if (!mem_.read(slotVa, &readBack, 8) || readBack != prev) {
      logSinkAsync(LogLevel::Info, "native: unhooking the earlier mixer failed (slot holds %#llx)", (unsigned long long)readBack);
      nextTry_ = now + 10;
      return false;
    }
    sleepS(1);
    old = prev;
  }
  if (!isValidChainTarget(old, genVa, 0, true)) {
    logSinkAsync(LogLevel::Info, "native: wave player slot 0 holds %#llx, not usable as a chain target: not installing", (unsigned long long)old);
    nextTry_ = now + 30;
    return false;
  }
  const bool isGen = old == genVa;
  lastWhy_ = nullptr;

  BlockSpec spec;
  spec.slot = slotVa;
  spec.gaps = gaps_;
  spec.sharedGaps = sharedGaps_;
  spec.blocks = candidateBlocks_;
  spec.ours = [this](uint64_t b) { return isOurBlock(b); };
  spec.size = kBlockSize;
  spec.gotMprotect = base_ + a_.gotMprot;
  spec.gotError = base_ + a_.gotErr;
  spec.expectedSlot = old;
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
    // Is something still calling our mixer? Its call count and the game's audio tick, read 0.3 s
    // apart. The tick moves only while the game runs its audio; an unreadable one is unknown.
    auto readTick = [this](uint32_t& t) {
      uint64_t eng = 0;
      return mem_.read(base_ + a_.engine, &eng, 8) && eng && mem_.read(eng + a_.tick, &t, 4);
    };
    uint32_t c0 = 0, c1 = 0, t0 = 0, t1 = 0;
    const bool c0Ok = mem_.read(block + kOffState + offsetof(MixerState, calls), &c0, 4);
    const bool tickOk0 = readTick(t0);
    sleepS(0.3);
    const bool c1Ok = mem_.read(block + kOffState + offsetof(MixerState, calls), &c1, 4);
    const bool tickOk1 = readTick(t1);
    // An unreadable call count is unknown, not zero: defer without touching the block or slot 0.
    if (!c0Ok || !c1Ok) {
      if (!idleDeferLogged_) {
        idleDeferLogged_ = true;
        logSinkAsync(LogLevel::Info, "native: cannot read our reused mixer's call count; deferring reuse");
      }
      nextTry_ = now + 3;
      return false;
    }
    // Nothing calls our mixer while a foreign hook sits in slot 0 and the game's audio hasn't ticked
    // (paused, idle, or unreadable): whether that hook still chains to us can't be told yet.
    // Touch neither the block nor slot 0.
    if (!isGen && c1 == c0 && !(tickOk0 && tickOk1 && t1 != t0)) {
      if (!idleDeferLogged_) {
        idleDeferLogged_ = true;
        logSinkAsync(LogLevel::Info, "native: slot 0 holds %#llx while audio engine is paused/idle; deferring reuse until engine ticks",
             (unsigned long long)old);
      }
      nextTry_ = now + 3;
      return false;
    }
    idleDeferLogged_ = false;
    if (c1 != c0) {
      std::vector<uint8_t> head(sizeof kMixer);
      uint64_t chain = 0;
      if (!mem_.read(block, head.data(), head.size()) || std::memcmp(head.data(), kMixer, sizeof kMixer) ||
          !mem_.read(block + kOffState + offsetof(MixerState, old), &chain, 8) || !chain ||
          !isValidChainTarget(chain, genVa, block, true)) {
        logSinkAsync(LogLevel::Info, "native: an older mixer in our block is still called by %#llx: not touching it (restart the game)",
             (unsigned long long)old);
        nextTry_ = now + 300;
        return false;
      }
      // The observation above showed the chain moving. Before any live state is patched, the slot
      // must still hold what it held (this path writes no slot).
      uint64_t cur2 = 0;
      if (!mem_.read(slotVa, &cur2, 8) || cur2 != old || cur2 == block) {
        logSinkAsync(LogLevel::Info, "native: slot 0 changed while checking the reused mixer: retrying");
        nextTry_ = now + 3;
        return false;
      }
      const uint32_t tgt = uint32_t(target), on = 1;
      const float g = float(volume_.load()) / 100.0f / 32768.0f;
      const uint64_t mixerVa = base_ + a_.mixer, engineVa = base_ + a_.engine;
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
      block_ = block, old_ = chain, pid_ = sigPid_, blockBase_ = base_, target_ = target, targetMisses_ = 0;
      w_ = rpos, lastRpos_ = rpos, lastRposT_ = now, offAir_ = false, lastOffAirTicks_ = 0, gainDirty_ = false;
      lastCalls_ = c1, lastTick_ = tickOk1 ? t1 : 0, baselineValid_ = c1Ok && tickOk1, behind_ = true, nextCheck_ = 0;
      statTicks_ = statHits_ = statUnder_ = statSil_ = statSw_ = 0;
      seenFlushGen_ = pipe_ ? pipe_->flushGeneration() : 0;
      logSinkAsync(LogLevel::Info, "native: our mixer is still called by %#llx (it chained to us): staying behind it, station sound id %d",
           (unsigned long long)old, target);
      return true;
    }
  }

  // A reused block that is not running: the slot must still hold `old` before we overwrite it.
  if (mapper_.reused()) {
    uint64_t curSlot = 0;
    if (!mem_.read(slotVa, &curSlot, 8) || curSlot != old) {
      logSinkAsync(LogLevel::Info, "native: slot 0 changed before our reused block was written: retrying");
      nextTry_ = now + 3;
      return false;
    }
  }
  std::vector<uint8_t> back(sizeof kMixer);
  MixerState st{};
  st.old = old;
  st.mixer = base_ + a_.mixer;
  st.engine = base_ + a_.engine;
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
  // Read, compare, write narrows the race with another mod's hook; it is not an atomic CAS.
  uint64_t curSlot = 0;
  if (!mem_.read(slotVa, &curSlot, 8) || curSlot != old) {
    const uint32_t off = 0;
    const bool disOk = mem_.write(block + kOffState + offsetof(MixerState, enabled), &off, 4);
    logSinkAsync(LogLevel::Info, "native: slot 0 changed (now %#llx) while the mixer was prepared: not installing (mixer %s)",
         (unsigned long long)curSlot, disOk ? "disabled" : "disable FAILED");
    nextTry_ = now + 3;
    return false;
  }
  // Published only when a readback shows our block. The failure path never writes slot 0 again: it
  // holds `old` (nothing landed), or it is unreadable or another hook's (not ours to overwrite).
  (void)mem_.write(slotVa, &block, 8);
  uint64_t backSlot = 0;
  const bool readOk = mem_.read(slotVa, &backSlot, 8);
  if (!(readOk && backSlot == block)) {
    const uint32_t off = 0;
    const bool disOk = mem_.write(block + kOffState + offsetof(MixerState, enabled), &off, 4);  // pass-through, in case it is live
    if (readOk && backSlot == old) {
      logSinkAsync(LogLevel::Info, "native: installing the mixer failed: slot 0 still holds %#llx (not written): retrying (mixer %s)",
           (unsigned long long)old, disOk ? "disabled" : "disable FAILED");
    } else {
      logSinkAsync(LogLevel::Info, "native: installing the mixer failed: slot 0 %s (%#llx): not overwritten: retrying (mixer %s)",
           readOk ? "holds another hook" : "is unreadable", (unsigned long long)backSlot, disOk ? "disabled" : "disable FAILED");
    }
    sr::healthSnapshot().noteWarn(sr::Component::Mixer);
    nextTry_ = now + 3;
    return false;
  }
  block_ = block, old_ = old, pid_ = sigPid_, blockBase_ = base_, target_ = target, targetMisses_ = 0;
  w_ = 0, lastRpos_ = 0, lastRposT_ = now, offAir_ = false, lastOffAirTicks_ = 0, gainDirty_ = false;
  lastCalls_ = 0, lastTick_ = 0, baselineValid_ = false, behind_ = false, nextCheck_ = 0;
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
      mem_, WheelRefresh::Addrs{base_ + a_.events, base_ + a_.mgr, uint32_t(a_.list), uint32_t(a_.wheel)},
      WheelRefresh::Mode(want));
}

void NativeSink::stepTakeover(double now) {
  if (!tk_) {
    TakeoverAddrs t;
    t.mgrGlobal = base_ + a_.mgr;
    t.count = uint32_t(a_.count), t.list = uint32_t(a_.list), t.wheel = uint32_t(a_.wheel);
    t.callbacks = uint32_t(a_.callbacks), t.asset = uint32_t(a_.asset);
    t.currentTrack = codeReadable_ ? base_ + a_.currentTrack : 0;  // never inspect code when unreadable
    t.enableNoTrack = noTrackOn_ && codeReadable_;
    t.textVtable = base_ + a_.textVtable;
    t.listDirty = uint32_t(a_.listDirty), t.reception = uint32_t(a_.reception);
    t.text = {base_ + a_.tCount, base_ + a_.tBitmap, base_ + a_.tPool, base_ + a_.tStride};
    if (a_.vehVt && a_.vehEvict && a_.portVt && a_.portEvict && a_.evictSlot)
      t.evict = {base_ + a_.vehVt,   base_ + a_.vehEvict, base_ + a_.portVt,
                 base_ + a_.portEvict, uint32_t(a_.evictSlot),    uint32_t(a_.asset),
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
  if (!tk_ || !tk_->station() || !mem_.read(base_ + a_.mgr, &mgr, 8) || !mgr ||
      !mem_.read(mgr + a_.callbacks + 0x14, &count, 4) || !count || count > 16 ||
      !mem_.read(mgr + a_.callbacks + 0x18, &arr, 8) || !arr)
    return false;
  uint64_t ent[4] = {};
  const uint32_t n = std::min<uint32_t>(count, 4);
  if (!mem_.read(arr, ent, 8 * size_t(n))) return false;
  for (uint32_t i = 0; i < n; ++i) {
    uint64_t vt = 0;
    if (ent[i] && mem_.read(ent[i], &vt, 8) && vt == base_ + a_.cbVtable) return true;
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
  if (!mem_.read(base_ + a_.pad0 + a_.padHeld, &held, 4)) return;  // failed read while open: no synthesized release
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
  // Game memory is written only while it is still the process and image we installed into.
  const bool sameGame = mem_.attached() && mem_.pid() == pid_ && mem_.imageBase() == blockBase_ && GameMemory::isPlausibleImageBase(blockBase_);
  if (icon_ && sameGame) icon_->restore();
  icon_.reset();
  if (settingsMenu_) {
    if (sameGame) settingsMenu_->remove(true);
    settingsMenu_.reset();
  }
  if (tk_ && sameGame) tk_->undo(2.0, [this](double s) { sleepS(s); });
  tk_.reset();
  if (sameGame) {
    const uint64_t slotVa = blockBase_ + a_.vt;
    uint64_t cur = 0;
    bool restored = false;
    bool liveOldBad = false;
    if (mem_.read(slotVa, &cur, 8) && cur == block_) {
      // Restore the chain the live mixer really calls (old_ can be stale after a rechain whose readback failed).
      // Only a readable, non-self, non-block value is written back; otherwise slot 0 stays on our block.
      uint64_t liveOld = 0;
      const bool liveOldOk = mem_.read(block_ + kOffState + offsetof(MixerState, old), &liveOld, 8);
      if (liveOldOk && liveOld != 0 && !(liveOld >= block_ && liveOld < block_ + kBlockSize)) {
        old_ = liveOld;
        restored = mem_.write(slotVa, &old_, 8);
      } else {
        liveOldBad = true;
        logf("native: live MixerState.old could not be read (%s): slot 0 left in place, mixer disabled as a pass-through",
             liveOldOk ? "invalid or self-referential value" : "unreadable");
      }
    }
    // Threads already inside the mixer finish first; then nothing new mixes even if the slot
    // couldn't be put back (another mod chained in front of us): pass-through only.
    sleepS(1);
    const uint32_t off = 0;
    const bool disOk = mem_.write(block_ + kOffState + offsetof(MixerState, enabled), &off, 4);
    logf("native: mixer uninstalled %s, %s; block kept at %#llx",
         restored ? "ok" : liveOldBad ? "(slot 0 left on our block)" : "(slot changed: left chained)",
         disOk ? "disabled" : "disable FAILED",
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
  if (!mem_.attached()) {
    if (block_) {
      // One immediate re-attach: the same process (and so our block) may still be there.
      mem_.attach();
      const auto id = mem_.identity();
      if (!id.attached() || id.pid != pid_ || id.base != blockBase_ || id.titleId != attachedTitleId_) {
        resetSessionHandles();
        followGame();
        return;
      }
      // Re-attached to the exact process and image: the live session carries on.
    } else {
      followGame();
      if (now >= nextAttach_) {
        nextAttach_ = now + 3;
        if (mem_.attach()) logSinkAsync(LogLevel::Info, "native: game attached");
      }
      if (!mem_.attached()) return;
    }
  } else if (!block_ && now >= nextAttach_) {
    // An attach from before may be stale (the game can have been replaced): look again every 3 s.
    nextAttach_ = now + 3;
    mem_.attach();
    if (!mem_.attached()) {
      followGame();
      return;
    }
  }
  const bool identityChanged = followGame();
  if (block_ && (identityChanged || mem_.pid() != pid_ || mem_.imageBase() != blockBase_)) {  // a new game process: the old block went with it
    logSinkAsync(LogLevel::Info, "native: game restarted");
    resetSessionHandles();
  }
  if (!block_) {
    // No block yet (or none left): install, at most every 3 s.
    if (now >= nextTry_) {
      nextTry_ = now + 3;
      if (!install(now)) mem_.attach();  // a closed game can keep "reading" zeros: look it up again
      publishHealth(0, 0.0, 0);
    }
    return;
  }
  const uint64_t slotVa = base_ + a_.vt;
  if (now >= nextCheck_) {  // still ours? (another mod may hook again at game start)
    nextCheck_ = now + 1;
    uint64_t cur = 0;
    if (!mem_.read(slotVa, &cur, 8) || !cur) {
      logSinkAsync(LogLevel::Info, "native: game gone");
      resetSessionHandles();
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
    const bool callsOk = mem_.read(block_ + kOffState + offsetof(MixerState, calls), &calls, 4);
    const bool tickOk = mem_.read(base_ + a_.engine, &eng, 8) && eng && mem_.read(eng + a_.tick, &tick, 4);
    if (cur == block_) {
      // Ours: the live MixerState.old is the chain the mixer really calls (an earlier rechain whose
      // readback failed may have left old_ stale).
      uint64_t liveOld = 0;
      if (mem_.read(block_ + kOffState + offsetof(MixerState, old), &liveOld, 8) && liveOld) old_ = liveOld;
      behind_ = false;
    } else if (baselineValid_ && callsOk && calls != lastCalls_) {
      if (!behind_) logSinkAsync(LogLevel::Info, "native: slot 0 now %#llx, which still calls our mixer: staying behind it", (unsigned long long)cur);
      behind_ = true;
    } else if (baselineValid_ && callsOk && tickOk && calls == lastCalls_ && tick != lastTick_) {
      const char* const refusedBefore = lastRechainWhy_;
      if (!isValidChainTarget(cur, base_ + a_.gen, block_, true)) {
        // isValidChainTarget logs the reason once; the warning follows the same change, not every check.
        if (lastRechainWhy_ != refusedBefore) sr::healthSnapshot().noteWarn(sr::Component::Mixer);
      } else {
        // The slot must still hold cur right before we write it. MixerState.old goes first, then slot 0.
        // old_ and behind_ are committed to what the slot really holds afterwards; a rollback is only
        // claimed when it succeeded.
        uint64_t cur2 = 0;
        if (!mem_.read(slotVa, &cur2, 8) || cur2 != cur) {
          // the slot changed under us: the next check looks again
        } else if (!mem_.write(block_ + kOffState + offsetof(MixerState, old), &cur, 8)) {
          sr::healthSnapshot().noteWarn(sr::Component::Mixer);
        } else {
          (void)mem_.write(slotVa, &block_, 8);
          uint64_t after = 0;
          const bool readOk = mem_.read(slotVa, &after, 8);
          if (readOk && after == block_) {
            logSinkAsync(LogLevel::Info, "native: slot 0 replaced by %#llx, which bypasses us: chaining in front of it",
                 (unsigned long long)cur);
            old_ = cur;
            behind_ = false;
            lastRechainWhy_ = nullptr;
          } else if (readOk && after == cur) {
            // Our slot write did not land: slot 0 still holds cur, so MixerState.old goes back.
            const uint64_t oldFieldVa = block_ + kOffState + offsetof(MixerState, old);
            uint64_t rbBack = 0;
            const bool rbOk = mem_.write(oldFieldVa, &old_, 8) && mem_.read(oldFieldVa, &rbBack, 8) && rbBack == old_;
            logSinkAsync(LogLevel::Info, "native: re-chaining in front of %#llx failed (slot 0 still holds it): MixerState.old %s",
                 (unsigned long long)cur, rbOk ? "rolled back" : "rollback FAILED");
            sr::healthSnapshot().noteWarn(sr::Component::Mixer);
          } else if (readOk && after != cur && after != block_) {
            // A third hook replaced slot 0 and may now chain to us. Dropping cur from MixerState.old
            // would cut that chain, so it stays.
            old_ = cur;
            behind_ = true;
            logSinkAsync(LogLevel::Info, "native: a third hook replaced slot 0 (now %#llx) during re-chaining: keeping %#llx in our chain",
                 (unsigned long long)after, (unsigned long long)cur);
            sr::healthSnapshot().noteWarn(sr::Component::Mixer);
          } else {
            // Slot 0 can't be read back: whether it holds our block is unknown. No rollback, no claim.
            logSinkAsync(LogLevel::Info, "native: re-chaining in front of %#llx: slot 0 state unknown (not rolled back; checked again next step)",
                 (unsigned long long)cur);
            sr::healthSnapshot().noteWarn(sr::Component::Mixer);
          }
        }
      }
    }
    // The baseline is only ever a coherent pair (both reads good this second); otherwise it is dropped.
    if (callsOk && tickOk) {
      lastCalls_ = calls;
      lastTick_ = tick;
      baselineValid_ = true;
    } else {
      baselineValid_ = false;
    }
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
      resetSessionHandles();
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
        StationIcon::Addrs{base_ + a_.mgr, uint32_t(a_.ui), uint32_t(a_.uiCount), base_ + a_.iconBuckets,
                           base_ + a_.iconCounts, base_ + a_.iconPages, base_ + a_.iconSlots,
                           base_ + a_.iconVt, block_ + kOffState},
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
  if (!settingsSigsOk_.load() || !codeReadable_ || !block_) return;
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
    sa.textLookup = base_ + a_.setTextLookup;
    sa.tabHashOff = a_.setTabHashOff;  // an offset inside the settings manager, not an RVA
    sa.tabPopulate = base_ + a_.setTabPopulate;
    sa.tabEnumFn = base_ + a_.setTabEnumFn;
    sa.addRow = base_ + a_.setAddRow;
    sa.rowPool = base_ + a_.setRowPool;
    sa.commitRet = base_ + a_.setCommitRet;
    sa.rowVtable = base_ + a_.setRowVtable;
    sa.textObjectVtable = base_ + a_.textVtable;
    sa.attrGlobals[SR_ATTR_CATEGORY] = base_ + a_.setAttrCategory;
    sa.attrGlobals[SR_ATTR_SECTION] = base_ + a_.setAttrSection;
    sa.attrGlobals[SR_ATTR_TITLE] = base_ + a_.setAttrTitle;
    sa.attrGlobals[SR_ATTR_DESC] = base_ + a_.setAttrDesc;
    sa.attrGlobals[SR_ATTR_SORT] = base_ + a_.setAttrSort;
    sa.attrGlobals[SR_ATTR_WIDGET] = base_ + a_.setAttrWidget;
    sa.attrGlobals[SR_ATTR_UMIN] = base_ + a_.setAttrUmin;
    sa.attrGlobals[SR_ATTR_UMAX] = base_ + a_.setAttrUmax;
    sa.attrGlobals[SR_ATTR_USTEP] = base_ + a_.setAttrUstep;
    sa.attrGlobals[SR_ATTR_SMIN] = base_ + a_.setAttrSmin;
    sa.attrGlobals[SR_ATTR_SMAX] = base_ + a_.setAttrSmax;
    sa.attrGlobals[SR_ATTR_SSTEP] = base_ + a_.setAttrSstep;
    sa.attrGlobals[SR_ATTR_NOSAVE] = base_ + a_.setAttrNosave;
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

// The attached game process, image base and title id (one snapshot per call, M8). Runs every
// step: a new process, image or title drops everything resolved for the old session. Returns
// true when the state changed.
bool NativeSink::followGame() {
  const auto id = mem_.identity();
  if (!id.attached()) {
    const bool had = wasAttached_ || sigPid_ != -1 || base_ != 0 || !attachedTitleId_.empty();
    wasAttached_ = false;
    sigPid_ = -1;
    base_ = 0;
    attachedTitleId_.clear();
    sigsAllChecksMatched_ = false;
    sigsAudited_ = false;
    sigsBuiltinAudited_ = false;
    noTrackOn_ = false;
    codeProbed_ = false;
    codeReadable_ = true;
    if (had) {
      resetResolvedState();
      return true;
    }
    return false;
  }
  if (id.pid <= 0 || !GameMemory::isPlausibleImageBase(id.base)) {
    const bool had = wasAttached_ || sigPid_ != -1 || base_ != 0 || !attachedTitleId_.empty();
    wasAttached_ = false;
    sigPid_ = -1;
    base_ = 0;
    attachedTitleId_.clear();
    sigsAllChecksMatched_ = false;
    sigsAudited_ = false;
    sigsBuiltinAudited_ = false;
    noTrackOn_ = false;
    codeProbed_ = false;
    codeReadable_ = true;
    if (had) {
      resetResolvedState();
      return true;
    }
    return false;
  }
  wasAttached_ = true;
  if (id.pid != sigPid_ || id.base != base_ || id.titleId != attachedTitleId_) {
    sigPid_ = id.pid;
    base_ = id.base;
    attachedTitleId_ = id.titleId;
    sigsAllChecksMatched_ = false;
    sigsAudited_ = false;
    sigsBuiltinAudited_ = false;
    noTrackOn_ = false;
    codeProbed_ = false;
    codeReadable_ = true;
    resetResolvedState();
    return true;
  }
  return false;
}

// Everything resolved from the signatures for the current process: re-derived before use.
void NativeSink::resetResolvedState() {
  resolved_ = false;
  sigsOrigin_.clear();
  sigsRefused_ = false;
  sigsHaveChecks_ = false;
  sigsAllChecksMatched_ = false;
  sigsAudited_ = false;
  sigsBuiltinAudited_ = false;
  noTrackOn_ = false;
  codeProbed_ = false;
  codeReadable_ = true;
  sigFirstMismatchT_ = -1.0;
  sigRetryLogged_ = false;
  sigs_ = SigValues{};
  a_ = Addrs{};
  gaps_.clear();
  sharedGaps_ = 0;
  candidateBlocks_.clear();
  songLineAddrs_ = SongLineAddrs{};
  songLineOn_ = songLineCfg_;
  iconSigsOk_.store(false);
  settingsSigsOk_.store(false);
  nextTry_ = 0;
  lastWhy_ = nullptr;
  lastMapWhy_.clear();
  lastRechainWhy_ = nullptr;
  behind_ = false;
  targetMisses_ = 0;
  idleDeferLogged_ = false;
  appliedLiveLabel_ = -1;
  appliedIconOn_ = -1;
}

// The live block's session: the takeover, icon, settings, wheel and input state, and block_.
// Nothing here writes to the game (each object's destructor is trivial), so it is safe when the
// game is gone; the game's own undo happens in uninstall() while it is still the same process.
void NativeSink::resetSessionHandles() {
  block_ = 0, old_ = 0, pid_ = -1, blockBase_ = 0, target_ = -1;
  behind_ = false, targetMisses_ = 0, baselineValid_ = false;
  idleDeferLogged_ = false;
  tk_.reset();
  icon_.reset();
  settingsMenu_.reset();
  settingsRetryAt_ = 0, settingsRefused_ = false, settingsRetryLogged_ = false;
  wr_.reset();
  appliedLiveLabel_ = -1, appliedIconOn_ = -1;
  wasOpen_ = false;
  gesture_ = TriggerGesture{};
  nextPoll_ = 0;
  tkStatus_.store(StationTakeover::Status::Waiting);
  {
    std::lock_guard<std::mutex> l(textMu_);
    if (hintCtrl_.resetSession()) ++textGen_;
  }
  publishHealth(0, 0.0, 0);
}

void NativeSink::publishHealth(uint32_t ticks, double playersPerTick, uint32_t underruns) {
  sr::SinkNote n;
  n.stationHash = hash_;
  n.soundId = target_;
  n.mixer = !block_ ? sr::MixerHealth::Off : behind_ ? sr::MixerHealth::Standby : sr::MixerHealth::Installed;
  n.block = block_;
  n.ticks5s = ticks;
  n.playersPerTick = playersPerTick;
  n.underruns5s = underruns;
  sr::healthSnapshot().noteSink(n);
}

// Overflow-safe base_ + rva (also checks that the image base is plausible at all).
bool NativeSink::addVa(uint64_t rva, uint64_t span, uint64_t& out) const {
  constexpr uint64_t kUserSpaceEnd = 0x800000000000ull;  // the canonical lower half ends here
  if (!GameMemory::isPlausibleImageBase(base_) || rva > kUserSpaceEnd - base_ || span > kUserSpaceEnd - (base_ + rva))
    return false;
  out = base_ + rva;
  return true;
}

// The address is mapped with execute permission in the game (1 R, 2 W, 4 X from the kernel).
bool NativeSink::isExecutableCode(uint64_t va) {
  if (va == 0) return false;
  const int p = kern_.protection(va, 1);
  return p > 0 && (p & 4) != 0;
}

bool NativeSink::isCandidateBlock(uint64_t va) const {
  for (const uint64_t b : candidateBlocks_)
    if (va >= b && va - b < kBlockSize) return true;
  return false;
}

void NativeSink::rejectChain(const char* why) {
  if (!lastRechainWhy_ || std::strcmp(lastRechainWhy_, why)) logSinkAsync(LogLevel::Info, "native: not chaining to slot 0's target: %s", why);
  lastRechainWhy_ = why;
}

// May our mixer chain to va (the slot 0 value it would call)? Refused: 0, our own block (a loop),
// with rejectCandidates any block candidate (a stale or foreign mixer in one of our windows), and
// anything the game doesn't map executable. genVa (GenerateFrame) is always fine.
bool NativeSink::isValidChainTarget(uint64_t va, uint64_t genVa, uint64_t selfBlock, bool rejectCandidates) {
  if (!va) {
    rejectChain("zero");
    return false;
  }
  if (selfBlock && va >= selfBlock && va - selfBlock < kBlockSize) {
    rejectChain("our own block");
    return false;
  }
  if (va == genVa) return true;
  if (rejectCandidates && isCandidateBlock(va)) {
    rejectChain("a block candidate");
    return false;
  }
  if (!isExecutableCode(va)) {
    rejectChain("not executable code");
    return false;
  }
  return true;
}

bool NativeSink::prepare(PcmPipeline& pipe) {
  pipe_ = &pipe;
  scratch_.resize(size_t(kHighWater) * 2);
  seenFlushGen_ = pipe.flushGeneration();
  // The table is chosen against the running game; before it's readable (or while a mismatch is
  // still inside its startup grace), install() decides later: no refusal and no timer here.
  if (chooseSigs(-1.0)) return resolve(-1.0);
  return !sigsRefused_;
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
