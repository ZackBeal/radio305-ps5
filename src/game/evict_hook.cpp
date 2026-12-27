// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "evict_hook.hpp"

#include <cstring>

#include "evict/evict_bin.h"

namespace sr {

static_assert(sizeof kEvictStub <= 0x100, "the evict stub must fit its 0x100-byte slot");
static_assert(sizeof kEvictStub <= EvictHook::kOffState - EvictHook::kOffStub, "the evict stub must fit its slot");
static_assert(kEvictVehEntry == 0x00 && kEvictPortEntry == 0x10, "entry offsets (evict.s)");
static_assert(kEvictStateOff == EvictHook::kOffState - EvictHook::kOffStub, "state offset (evict.s)");
static_assert(kEvictStateSize == sizeof(EvictShared), "state size (evict.s)");

namespace {

constexpr uint64_t kFMagic = offsetof(EvictShared, magic);
constexpr uint64_t kFTargetStation = offsetof(EvictShared, targetStation);
constexpr uint64_t kFTargetAsset = offsetof(EvictShared, targetAsset);
constexpr uint64_t kFEnabled = offsetof(EvictShared, enabled);
constexpr uint64_t kFSeq = offsetof(EvictShared, seq);

template <class T>
bool rd(GameMemory& m, uint64_t va, T& v) {
  return m.read(va, &v, sizeof v);
}

template <class T>
bool wr(GameMemory& m, uint64_t va, T v) {
  return m.write(va, &v, sizeof v);
}

// Writes, then reads back and compares.
template <class T>
bool wrChecked(GameMemory& m, uint64_t va, T v) {
  T back{};
  return wr(m, va, v) && rd(m, va, back) && back == v;
}

}  // namespace

bool EvictAddrs::valid() const {
  if (!vehVtable || !vehOrig || !portVtable || !portOrig || !assetOff || !receptionOff) return false;
  if (evictSlot < 0x20 || evictSlot % 8) return false;
  for (uint64_t c : vehChecks)
    if (!c) return false;
  for (uint64_t c : portChecks)
    if (!c) return false;
  return true;
}

EvictHook::EvictHook(GameMemory& mem, const EvictAddrs& addrs, uint64_t block)
    : m_(mem), a_(addrs), block_(block) {}

bool EvictHook::readState(EvictShared& s) { return m_.read(state(), &s, sizeof s); }

bool EvictHook::stubIsOurs() {
  uint8_t cur[sizeof kEvictStub];
  return m_.read(stub(), cur, sizeof cur) && std::memcmp(cur, kEvictStub, sizeof cur) == 0;
}

// Same magic, same immutable fields as this build, and the stub code exactly as we wrote it.
bool EvictHook::recognized(const EvictShared& s) {
  return s.magic == kMagic && s.vehOrig == a_.vehOrig && s.portOrig == a_.portOrig &&
         s.assetOff == a_.assetOff && s.receptionOff == a_.receptionOff && stubIsOurs();
}

bool EvictHook::slotsIntact() {
  if (!a_.valid()) return false;
  uint64_t veh = 0, port = 0;
  if (!rd(m_, a_.vehVtable + a_.evictSlot, veh) || !rd(m_, a_.portVtable + a_.evictSlot, port)) return false;
  return veh == stub() + kEvictVehEntry && port == stub() + kEvictPortEntry;
}

bool EvictHook::fingerprint(uint64_t vt, const uint64_t (&checks)[4]) {
  for (unsigned i = 0; i < 4; ++i) {
    uint64_t v = 0;
    if (!rd(m_, vt + 8 * i, v) || v != checks[i]) return false;
  }
  return true;
}

bool EvictHook::publish(uint32_t enabled, uint64_t station, uint64_t asset) {
  uint32_t seq = 0;
  if (!rd(m_, state() + kFSeq, seq)) return false;
  if (seq & 1) ++seq;                                    // an interrupted writer: make it even first
  if (!wr(m_, state() + kFSeq, seq + 1)) return false;   // odd: updating
  if (!wr(m_, state() + kFEnabled, enabled) || !wr(m_, state() + kFTargetStation, station) ||
      !wr(m_, state() + kFTargetAsset, asset) || !wr(m_, state() + kFSeq, seq + 2))
    return false;                                        // even: stable
  uint32_t s2 = 0, en = 0;
  uint64_t ts = 0, ta = 0;
  return rd(m_, state() + kFSeq, s2) && s2 == seq + 2 && rd(m_, state() + kFEnabled, en) && en == enabled &&
         rd(m_, state() + kFTargetStation, ts) && ts == station && rd(m_, state() + kFTargetAsset, ta) &&
         ta == asset;
}

bool EvictHook::swap(uint64_t slot, uint64_t from, uint64_t to) {
  uint64_t now = 0;
  return rd(m_, slot, now) && now == from && wrChecked(m_, slot, to);
}

bool EvictHook::putBack(uint64_t slot, uint64_t ours, uint64_t orig) {
  uint64_t now = 0;
  if (!rd(m_, slot, now)) return false;
  if (now != ours) return true;  // already orig, or another owner's on top: not ours to touch
  return wrChecked(m_, slot, orig);
}

bool EvictHook::arm(uint64_t station, uint64_t asset) {
  armed_ = false;
  armedStation_ = 0;
  armedAsset_ = 0;
  EvictShared cur{};
  if (!readState(cur)) return refuse("block state unreadable");
  const bool prior = cur.magic == kMagic;
  const bool rec = prior && recognized(cur);
  needsDisarm_ = prior;

  const auto disarmPrior = [&]() -> bool {
    if (!prior) return true;
    if (!publish(0, 0, 0)) {
      needsDisarm_ = true;
      armed_ = armed_ || (cur.enabled != 0);
      return false;
    }
    needsDisarm_ = false;
    return true;
  };
  const auto refuseDisarmed = [&](const char* why) -> bool {
    disarmPrior();
    return refuse(why);
  };

  if (!station || !asset) return refuseDisarmed("station and asset must be nonzero");
  if (!a_.valid()) return refuseDisarmed("evict addresses incomplete");
  if (!fingerprint(a_.vehVtable, a_.vehChecks) || !fingerprint(a_.portVtable, a_.portChecks))
    return refuseDisarmed("vtable fingerprint mismatch: not the build we know, nothing written");

  const uint64_t vehSlot = a_.vehVtable + a_.evictSlot, portSlot = a_.portVtable + a_.evictSlot;
  const uint64_t vehStub = stub() + kEvictVehEntry, portStub = stub() + kEvictPortEntry;
  uint64_t vehNow = 0, portNow = 0;
  if (!rd(m_, vehSlot, vehNow) || !rd(m_, portSlot, portNow)) return refuseDisarmed("predicate slot unreadable");
  const bool vehOurs = vehNow == vehStub, portOurs = portNow == portStub;
  if (!(vehOurs || vehNow == a_.vehOrig) || !(portOurs || portNow == a_.portOrig))
    return refuseDisarmed("a predicate slot holds someone else's hook: nothing written");
  if (prior && !rec) {
    // The state does not match this build: disarm it, and give back only the slots that still
    // hold our stub. An unrecognized stub and foreign slots are left untouched.
    disarmPrior();
    putBack(vehSlot, vehStub, a_.vehOrig);
    putBack(portSlot, portStub, a_.portOrig);
    return refuse("prior state does not match this build: left disarmed");
  }
  if ((vehOurs || portOurs) && !rec) {
    // Our stub without a state would jump to a zero original: give back the slots that are ours.
    putBack(vehSlot, vehStub, a_.vehOrig);
    putBack(portSlot, portStub, a_.portOrig);
    return refuse("our stub sits in a slot without a valid state: slots restored");
  }

  if (!rec) {
    // Fresh: the state with magic 0 first, then the stub, then the magic. A half-done install
    // is never recognized.
    EvictShared fresh{};
    fresh.vehOrig = a_.vehOrig;
    fresh.portOrig = a_.portOrig;
    fresh.assetOff = a_.assetOff;
    fresh.receptionOff = a_.receptionOff;
    if (!m_.write(state(), &fresh, sizeof fresh)) return refuse("state write failed");
    EvictShared back{};
    if (!readState(back) || std::memcmp(&back, &fresh, sizeof fresh) != 0) return refuse("state readback failed");
    if (!m_.write(stub(), kEvictStub, sizeof kEvictStub) || !stubIsOurs()) return refuse("stub write failed");
    if (!wrChecked(m_, state() + kFMagic, kMagic)) return refuse("state magic write failed");
  }

  if (rec && vehOurs && portOurs) {
    // Hot restart with both slots already ours: enable directly, no intermediate disarm write.
    if (!publish(1, station, asset)) {
      disarm();  // best effort; inherited slots stay in place, disabled
      armedStation_ = 0;
      armedAsset_ = 0;
      return refuse("enabling failed: disarmed");
    }
    armed_ = true;
    needsDisarm_ = false;
    armedStation_ = station;
    armedAsset_ = asset;
    why_ = "armed";
    return true;
  }

  if (rec && !disarmPrior()) return refuse("disarming the prior state failed");
  if (!publish(0, station, asset)) return refuse("publishing the targets failed");

  bool newlyVeh = false, newlyPort = false;
  if (!vehOurs) {
    if (!swap(vehSlot, a_.vehOrig, vehStub)) {
      putBack(vehSlot, vehStub, a_.vehOrig);  // only if a partial write left our stub
      return refuse("veh slot write failed");
    }
    newlyVeh = true;
  }
  if (!portOurs) {
    if (!swap(portSlot, a_.portOrig, portStub)) {
      // The port write may have landed even if its verify-read failed: try both new slots.
      if (newlyVeh) putBack(vehSlot, vehStub, a_.vehOrig);
      putBack(portSlot, portStub, a_.portOrig);
      return refuse(newlyVeh ? "port slot write failed: veh slot rolled back" : "port slot write failed");
    }
    newlyPort = true;
  }
  if (!publish(1, station, asset)) {
    disarm();  // state magic is present (fresh or recognized): best-effort disable
    armedStation_ = 0;
    armedAsset_ = 0;
    if (newlyVeh) putBack(vehSlot, vehStub, a_.vehOrig);
    if (newlyPort) putBack(portSlot, portStub, a_.portOrig);
    return refuse("enabling failed: disarmed and rolled back");
  }
  armed_ = true;
  needsDisarm_ = false;
  armedStation_ = station;
  armedAsset_ = asset;
  why_ = "armed";
  return true;
}

bool EvictHook::disarm() {
  EvictShared cur{};
  if (!readState(cur)) {
    needsDisarm_ = true;
    return refuse("block state unreadable");
  }
  if (cur.magic != kMagic) {
    armed_ = false;
    needsDisarm_ = false;
    armedStation_ = armedAsset_ = 0;
    why_ = "no state: nothing to disarm";
    return true;
  }
  needsDisarm_ = true;
  if (!publish(0, 0, 0)) {
    armed_ = armed_ || (cur.enabled != 0);
    return refuse("disarm publish failed");
  }
  armed_ = false;
  needsDisarm_ = false;
  armedStation_ = armedAsset_ = 0;
  why_ = "disarmed";
  return true;
}

bool EvictHook::remove() {
  const bool disarmed = disarm();
  // Confirmed armed readiness is invalidated before the slots are restored: if disarm() failed, a
  // retry must see needsDisarm() true and armedFor() false, never claim the restored slots are ours.
  armed_ = false;
  armedStation_ = 0;
  armedAsset_ = 0;
  if (!a_.valid()) return refuse("evict addresses incomplete");
  const bool v = putBack(a_.vehVtable + a_.evictSlot, stub() + kEvictVehEntry, a_.vehOrig);
  const bool p = putBack(a_.portVtable + a_.evictSlot, stub() + kEvictPortEntry, a_.portOrig);
  if (!v || !p) return refuse("a slot could not be restored");
  if (!disarmed) return refuse("disarm failed: slots restored");
  why_ = "removed";
  return true;
}

}  // namespace sr
