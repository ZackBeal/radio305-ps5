// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "station_takeover.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "../platform/platform.hpp"
#include "game_memory.hpp"
#include "wheel_text.hpp"

namespace sr {

namespace {
constexpr uint64_t kAssetFlags = 0x1, kAssetOrder = 0xC, kAssetEffect = 0x2C;
constexpr unsigned kFieldMax = 80;  // bytes per text field
constexpr unsigned kRepairMax = 5;
constexpr double kRepairWindowS = 60.0;

std::string clean(const std::string& in) { return wheelField(in, kFieldMax); }
uint8_t ownedMaskFor(uint32_t hash) { return hash == StationTakeover::kThrillbillyHash ? 0x3Cu : 0x10u; }
uint8_t targetBitsFor(uint32_t hash) { return hash == StationTakeover::kThrillbillyHash ? 0x28u : 0x00u; }
}  // namespace

StationTakeover::StationTakeover(GameMemory& mem, const TakeoverAddrs& a, uint64_t block, uint32_t hash,
                                 const SongLineAddrs* songLine)
    : m_(mem), a_(a), block_(block), hash_(hash), hook_(mem, a.currentTrack, block + kOffStub) {
  if (a.evict.valid()) evict_ = std::make_unique<EvictHook>(mem, a.evict, block);
  want_ = format("Spotify", "", "");
  if (songLine) {
    songLine_.emplace(mem, *songLine, block);
    compact_ = fallback_ = want_;
  }
}

std::string StationTakeover::format(const std::string& channel, const std::string& title, const std::string& artist,
                                    const std::string& hint) {
  std::string s = clean(channel);
  if (s.empty()) s = "Spotify";
  for (const std::string& f : {clean(title), clean(artist)})
    if (!f.empty()) s += "~n~" + f;
  if (!hint.empty()) s += "~n~" + hint;  // right under the song (a hint starting with ~n~ adds a gap)
  return s;
}

void StationTakeover::setText(const std::string& channel, const std::string& title, const std::string& artist,
                              const std::string& hint) {
  want_ = format(channel, title, artist, hint);
  if (songLine_) {
    fallback_ = want_;
    compact_ = format(channel, "", "", hint);
    if (songLayout_) want_ = compact_;
    songLine_->setText(title, artist);
  }
}

bool StationTakeover::save() { return m_.write(block_ + kOffState, &s_, sizeof s_); }

bool StationTakeover::readMgr(Mgr& g) {
  if (!m_.read(a_.mgrGlobal, &g.ptr, 8) || !g.ptr || !m_.read(g.ptr + a_.count, &g.count, 4) ||
      !m_.read(g.ptr + a_.wheel, &g.wheel, 4) || !g.count || g.count > 512 || !g.wheel || g.wheel > g.count)
    return false;
  if (index_ >= 0 && uint32_t(index_) < g.count) {  // cheap: still where it was last time?
    uint64_t s = 0, asset = 0;
    uint32_t h = 0;
    if (m_.read(g.ptr + a_.list + uint64_t(index_) * 8, &s, 8) && s && m_.read(s + a_.asset, &asset, 8) && asset &&
        m_.read(asset + 8, &h, 4) && h == hash_) {
      g.index = index_, g.station = s, g.asset = asset;
      return true;
    }
  }
  std::vector<uint64_t> list(g.count);
  if (!m_.read(g.ptr + a_.list, list.data(), 8 * size_t(g.count))) return false;
  for (uint32_t i = 0; i < g.count; ++i) {
    uint64_t asset = 0;
    uint32_t h = 0;
    if (list[i] && m_.read(list[i] + a_.asset, &asset, 8) && asset && m_.read(asset + 8, &h, 4) && h == hash_) {
      g.index = int(i), g.station = list[i], g.asset = asset;
      return true;
    }
  }
  return false;
}

bool StationTakeover::wheelOpen(uint64_t mgr) {
  uint32_t n = 1;  // unreadable = treat as open
  m_.read(mgr + a_.callbacks + 0x14, &n, 4);  // the callback list {u32 cap, u32 count, u64 entries} at +0x10
  return n != 0;
}

bool StationTakeover::loadState() {
  Saved rec{};
  if (!m_.read(block_ + kOffState, &rec, sizeof rec)) return false;
  if (!std::memcmp(rec.magic, "TKV2", 4) && rec.version == 2 && rec.hash == hash_ && rec.station) {
    s_ = rec;
    if (s_.nText > kMaxText) s_.nText = kMaxText;
    if (s_.ownedMask == 0) s_.ownedMask = ownedMaskFor(hash_);
    logf("takeover: found an earlier run's state (unlocked %u, %u text object(s)): continuing from it", s_.unlocked,
         s_.nText);
  } else {
    SavedV1 v1{};
    if (!m_.read(block_ + kOffState, &v1, sizeof v1)) return false;
    s_ = Saved::blank();
    if (!std::memcmp(v1.magic, "TKOV", 4) && v1.hash == hash_ && v1.station && v1.nText <= kMaxText) {
      legacy_ = v1;
      hasLegacy_ = true;
      logf("takeover: found an earlier TKOV state (%u text object(s)): migrating", v1.nText);
    }
  }
  textBuf_ = 0;
  for (unsigned i = 0; i < s_.nText; ++i) {
    uint64_t vt = 0, p = 0;
    const uint64_t obj = s_.texts[i].object;
    if (!obj) continue;
    if (m_.read(obj, &vt, 8) && vt == a_.textVtable && m_.read(obj + 8, &p, 8)) {
      if (p == buf(1)) {
        textBuf_ = 1;
        break;
      }
      if (p == buf(0)) {
        textBuf_ = 0;
        break;
      }
    }
  }
  return true;
}

bool StationTakeover::migrate(const Mgr& g) {
  if (!hasLegacy_) return true;
  if (legacy_.hash != hash_ || legacy_.station != g.station || legacy_.nText > kMaxText) {
    hasLegacy_ = false;
    logf("takeover: earlier TKOV state does not match the station: ignored");
    return true;
  }
  // Adopt the current asset only if its unrelated bits and order look like our old unlock or the
  // game's own original: never write old originals into a replaced asset. A transient read
  // failure keeps the legacy record untouched so the next step can retry.
  uint8_t flags = 0;
  uint32_t order = 0;
  if (!m_.read(g.asset + kAssetFlags, &flags, 1) || !m_.read(g.asset + kAssetOrder, &order, 4)) {
    wait("reading the station asset failed (migrating an earlier TKOV state)");
    return false;
  }
  hasLegacy_ = false;
  Saved m = Saved::blank();
  std::memcpy(m.magic, "TKV2", 4);
  m.version = 2;
  m.unlocked = legacy_.unlocked ? 1 : 0;
  m.origFlags = legacy_.origFlags;
  m.ownedMask = ownedMaskFor(hash_);
  m.hash = legacy_.hash;
  m.origOrder = legacy_.origOrder;
  m.origEffect = legacy_.origEffect;
  m.nText = legacy_.nText;
  m.station = legacy_.station;
  for (uint32_t i = 0; i < m.nText; ++i) m.texts[i] = {legacy_.textObj[i], legacy_.textOrig[i]};
  const uint8_t keep = uint8_t(~m.ownedMask);
  const bool unrelatedSame = (flags & keep) == (m.origFlags & keep);
  const bool orderKnown = order == m.origOrder || order == 24000u ||
                          (order >= 23000u && order <= 25000u && (order % 1000u) == 0u);
  if (unrelatedSame && orderKnown)
    m.asset = g.asset;
  else
    m.unlocked = 0;
  s_ = m;
  save();
  logf("takeover: migrated an earlier TKOV state (unlocked %u, %u text object(s), asset %#llx)", s_.unlocked, s_.nText,
       (unsigned long long)s_.asset);
  return true;
}

bool StationTakeover::pickOrder(const Mgr& g, uint32_t& no) {
  uint32_t maxOrder = 0;
  bool ok = true;
  if (g.wheel) {
    std::vector<uint64_t> list(g.wheel);
    if (!m_.read(g.ptr + a_.list, list.data(), 8 * size_t(g.wheel))) {
      ok = false;
    } else {
      for (uint32_t i = 0; i < g.wheel; ++i) {
        const uint64_t st = list[i];
        if (!st || st == g.station) continue;
        uint64_t asset = 0;
        if (!m_.read(st + a_.asset, &asset, 8) || !asset) continue;
        uint8_t f = 0;
        uint32_t order = 0;
        if (!m_.read(asset + kAssetFlags, &f, 1) || !m_.read(asset + kAssetOrder, &order, 4)) continue;
        if ((f & 0x0Cu) == 0x04u || (f & 0x30u) == 0x10u) continue;
        if (order >= 100000u) continue;
        if (order > maxOrder) maxOrder = order;
      }
    }
  }
  if (maxOrder == 0)
    no = 24000u;
  else
    no = std::clamp<uint32_t>(maxOrder + 1000u, 24000u, 99999u);
  return ok;
}

bool StationTakeover::unlock(const Mgr& g, double now) {
  if (!a_.listDirty) {
    wait("radio manager list-dirty offset missing: cannot unlock");
    return false;
  }
  if (wheelOpen(g.ptr)) {
    wait("waiting for the radio wheel to close (to unlock the station)");
    return false;
  }
  const bool fresh = !s_.unlocked;
  if (!s_.unlocked) {
    uint8_t flags = 0;
    uint32_t order = 0, effect = 0;
    if (!m_.read(g.asset + kAssetFlags, &flags, 1) || !m_.read(g.asset + kAssetOrder, &order, 4) ||
        !m_.read(g.asset + kAssetEffect, &effect, 4)) {
      wait("reading the station asset failed");
      return false;
    }
    if (hash_ != kThrillbillyHash && (flags & 0x0Cu) == 0x04u) {
      if (unsupported_ != int(flags)) {
        logf("takeover: station %08x is locked (asset+1 %02x): unsupported eligibility", hash_, flags);
        unsupported_ = int(flags);
      }
      wait("station is locked: unsupported eligibility");
      return false;
    }
    std::memcpy(s_.magic, "TKV2", 4);
    s_.version = 2;
    s_.hash = hash_;
    s_.station = g.station;
    s_.asset = g.asset;
    s_.ownedMask = ownedMaskFor(hash_);
    s_.origFlags = flags;
    s_.origOrder = order;
    s_.origEffect = effect;
    s_.unlocked = 1;
    if (!save()) {
      s_.unlocked = 0;
      s_.asset = 0;
      save();
      wait("saving the unlock record failed");
      return false;
    }
  } else {
    if (s_.asset != g.asset) {
      disarmEvict();
      logf("takeover: station asset changed (%#llx -> %#llx): unlock invalidated", (unsigned long long)s_.asset,
           (unsigned long long)g.asset);
      s_.unlocked = 0;
      s_.asset = 0;
      s_.origFlags = 0;
      s_.origOrder = 0;
      s_.origEffect = 0;
      phase_ = Phase::Idle;
      sortRetries_ = 0;
      sortBackoffSince_ = 0;
      save();
      wait("station asset changed");
      return false;
    }
    if (s_.ownedMask == 0) s_.ownedMask = ownedMaskFor(hash_);
  }
  uint8_t curFlags = 0;
  uint32_t curOrder = 0;
  if (!m_.read(g.asset + kAssetFlags, &curFlags, 1) || !m_.read(g.asset + kAssetOrder, &curOrder, 4)) {
    wait("reading the station asset failed");
    return false;
  }
  uint32_t no = 24000u;
  pickOrder(g, no);
  const uint8_t mask = s_.ownedMask ? s_.ownedMask : ownedMaskFor(hash_);
  const uint8_t target = targetBitsFor(hash_);
  const uint32_t ne = 0xFFFFFFFFu;
  bool assetWrote = false;
  auto failPre = [&](const char* msg) {
    wait(msg);
    if (fresh && !assetWrote) {
      s_.unlocked = 0;
      s_.asset = 0;
      s_.origFlags = 0;
      s_.origOrder = 0;
      s_.origEffect = 0;
      save();
      logf("takeover: unlock write failed before the asset changed: rolled the claim back");
    }
    return false;
  };
  if (a_.reception) {
    const float rec = 1.0f;
    if (!m_.write(g.station + a_.reception, &rec, sizeof rec)) return failPre("writing station reception failed");
  }
  if (!m_.write(g.asset + kAssetOrder, &no, 4)) return failPre("writing the asset order failed");
  assetWrote = true;
  if (!m_.write(g.asset + kAssetEffect, &ne, 4)) return failPre("writing the asset effect failed");
  const uint8_t nf = uint8_t((curFlags & uint8_t(~mask)) | target);
  if (!m_.write(g.asset + kAssetFlags, &nf, 1)) return failPre("writing the asset flags failed");
  const uint8_t one = 1;
  const bool marked = m_.write(g.ptr + a_.listDirty, &one, 1);
  logf("takeover: station %08x unlocked %s: flags %02x -> %02x, order %u -> %u, effect %08x, list-dirty flag %s", hash_,
       marked ? "ok" : "partial", curFlags, nf, curOrder, no, ne, marked ? "set" : "FAILED");
  phase_ = Phase::PendingSort;
  active_ = false;
  sortSince_ = now;
  sortRetries_ = 0;
  sortBackoffSince_ = 0;
  wait("waiting for the game to sort the station onto the wheel");
  return true;
}

void StationTakeover::pendingSort(const Mgr& g, double now) {
  // Re-validate eligibility before retrying: a zone/reload can overwrite the owned flags while
  // we wait for the sort. Go back to PendingApply (originals kept) so unlock() reconciles.
  if (g.asset != s_.asset) {
    phase_ = Phase::PendingApply;
    sortRetries_ = 0;
    sortBackoffSince_ = 0;
    active_ = false;
    wait("station asset changed while waiting for the sort");
    return;
  }
  uint8_t curFlags = 0;
  if (!m_.read(g.asset + kAssetFlags, &curFlags, 1)) {
    wait("reading the station asset failed");
    return;
  }
  const uint8_t mask = s_.ownedMask ? s_.ownedMask : ownedMaskFor(hash_);
  const uint8_t target = targetBitsFor(hash_);
  if ((curFlags & mask) != target) {
    logf("takeover: station %08x flags changed while waiting for the sort (%02x): applying again", hash_, curFlags);
    phase_ = Phase::PendingApply;
    sortRetries_ = 0;
    sortBackoffSince_ = 0;
    active_ = false;
    wait("station eligibility changed while waiting for the sort: applying again");
    return;
  }
  if (g.index >= 0 && g.index < int(g.wheel)) {
    phase_ = Phase::Ready;
    sortRetries_ = 0;
    sortBackoffSince_ = 0;
    logf("takeover: station %08x sorted onto the wheel (index %d of %u)", hash_, g.index, g.wheel);
    repair(g, now);
    return;
  }
  if (sortRetries_ >= 3) {
    if (sortBackoffSince_ == 0) {
      sortBackoffSince_ = now;
      logf("takeover: station %08x not sorted after 3 retries: backing off %.0f s before applying again", hash_, 10.0);
    } else if (now - sortBackoffSince_ >= 10.0) {
      logf("takeover: station %08x sort backoff over: applying again", hash_);
      sortBackoffSince_ = 0;
      sortRetries_ = 0;
      sortSince_ = 0;
      phase_ = Phase::PendingApply;
      active_ = false;
      wait("station was not sorted: applying again");
      return;
    }
    wait("waiting for the game to sort the station onto the wheel (backing off)");
    return;
  }
  if (now - sortSince_ >= 2.0 && !wheelOpen(g.ptr) && sortRetries_ < 3 && a_.listDirty) {
    const uint8_t one = 1;
    if (m_.write(g.ptr + a_.listDirty, &one, 1)) {
      ++sortRetries_;
      if (sortRetries_ == 1)
        logf("takeover: station %08x not on the wheel after %.1f s: marked the list dirty again", hash_,
             now - sortSince_);
    }
  }
  wait("waiting for the game to sort the station onto the wheel");
}

void StationTakeover::repair(const Mgr& g, double now) {
  if (!s_.unlocked || releasing_) return;
  uint8_t flags = 0;
  if (!m_.read(g.asset + kAssetFlags, &flags, 1)) return;
  const uint8_t mask = s_.ownedMask ? s_.ownedMask : ownedMaskFor(hash_);
  const uint8_t target = targetBitsFor(hash_);
  repairs_.erase(std::remove_if(repairs_.begin(), repairs_.end(),
                                [now](double t) { return now - t >= kRepairWindowS; }),
                 repairs_.end());
  if (repairBackoff_ && repairs_.empty()) {
    repairBackoff_ = false;
    logf("takeover: invariant repair backoff cleared (the %.0f s window is empty)", kRepairWindowS);
  }
  if ((flags & mask) == target) {
    repairWheelLogged_ = false;
    return;
  }
  // Defer eligibility-changing repairs while the wheel is open: the wheel stays read-only and
  // the list-dirty flag is always delivered together with the repair once it closes.
  if (wheelOpen(g.ptr)) {
    if (!repairWheelLogged_) {
      logf("takeover: station %08x flag repair deferred while the radio wheel is open", hash_);
      repairWheelLogged_ = true;
    }
    return;
  }
  repairWheelLogged_ = false;
  if (repairs_.size() >= kRepairMax) {
    if (!repairBackoff_) {
      logf("takeover: invariant repair backoff after %u repairs in %.0f s", kRepairMax, kRepairWindowS);
      repairBackoff_ = true;
    }
    return;
  }
  repairs_.push_back(now);
  const uint8_t nf = uint8_t((flags & uint8_t(~mask)) | target);
  if (!m_.write(g.asset + kAssetFlags, &nf, 1)) {
    logf("takeover: station %08x flag repair failed (%02x -> %02x)", hash_, flags, nf);
    return;
  }
  logf("takeover: station %08x flags repaired %02x -> %02x", hash_, flags, nf);
  if (a_.listDirty) {
    const uint8_t one = 1;
    if (!m_.write(g.ptr + a_.listDirty, &one, 1))
      logf("takeover: station %08x list-dirty flag write failed after repair", hash_);
  }
}

bool StationTakeover::ownership(const Mgr& g, double now) {
  if (phase_ == Phase::Idle) {
    if (g.index >= 0 && g.index < int(g.wheel))
      phase_ = Phase::Ready;
    else
      phase_ = Phase::PendingApply;
  }
  if (phase_ == Phase::Ready) {
    if (g.index >= 0 && g.index < int(g.wheel)) {
      repair(g, now);
      return true;
    }
    logf("takeover: station %08x dropped off the wheel (index %d, wheel %u): applying again", hash_, g.index, g.wheel);
    phase_ = Phase::PendingApply;
    active_ = false;
  }
  if (phase_ == Phase::PendingSort) {
    pendingSort(g, now);
    return phase_ == Phase::Ready;
  }
  if (!s_.unlocked && g.index >= 0 && g.index < int(g.wheel)) {
    phase_ = Phase::Ready;
    return true;
  }
  if (!unlock(g, now)) return false;
  return phase_ == Phase::Ready;
}

bool StationTakeover::undoUnlock(const Mgr& g) {
  if (wheelOpen(g.ptr)) {
    wait("waiting for the radio wheel to close (to undo the unlock)");
    return false;
  }
  if (!a_.listDirty) {
    wait("radio manager list-dirty offset missing: unlock not undone");
    return false;
  }
  if (g.station != s_.station) {
    wait("station object changed: unlock not undone");
    return false;
  }
  if (g.asset != s_.asset) {
    logf("takeover: station asset changed (%#llx -> %#llx): not restoring old values into the new asset",
         (unsigned long long)s_.asset, (unsigned long long)g.asset);
    return true;  // the old asset is gone: nothing of ours is owed in the current asset
  }
  uint8_t cur = 0;
  if (!m_.read(g.asset + kAssetFlags, &cur, 1)) {
    wait("reading the station asset failed");
    return false;
  }
  const uint8_t mask = s_.ownedMask ? s_.ownedMask : ownedMaskFor(hash_);
  const uint8_t rf = uint8_t((cur & uint8_t(~mask)) | (s_.origFlags & mask));
  bool ok = m_.write(g.asset + kAssetFlags, &rf, 1);
  ok = ok && m_.write(g.asset + kAssetOrder, &s_.origOrder, 4);
  ok = ok && m_.write(g.asset + kAssetEffect, &s_.origEffect, 4);
  const uint8_t one = 1;
  const bool marked = ok && m_.write(g.ptr + a_.listDirty, &one, 1);
  logf("takeover: station back off the wheel %s: flags %02x -> %02x, order %u, effect %08x, list-dirty flag %s",
       ok && marked ? "ok" : "FAILED", cur, rf, s_.origOrder, s_.origEffect, marked ? "set" : "not set");
  return ok && marked;
}

bool StationTakeover::evictRemove() {
  if (!evict_) return true;
  if (evict_->remove()) return true;
  const std::string w = evict_->why() ? evict_->why() : "refused";
  logf("takeover: reception hook could not be removed: %s", w.c_str());
  evictWhy_ = w;
  return false;
}

bool StationTakeover::armEvict(const Mgr& g, double now) {
  if (!evict_) return false;
  bool armed = evict_->armedFor(g.station, g.asset);
  if (evictDisarmPending_ || (evict_->needsDisarm() && !armed)) {
    if (!disarmEvict()) {
      active_ = false;
      wait("waiting to disarm previous evict hook");
      return false;
    }
    armed = evict_->armedFor(g.station, g.asset);
  }
  if (armed) {
    evictRemoved_ = false;
    evictWhy_.clear();
    return true;
  }
  const bool sameTarget = evictTryStation_ == g.station && evictTryAsset_ == g.asset;
  if (sameTarget && !evictWhy_.empty() && now < evictRetryAt_) return false;  // refusal backoff
  evictTryStation_ = g.station;
  evictTryAsset_ = g.asset;
  if (evict_->arm(g.station, g.asset)) {
    evictRemoved_ = false;
    evictWhy_.clear();
    evictDisarmPending_ = false;
    evictRetryAt_ = 0;
    return true;
  }
  const std::string w = evict_->why() ? evict_->why() : "refused";
  if (w != evictWhy_ || !sameTarget) {
    logf("takeover: reception hook: %s", w.c_str());
  }
  evictWhy_ = w;
  evictRetryAt_ = now + 10.0;
  return false;
}

bool StationTakeover::disarmEvict() {
  if (!evict_) return true;
  if (!evict_->armed() && !evict_->needsDisarm() && !evictDisarmPending_) return true;
  if (evict_->disarm()) {
    evictDisarmPending_ = false;
    return true;
  }
  if (!evictDisarmPending_) {
    const std::string w = evict_->why() ? evict_->why() : "failed";
    logf("takeover: reception hook disarm failed (%s): will retry", w.c_str());
  }
  evictDisarmPending_ = true;
  return false;
}

// Records newly found text objects of the station (with their original strings).
void StationTakeover::adopt(const std::vector<uint64_t>& objs) {
  for (uint64_t obj : objs) {
    uint64_t f[2] = {};
    if (!m_.read(obj, f, sizeof f) || f[0] != a_.textVtable) continue;
    unsigned i = 0;
    while (i < s_.nText && s_.texts[i].object != obj) ++i;
    if (i < s_.nText || s_.nText == kMaxText) continue;
    s_.texts[s_.nText].object = obj;
    s_.texts[s_.nText].original = (f[1] == buf(0) || f[1] == buf(1)) ? 0 : f[1];  // 0 = unknown
    ++s_.nText;
    save();
    logf("takeover: station name text object %#llx (was %#llx)", (unsigned long long)obj, (unsigned long long)f[1]);
  }
}

// Points every known text object at our current buffer (once it holds text). An object that is
// no longer a text object (the game freed it) is dropped and the lookup runs again.
void StationTakeover::pointAll() {
  if (shown_.empty()) return;
  const uint64_t ours = buf(textBuf_);
  for (unsigned i = 0; i < s_.nText;) {
    uint64_t f[2] = {};
    if (!m_.read(s_.texts[i].object, f, sizeof f) || f[0] != a_.textVtable) {
      logf("takeover: text object %#llx is gone: looking the name up again", (unsigned long long)s_.texts[i].object);
      s_.texts[i] = s_.texts[s_.nText - 1];
      --s_.nText;
      save();
      nextScan_ = 0;
      continue;
    }
    if (f[1] != ours) {
      if (f[1] != buf(0) && f[1] != buf(1)) {  // the game put a string back: that is the original now
        s_.texts[i].original = f[1];
        save();
        logf("takeover: the game reset text object %#llx: pointing it at our text again",
             (unsigned long long)s_.texts[i].object);
      }
      m_.write(s_.texts[i].object + 8, &ours, 8);
    }
    ++i;
  }
}

bool StationTakeover::writeText() {
  const uint8_t spare = uint8_t(1 - textBuf_);
  std::string t = want_.substr(0, kTextMax - 1);
  if (!m_.write(buf(spare), t.c_str(), t.size() + 1)) return false;
  const uint64_t p = buf(spare);
  for (unsigned i = 0; i < s_.nText; ++i) {
    uint64_t vt = 0;
    if (m_.read(s_.texts[i].object, &vt, 8) && vt == a_.textVtable) m_.write(s_.texts[i].object + 8, &p, 8);
  }
  // An open wheel keeps the char* it read when it opened (live 2026-12-10: the song changed only
  // after reopening), but reads the string itself every frame (radio-probe `nameupdate`): so the
  // old buffer gets the new text too. A reader can never run off it: byte kTextMax-1 is always 0.
  m_.write(buf(textBuf_), t.c_str(), t.size() + 1);
  {
    uint64_t nowp = 0;
    const bool rd = s_.nText && m_.read(s_.texts[0].object + 8, &nowp, 8);
    logf("takeover: text written to both buffers (now %#llx%s): \"%.60s\"", (unsigned long long)(rd ? nowp : 0),
         rd && nowp == p ? "" : ", NOT our pointer", t.c_str());
  }
  textBuf_ = spare;
  save();
  shown_ = want_;
  return true;
}

StationTakeover::Status StationTakeover::step(double now) {
  const Status status = stepStation(now);
  if (!songLine_) return status;
  songChanged_ = false;
  if (status == Status::Active) {
    if (a_.enableNoTrack) songChanged_ = songLine_->step(now, st_, hook_);
  } else if (songLine_->ours()) {
    if (a_.enableNoTrack) hook_.suppress(st_, true);
    songLine_->restore();
  }
  const bool showLine = status == Status::Active && songLine_->ours();
  if (showLine != songLayout_) {
    songLayout_ = showLine;
    want_ = showLine ? compact_ : fallback_;
    if (status == Status::Active && want_ != shown_ && s_.nText) writeText();
    songChanged_ = true;
    logf("takeover: song line %s", showLine ? "active" : "back to name text");
  }
  return status;
}

StationTakeover::Status StationTakeover::stepStation(double now) {
  if (aside_) return Status::SteppedAside;
  if (active_ && want_ != shown_ && s_.nText) writeText();  // new song: no need to wait for the check
  if (!releasing_ && scan_.running() && scan_.step(m_, kScanSlice)) {  // the text lookup, a slice per call
    adopt(scan_.found());
    if (s_.nText && want_ != shown_) writeText();
    pointAll();
  }
  if (now < next_) return releasing_ ? Status::SteppedAside : active_ ? Status::Active : Status::Waiting;
  next_ = now + 1;
  if (!loaded_) {  // state an earlier run left in our block (this game session)
    if (!loadState()) {
      active_ = false;
      return wait("waiting to read saved takeover state"), Status::Waiting;
    }
    loaded_ = true;
    if (songLine_) songLine_->restore();
    else SongLine::recoverWhileDisabled(m_, block_, a_.textVtable);
  }
  Mgr g;
  if (!readMgr(g)) {
    disarmEvict();
    phase_ = Phase::Idle;  // reset transient sort state; keep s_.unlocked and the saved record
    sortRetries_ = 0;
    sortSince_ = 0;
    sortBackoffSince_ = 0;
    active_ = false;
    return wait("radio not loaded (station not in the list yet)"), Status::Waiting;
  }
  if (hasLegacy_) {
    if (legacy_.station == g.station) {
      if (!migrate(g)) {
        active_ = false;
        return Status::Waiting;
      }
    } else {
      hasLegacy_ = false;
    }
  }
  // Independently observed target: a changed station or asset (even for an already-visible
  // station whose s_.asset stays 0) disarms the old hook and re-arms for the new pair.
  if (g.station != obsStation_ || g.asset != obsAsset_) {
    if (obsStation_ || obsAsset_) {
      disarmEvict();
      evictRetryAt_ = 0;
      evictTryStation_ = 0;
      evictTryAsset_ = 0;
      evictWhy_.clear();
    }
    obsStation_ = g.station;
    obsAsset_ = g.asset;
  }
  if (s_.station && s_.station != g.station) {  // the station wrapper changed
    disarmEvict();
    if (s_.unlocked && s_.asset && g.asset == s_.asset) {
      // The wrapper rebuilt around the same asset: keep the original snapshot for undo.
      logf("takeover: station wrapper rebuilt around the same asset (%#llx -> %#llx): keeping originals",
           (unsigned long long)s_.station, (unsigned long long)g.station);
      s_.station = g.station;
      shown_.clear();  // re-verify/re-scan the text objects; originals stay in s_.texts
      scan_ = TextObjectScan();
      nextScan_ = 0;
      active_ = false;
      hasLegacy_ = false;
      save();
      if (songLine_) songLine_->restore();
    } else {  // a truly new asset: the old objects are gone
      logf("takeover: the station object changed (%#llx -> %#llx): starting over", (unsigned long long)s_.station,
           (unsigned long long)g.station);
      s_ = Saved::blank();
      shown_.clear();
      active_ = false;
      phase_ = Phase::Idle;
      hasLegacy_ = false;
      textBuf_ = 0;
      if (songLine_) songLine_->restore();
    }
    evictTryStation_ = 0;
    evictTryAsset_ = 0;
    evictRetryAt_ = 0;
    evictWhy_.clear();
    obsStation_ = g.station;
    obsAsset_ = g.asset;
  }
  if (s_.asset && g.asset != s_.asset) {
    disarmEvict();
    logf("takeover: station asset changed (%#llx -> %#llx): %s", (unsigned long long)s_.asset,
         (unsigned long long)g.asset, s_.unlocked ? "unlock dropped, new asset left alone" : "following the new asset");
    s_.asset = 0;
    if (s_.unlocked) {
      s_.unlocked = 0;
      s_.origFlags = 0;
      s_.origOrder = 0;
      s_.origEffect = 0;
    }
    phase_ = Phase::Idle;
    active_ = false;
    sortRetries_ = 0;
    sortBackoffSince_ = 0;
    evictTryStation_ = 0;
    evictTryAsset_ = 0;
    evictRetryAt_ = 0;
    evictWhy_.clear();
    save();
  }
  index_ = g.index;
  if (!s_.station) {
    s_ = Saved::blank();
    std::memcpy(s_.magic, "TKV2", 4);
    s_.version = 2;
    s_.hash = hash_;
    s_.station = g.station;
    s_.ownedMask = ownedMaskFor(hash_);
    phase_ = Phase::Idle;
    save();
  }
  st_ = g.station;

  // 1. Is someone else (VI-Patch) managing the radio's song line? Then the station is theirs.
  //    With the no-track hook disabled we still watch the real entry for a foreign hook, and
  //    clean up a leftover jump of ours from an earlier run in this game process (entry bytes
  //    only: never the stub, and never install/suppress).
  NoTrackHook::Entry e = (a_.currentTrack || a_.enableNoTrack) ? hook_.entry() : NoTrackHook::Entry::Original;
  if (!a_.enableNoTrack) {
    if (!a_.currentTrack) {
      e = NoTrackHook::Entry::Original;  // nothing to inspect, and never hooked
    } else if (e == NoTrackHook::Entry::Ours) {
      std::string why;
      if (hook_.remove(&why)) {
        logf("takeover: removed a leftover no-track hook (no-track disabled)");
        e = hook_.entry();
      } else {
        e = hook_.entry();
        if (e != NoTrackHook::Entry::Foreign)
          return wait("leftover no-track hook could not be removed: " + (why.empty() ? std::string("failed") : why)),
                 Status::Waiting;
      }
    }
  }
  if (e == NoTrackHook::Entry::Foreign) {
    if (!release(g))
      return wait("another mod took the station's song line: the unlock goes back once the radio wheel closes"),
             Status::SteppedAside;
    aside_ = true;
    return wait("another mod manages the station"), Status::SteppedAside;
  }
  if (releasing_) {  // its hook went again before we were done: the station is ours as before
    logf("takeover: the other mod's hook is gone: taking the station again");
    releasing_ = false;
    evictRemoved_ = false;
  }
  if (e == NoTrackHook::Entry::Unreadable) return wait("now-playing function unreadable"), Status::Waiting;

  // 2. the unlock and the game's own sort
  const bool ready = ownership(g, now);
  // 3. arm the reception hook as soon as the station is ours, not only when Active.
  //    Thrillbilly is never Active without it: a refused arm is surfaced in why() and backed off.
  bool evictArmed = evict_ && evict_->armedFor(g.station, g.asset);
  if (evict_ && (evictDisarmPending_ || (evict_->needsDisarm() && !evictArmed))) {
    disarmEvict();
    evictArmed = evict_->armedFor(g.station, g.asset);
    if (evictDisarmPending_ || evict_->needsDisarm()) {
      active_ = false;
      return wait("waiting to disarm previous evict hook"), Status::Waiting;
    }
  }
  bool evictRefused = false;
  if (evict_ && !evictArmed &&
      (phase_ == Phase::Ready || phase_ == Phase::PendingSort || (s_.unlocked && phase_ == Phase::PendingApply))) {
    evictRefused = !armEvict(g, now);
    evictArmed = evict_->armedFor(g.station, g.asset);
  }
  if (hash_ == kThrillbillyHash && !evictArmed &&
      (ready || evictRefused || !evictWhy_.empty())) {
    active_ = false;
    const std::string reason = !evict_ ? "addresses missing"
                                       : !evictWhy_.empty() ? evictWhy_
                                                            : (evict_->why() ? evict_->why() : "not armed");
    return wait("reception hook: " + reason), Status::Waiting;
  }
  if (!ready) {
    // The text lookup starts as soon as the station is ours, so the first wheel open has our name.
    if (!scan_.running() && now >= nextScan_ &&
        (phase_ == Phase::PendingSort || phase_ == Phase::Ready || s_.unlocked))
      nextScan_ = now + (scan_.begin(m_, a_.text, hash_) ? kRescanS : 5);
    active_ = false;
    return Status::Waiting;
  }
  // 4. no game song under our text (never with the no-track hook disabled)
  if (a_.enableNoTrack && (e != NoTrackHook::Entry::Ours || !active_)) {
    std::string why;
    if (!hook_.install({g.station}, &why)) {
      logf("takeover: no-track hook: %s", why.c_str());
      return wait("no-track hook failed"), Status::Waiting;
    }
    if (e != NoTrackHook::Entry::Ours) logf("takeover: no-track hook on for station %#llx", (unsigned long long)g.station);
  }
  // 5. our text: the lookup (in slices, above) at start, now and then, and when an object went
  if (!scan_.running() && now >= nextScan_) nextScan_ = now + (scan_.begin(m_, a_.text, hash_) ? kRescanS : 5);
  if (!s_.nText) return wait("looking up the station's name text"), Status::Waiting;
  if (want_ != shown_) writeText();
  pointAll();
  if (!s_.nText) return wait("looking up the station's name text"), Status::Waiting;
  if (!active_) logf("takeover: station %08x is ours: \"%s\"", hash_, shown_.c_str());
  active_ = true;
  why_ = nullptr;
  return Status::Active;
}

bool StationTakeover::restoreTexts(int& back) {
  back = 0;
  bool ok = true;
  for (unsigned i = 0; i < s_.nText; ++i) {
    const uint64_t obj = s_.texts[i].object;
    const uint64_t original = s_.texts[i].original;
    if (!obj) continue;
    uint64_t p = 0;
    if (!m_.read(obj + 8, &p, 8)) continue;
    if (p != buf(0) && p != buf(1)) continue;
    if (!original) {
      ok = false;
      continue;
    }
    if (m_.write(obj + 8, &original, 8))
      ++back;
    else
      ok = false;
  }
  return ok;
}

// Another mod's hook at the entry. Nothing of ours in the game (the usual case: it was there
// first): nothing to do. Else (it came mid-session, or an earlier run of ours left state): our
// text off the station now; no more writes from step(); the unlock undone when the wheel is shut.
bool StationTakeover::release(const Mgr& g) {
  bool evictOk = true;
  if (!evictRemoved_) {
    evictOk = evictRemove();
    if (evictOk) evictRemoved_ = true;
  }
  const bool songRestored = !songLine_ || songLine_->restore();
  const bool first = !releasing_;
  if (first) {
    releasing_ = true;
    active_ = false;
  }
  int back = 0;
  const bool textOk = restoreTexts(back);
  if (first) {
    if (!s_.nText && !s_.unlocked) {
      if (songRestored && evictOk)
        logf("takeover: another mod hooks the game's now-playing function: standing aside, nothing written");
      return songRestored && evictOk;  // never aside with our reception hook still installed
    }
    logf("takeover: another mod hooked the game's now-playing function while the station was ours: "
         "standing aside; name text back on %d of %u object(s), the hook is theirs now",
         back, s_.nText);
  }
  if (!songRestored) return false;
  if (!evictOk) return false;
  if (s_.unlocked) {
    if (wheelOpen(g.ptr)) return false;  // (the next step() looks again)
    if (!undoUnlock(g)) return false;    // (keeps the saved record for the next try)
    s_.unlocked = 0;
    save();
  }
  if (!textOk) return false;
  s_ = Saved::blank();
  save();
  shown_.clear();
  textBuf_ = 0;
  phase_ = Phase::Idle;
  return true;
}

void StationTakeover::undo(double wheelWaitS, const std::function<void(double)>& sleepFor) {
  if (aside_ || !loaded_) return;
  const bool evictOk = evictRemove();
  if (songLine_) {
    if (a_.enableNoTrack) hook_.suppress(st_, true);
    if (!songLine_->restore()) logf("takeover: song line restore incomplete; recovery state kept");
    songLayout_ = false;
  }
  int back = 0;
  const bool textOk = restoreTexts(back);
  std::string why;
  const char* hook = "was not on";
  // With neither an address nor the install enabled the hook code is never inspected (the code
  // probe refused the console's execute-only code: currentTrack is 0 and enableNoTrack false).
  if (a_.currentTrack || a_.enableNoTrack)
    if (hook_.entry() == NoTrackHook::Entry::Ours) hook = hook_.remove(&why) ? "removed" : "could not be removed: ";
  logf("takeover: name text back on %d of %u object(s)%s; no-track hook %s%s", back, s_.nText,
       textOk ? "" : " (incomplete)", hook, why.c_str());
  bool unlockOk = true;
  if (!evictOk) {
    unlockOk = false;
  } else if (s_.unlocked) {
    Mgr g;
    for (double t = 0; t < wheelWaitS && readMgr(g) && wheelOpen(g.ptr); t += 0.1) sleepFor(0.1);
    Mgr fin;
    if (!readMgr(fin) || fin.station != s_.station) {
      logf("takeover: station gone: unlock not undone");
      unlockOk = false;
    } else if (wheelOpen(fin.ptr)) {
      logf("takeover: the radio wheel stays open: the station stays on it (playing its own music)");
      unlockOk = false;
    } else if (undoUnlock(fin)) {
      s_.unlocked = 0;
      save();
      unlockOk = true;
    } else {
      logf("takeover: unlock undo failed: saved state kept for the next run");
      unlockOk = false;
    }
  }
  active_ = false;
  if (textOk && unlockOk) {
    s_ = Saved::blank();
    save();
    shown_.clear();
    textBuf_ = 0;
    phase_ = Phase::Idle;
  }
}

}  // namespace sr
