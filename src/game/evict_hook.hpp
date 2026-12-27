// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Evict hook: for one target station and asset, the game's station "reception" float is set to
// 1.0f just before the game's own predicate runs. The predicate is reached through two vtable
// slots (veh and port); both are pointed at our stub (src/game/evict/evict.s) while armed. The
// stub lives in our block at +0x38600 in a 0x100-byte (256-byte) reserved slot (about 97 bytes
// of code, the rest padding); its shared state (EvictShared) starts at +0x38700.
//
//  - Both vtables are fingerprinted (4 quads each) before any stub or slot write.
//  - Both slots are preflighted: each must hold the expected original or our stub. Anything else
//    is another owner's hook: the stub and slots are not written; a prior state is disarmed first.
//  - A recognized prior state (magic, immutable fields and stub bytes all match) reuses its stub
//    code and immutable fields (never rewritten). When both slots already hold our stubs it
//    enables directly without disarming first; a partial or mismatched state is disarmed before
//    any repair or refusal. An unrecognized prior state is disarmed and refused.
//  - Every write is read back. Rollback tracks newly installed slots separately from inherited
//    ones: a failed port swap attempts to restore both newly installed slots (only each slot that
//    still holds our stub); a failed final enable disarms and restores newly installed slots,
//    leaving inherited slots disarmed.
//  - disarm() clears armed()/needsDisarm() only after publish(0, 0, 0) succeeds (or no recognized
//    magic is present); on failure both stay set so callers can retry cleanly.
//  - Enabling and targets go through a seqlock (seq odd while the fields change); the stub passes
//    through while it is odd.
//  - remove() restores a slot only while it still holds our stub; another hook stacked on top is
//    left alone.
#include <cstddef>
#include <cstdint>

#include "game_memory.hpp"
#include "station_icon.hpp"

namespace sr {

// Addresses and offsets for the game's build (01.002.001). VAs are absolute.
struct EvictAddrs {
  uint64_t vehVtable = 0, vehOrig = 0, portVtable = 0, portOrig = 0;
  uint32_t evictSlot = 0;     // offset of the predicate slot in both vtables (>= 0x20, 8-aligned)
  uint32_t assetOff = 0, receptionOff = 0;  // offsets in a station: its asset id (8 bytes), its reception float
  uint64_t vehChecks[4] = {}, portChecks[4] = {};  // vtable + 0x00..0x18, must match before any write
  bool valid() const;
};

// The state record at block + kOffState, read and written by the host and by evict.s. Only the
// seqlock fields change while armed; the rest is fixed once installed.
struct EvictShared {
  uint64_t magic = 0;           // "EVCT1\0\0\0"
  uint64_t vehOrig = 0;         // immutable once installed
  uint64_t portOrig = 0;        // immutable once installed
  uint64_t targetStation = 0;   // seqlock-protected
  uint64_t targetAsset = 0;     // seqlock-protected
  uint32_t assetOff = 0;        // immutable once installed
  uint32_t receptionOff = 0;    // immutable once installed
  uint32_t enabled = 0;         // seqlock-protected: 0 or 1
  uint32_t seq = 0;             // seqlock: even = stable, odd = updating
};

static_assert(offsetof(EvictShared, magic) == 0x00 && offsetof(EvictShared, vehOrig) == 0x08 &&
                  offsetof(EvictShared, portOrig) == 0x10 && offsetof(EvictShared, targetStation) == 0x18 &&
                  offsetof(EvictShared, targetAsset) == 0x20 && offsetof(EvictShared, assetOff) == 0x28 &&
                  offsetof(EvictShared, receptionOff) == 0x2C && offsetof(EvictShared, enabled) == 0x30 &&
                  offsetof(EvictShared, seq) == 0x34 && sizeof(EvictShared) == 0x38,
              "EvictShared layout must match evict.s");

class EvictHook {
 public:
  static constexpr uint64_t kOffStub = 0x38600;
  static constexpr uint64_t kOffState = 0x38700;
  static constexpr uint64_t kOffEnd = 0x38800;
  static constexpr uint64_t kMagic = 0x0000003154435645ULL;  // "EVCT1\0\0\0"

  EvictHook(GameMemory& mem, const EvictAddrs& addrs, uint64_t block);
  // Targets one station (its address) and asset id, and enables the hook. false = refused or
  // rolled back; why() says which check failed.
  bool arm(uint64_t station, uint64_t asset);
  // Clears enabled and targets (only if a state record is present). The slots stay as they are.
  // On failure armed()/needsDisarm() stay set so the call can be retried.
  bool disarm();
  // Disarms, then restores each slot that still holds our stub.
  bool remove();
  bool armed() const { return armed_; }
  // True only when this hook is armed for exactly this target, no disarm is outstanding, and both
  // predicate slots still hold our stub entries. The slots are re-read live (two 8-byte reads): if
  // another mod or a game reload overwrote either slot, the armed state is dropped, needsDisarm()
  // goes true and false is returned so the caller disarms and re-arms.
  bool armedFor(uint64_t station, uint64_t asset) {
    if (!armed_ || needsDisarm_ || !station || !asset || armedStation_ != station || armedAsset_ != asset)
      return false;
    if (slotsIntact()) return true;
    armed_ = false;
    armedStation_ = 0;
    armedAsset_ = 0;
    needsDisarm_ = true;
    why_ = "predicate slot no longer holds our stub";
    return false;
  }
  // True while a state record may still be live (armed, or a disarm failed).
  bool needsDisarm() const { return armed_ || needsDisarm_; }
  const char* why() const { return why_; }

 private:
  bool readState(EvictShared& s);
  bool recognized(const EvictShared& s);
  bool stubIsOurs();
  // Both predicate slots still hold our stub entries (read live, no write).
  bool slotsIntact();
  bool fingerprint(uint64_t vt, const uint64_t (&checks)[4]);
  // Seqlock writer: seq odd, enabled/targets, seq even; read back. enabled 1 = live.
  bool publish(uint32_t enabled, uint64_t station, uint64_t asset);
  // Writes to only if the slot holds from now; read back.
  bool swap(uint64_t slot, uint64_t from, uint64_t to);
  // Puts orig back only while the slot still holds ours. Another owner's value is left alone.
  bool putBack(uint64_t slot, uint64_t ours, uint64_t orig);
  bool refuse(const char* why) {
    why_ = why;
    return false;
  }
  uint64_t stub() const { return block_ + kOffStub; }
  uint64_t state() const { return block_ + kOffState; }

  GameMemory& m_;
  EvictAddrs a_;
  uint64_t block_;
  uint64_t armedStation_ = 0, armedAsset_ = 0;
  bool armed_ = false;
  bool needsDisarm_ = false;  // a disarm is still owed (armed state stays live until a confirmed off)
  const char* why_ = "not armed";
};

static_assert(StationIcon::kOffState + StationIcon::kStateBytes <= EvictHook::kOffStub,
              "StationIcon's state must end before the evict stub");
static_assert(EvictHook::kOffStub + 0x100 == EvictHook::kOffState,
              "the state record sits right after the 0x100-byte reserved stub slot (evict.s lea)");
static_assert(EvictHook::kOffEnd <= 0x3F000, "the evict hook must end before the block's tag");
static_assert(sizeof(EvictShared) <= 0x100, "EvictShared must fit 0x100 bytes");
static_assert(sizeof(EvictShared) <= EvictHook::kOffEnd - EvictHook::kOffState, "EvictShared fits its slot");

}  // namespace sr
