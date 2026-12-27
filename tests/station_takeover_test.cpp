// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// StationTakeover against a fake game: radio manager + station list + assets, the game's own
// sort of the list (simulateSort: it runs between frames, as the engine does), a text store in
// the game's Swiss-table layout, the now-playing function's entry. Engine-owned unlock and undo,
// phases and retries, the 1 s invariant repair, the record (v2 and an earlier build's v1), a
// replaced asset, failed restores, saturated orders, a locked station, and the text format.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "game/game_memory.hpp"
#include "game/no_track.hpp"
#include "game/station_takeover.hpp"
#include "game/wheel_text.hpp"

using namespace sr;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

class Sparse final : public GameMemory {
 public:
  bool attach() override { return true; }
  bool attached() const override { return true; }
  bool read(uint64_t va, void* d, size_t n) override {
    if (failReadVa != ~uint64_t(0) && va <= failReadVa && failReadVa - va < n) {  // one-shot read failure
      failReadVa = ~uint64_t(0);
      return false;
    }
    auto* p = static_cast<uint8_t*>(d);
    for (size_t i = 0; i < n; ++i) {
      auto it = mem.find(va + i);
      p[i] = it == mem.end() ? 0 : it->second;
    }
    return true;
  }
  bool write(uint64_t va, const void* s, size_t n) override {
    if (failVa != ~uint64_t(0) && va <= failVa && failVa - va < n) {  // injected failure(s)
      if (failLeft != 0) {
        --failLeft;
        if (failLeft == 0) {
          failVa = ~uint64_t(0);
          failLeft = 1;
        }
      }
      return false;
    }
    writeLog.emplace_back(va, n);
    for (size_t i = 0; i < n; ++i) mem[va + i] = static_cast<const uint8_t*>(s)[i];
    ++writes;
    return true;
  }
  // Fails writes covering va: times > 0 for that many failures, 0 for every write until cleared.
  void failWrites(uint64_t va, int times) {
    failVa = va;
    failLeft = times;
  }
  template <class T> T get(uint64_t va) { T v{}; read(va, &v, sizeof v); return v; }
  template <class T> void put(uint64_t va, T v) { write(va, &v, sizeof v); }
  std::string str(uint64_t va) {
    std::string s;
    for (char c; (c = char(get<uint8_t>(va))); ++va) s += c;
    return s;
  }
  std::map<uint64_t, uint8_t> mem;
  uint64_t failVa = ~uint64_t(0), failReadVa = ~uint64_t(0);
  int failLeft = 1;  // 0 = fail every matching write until failVa is cleared
  std::vector<std::pair<uint64_t, size_t>> writeLog;
  int writes = 0;
};

using S = StationTakeover::Status;
using Saved = StationTakeover::Saved;

constexpr uint32_t HASH = StationTakeover::kThrillbillyHash, COUNT = 30, WHEEL = 22, HIDDEN = 25;
constexpr uint64_t MGRG = 0x1000, MGR = 0x10000, OCOUNT = 0x840, OLIST = 0x40, OWHEEL = 0x964, OCB = 0xD78,
                   OASSET = 0x368, ODIRTY = 0x978, OREC = 0x64C;
constexpr uint64_t FN = 0x2000, VTBL = 0x3000, BLOCK = 0x100000;
constexpr uint64_t TCOUNT = 0x4000, TBITMAP = 0x4008, TPOOL = 0x4010, TSTRIDE = 0x4018;
constexpr uint64_t ST0 = 0x200000, AS0 = 0x300000, AS1 = 0x350000, AS2 = 0x360000, NEWST = 0x220000,
                   TEXTOBJ = 0x500000, ORIGSTR = 0x510000, NEWSTR = 0x520000;
constexpr char ORIG[] = "Thrillbilly Mud Club Radio";
constexpr uint64_t VEHVT = 0x30000, PORTVT = 0x31000, VEHORIG = 0x32000, PORTORIG = 0x32100, EVSLOT = 0x20;

uint64_t station(uint32_t i) { return ST0 + uint64_t(i) * 0x1000; }
uint64_t asset(uint32_t i) { return AS0 + uint64_t(i) * 0x100; }
const uint64_t hiddenFlags = asset(HIDDEN) + 1, hiddenOrder = asset(HIDDEN) + 0xC, hiddenEffect = asset(HIDDEN) + 0x2C;

// Wheel stations 0..21 visible (0x02, order 10*i); the rest locked (0x06); Thrillbilly hidden
// (0x12, order 13500, effect 0x0020283C, reception 0).
void build(Sparse& g) {
  g.mem.clear();
  g.writeLog.clear();
  g.put<uint64_t>(MGRG, MGR);
  g.put<uint32_t>(MGR + OCOUNT, COUNT);
  g.put<uint32_t>(MGR + OWHEEL, WHEEL);
  g.put<uint8_t>(MGR + ODIRTY, 0);
  for (uint64_t k = 1; k <= 3; ++k) g.put<uint8_t>(MGR + ODIRTY + k, 0xA5);  // neighbours: never written
  for (uint32_t i = 0; i < COUNT; ++i) {
    const bool hidden = i == HIDDEN, onWheel = i < WHEEL;
    g.put<uint64_t>(MGR + OLIST + 8u * i, station(i));
    g.put<uint64_t>(station(i) + OASSET, asset(i));
    g.put<float>(station(i) + OREC, 0.0f);
    g.put<uint32_t>(asset(i) + 8, hidden ? HASH : 0x1000u + i);
    g.put<uint32_t>(asset(i) + 0xC, hidden ? 13500u : 10u * i);
    g.put<uint8_t>(asset(i) + 1, uint8_t(hidden ? 0x12 : onWheel ? 0x02 : 0x06));
    g.put<uint32_t>(asset(i) + 0x2C, hidden ? 0x0020283Cu : 7u);
  }
  g.write(FN, NoTrackHook::kOriginal, 8);
  // text stores: 2 slots, only #1 live; its table has 4 groups; HASH sits in its home group
  g.put<uint32_t>(TCOUNT, 2);
  g.put<uint64_t>(TBITMAP, 0x6000);
  g.put<uint8_t>(0x6000, 0x2);
  g.put<uint64_t>(TPOOL, 0x7000);
  g.put<uint32_t>(TSTRIDE, 0x20);
  g.put<uint64_t>(0x7000 + 0x20, 0x8000);   // store
  g.put<uint64_t>(0x8000, 0x9000);          // table
  g.put<uint32_t>(0x9000, 4);               // group count
  g.put<uint64_t>(0x9008, 0xA000);          // groups
  for (int gi = 0; gi < 4; ++gi)
    for (int i = 0; i < 16; ++i) g.put<uint8_t>(0xA000 + gi * 0x110 + i, 0x80);  // empty
  const uint64_t grp = 0xA000 + ((HASH >> 7) & 3) * 0x110;
  g.put<uint8_t>(grp + 3, HASH & 0x7F);
  g.put<uint32_t>(grp + 0x10 + 3 * 16, HASH);
  g.put<uint64_t>(grp + 0x10 + 3 * 16 + 8, TEXTOBJ);
  g.put<uint64_t>(TEXTOBJ, VTBL);
  g.put<uint64_t>(TEXTOBJ + 8, ORIGSTR);
  g.write(ORIGSTR, "Thrillbilly Mud Club Radio", 27);
  // fake emitter vtables for the reception (evict) hook, with the original predicate slots
  for (unsigned i = 0; i < 4; ++i) {
    g.put<uint64_t>(VEHVT + 8 * i, 0xAB00 + i);
    g.put<uint64_t>(PORTVT + 8 * i, 0xCD00 + i);
  }
  g.put<uint64_t>(VEHVT + EVSLOT, VEHORIG);
  g.put<uint64_t>(PORTVT + EVSLOT, PORTORIG);
}

TakeoverAddrs addrs() {
  TakeoverAddrs a;
  a.mgrGlobal = MGRG, a.count = uint32_t(OCOUNT), a.list = uint32_t(OLIST), a.wheel = uint32_t(OWHEEL);
  a.callbacks = uint32_t(OCB), a.asset = uint32_t(OASSET);
  a.listDirty = uint32_t(ODIRTY), a.reception = uint32_t(OREC);
  a.currentTrack = FN, a.textVtable = VTBL;
  a.text = {TCOUNT, TBITMAP, TPOOL, TSTRIDE};
  a.evict = EvictAddrs{VEHVT, VEHORIG, PORTVT, PORTORIG, uint32_t(EVSLOT), uint32_t(OASSET), uint32_t(OREC),
                       {0xAB00, 0xAB01, 0xAB02, 0xAB03}, {0xCD00, 0xCD01, 0xCD02, 0xCD03}};
  return a;
}

void setWheelOpen(Sparse& g, bool open) { g.put<uint32_t>(MGR + OCB + 0x14, open ? 1 : 0); }
uint64_t listAt(Sparse& g, uint32_t i) { return g.get<uint64_t>(MGR + OLIST + 8u * i); }
std::string nameShown(Sparse& g) { return g.str(g.get<uint64_t>(TEXTOBJ + 8)); }
uint8_t flagsOf(Sparse& g, uint32_t i) { return g.get<uint8_t>(asset(i) + 1); }
uint32_t orderOf(Sparse& g, uint32_t i) { return g.get<uint32_t>(asset(i) + 0xC); }
uint32_t effectOf(Sparse& g, uint32_t i) { return g.get<uint32_t>(asset(i) + 0x2C); }
uint32_t wheelOf(Sparse& g) { return g.get<uint32_t>(MGR + OWHEEL); }
uint8_t dirtyOf(Sparse& g) { return g.get<uint8_t>(MGR + ODIRTY); }
Saved recordOf(Sparse& g) { return g.get<Saved>(BLOCK + StationTakeover::kOffState); }
bool recLive(const Saved& r) { return !std::memcmp(r.magic, "TKV2", 4); }
NoTrackHook::Entry hookEntry(Sparse& g) { return NoTrackHook(g, FN, BLOCK + StationTakeover::kOffStub).entry(); }
EvictShared evictSharedOf(Sparse& g) {
  EvictShared s{};
  g.read(BLOCK + EvictHook::kOffState, &s, sizeof s);
  return s;
}
uint64_t evictSlotAt(Sparse& g, uint64_t vtable) { return g.get<uint64_t>(vtable + EVSLOT); }
bool evictSlotsStub(Sparse& g) {
  const uint64_t stub = BLOCK + EvictHook::kOffStub;
  return evictSlotAt(g, VEHVT) == stub && evictSlotAt(g, PORTVT) == stub + 0x10;
}
bool evictSlotsOriginal(Sparse& g) {
  return evictSlotAt(g, VEHVT) == VEHORIG && evictSlotAt(g, PORTVT) == PORTORIG;
}
bool evictArmedOn(Sparse& g, uint64_t st, uint64_t as) {
  const EvictShared s = evictSharedOf(g);
  return s.magic == EvictHook::kMagic && s.enabled == 1 && s.targetStation == st && s.targetAsset == as;
}

void noSleep(double) {}

bool visibleFlags(uint8_t f) { return (f & 0x0C) != 0x04 && (f & 0x30) != 0x10; }

// The game's own sort (0x669fbfb / 0x44cdf20), run between frames: when the list-dirty flag is
// set or the visible count differs from wheelCount, it puts the visible stations first (by
// order), sets wheelCount to their number and consumes the flag.
void simulateSort(Sparse& g) {
  struct Entry { uint64_t st; bool vis; uint32_t order; };
  std::vector<Entry> list;
  for (uint32_t i = 0; i < COUNT; ++i) {
    const uint64_t st = listAt(g, i);
    const uint64_t as = g.get<uint64_t>(st + OASSET);
    list.push_back({st, visibleFlags(g.get<uint8_t>(as + 1)), g.get<uint32_t>(as + 0xC)});
  }
  uint32_t vis = 0;
  for (const Entry& e : list) vis += e.vis ? 1u : 0u;
  if (!dirtyOf(g) && vis == wheelOf(g)) return;
  std::stable_sort(list.begin(), list.end(), [](const Entry& a, const Entry& b) {
    return a.vis != b.vis ? a.vis : a.order < b.order;
  });
  for (uint32_t i = 0; i < COUNT; ++i) g.put<uint64_t>(MGR + OLIST + 8u * i, list[i].st);
  g.put<uint32_t>(MGR + OWHEEL, vis);
  g.put<uint8_t>(MGR + ODIRTY, 0);
}

// One frame: the game's sort, then our step (the once-a-second check is gated inside step()).
S tick(StationTakeover& tk, Sparse& g, double& t, double dt) {
  simulateSort(g);
  return tk.step(t += dt);
}

// Frames until the station is Active (sorted onto the wheel, text found), in 1.1 s steps.
S settle(StationTakeover& tk, Sparse& g, double& t) {
  S s = S::Waiting;
  for (int i = 0; i < 12 && s != S::Active; ++i) s = tick(tk, g, t, 1.1);
  return s;
}

// The earlier build's record (magic "TKOV"): the exact previous layout.
struct LegacyV1 {
  char magic[4];
  uint32_t hash;
  uint64_t station;
  uint32_t unlocked, origIndex, wheelAfter, origOrder, origEffect;
  uint8_t origFlags, active, pad[2];
  uint32_t nText, pad2;
  uint64_t textObj[8], textOrig[8];
};
static_assert(sizeof(LegacyV1) == 176, "legacy layout");

// The earlier build's unlocked list: the station at index WHEEL, the others shifted, wheel 23.
void arrangeUnlocked(Sparse& g) {
  std::vector<uint32_t> order;
  for (uint32_t i = 0; i < WHEEL; ++i) order.push_back(i);
  order.push_back(HIDDEN);
  for (uint32_t i = WHEEL; i < COUNT; ++i)
    if (i != HIDDEN) order.push_back(i);
  for (uint32_t i = 0; i < COUNT; ++i) g.put<uint64_t>(MGR + OLIST + 8u * i, station(order[i]));
  g.put<uint32_t>(MGR + OWHEEL, WHEEL + 1);
}

int main() {
  Sparse g;
  double t = 100;

  // 0. the wheel is open: nothing is moved, nothing is written to the list or the asset
  build(g);
  setWheelOpen(g, true);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(tick(tk, g, t, 2) == S::Waiting);
    CHECK(wheelOf(g) == WHEEL && listAt(g, HIDDEN) == station(HIDDEN));
    CHECK(flagsOf(g, HIDDEN) == 0x12 && orderOf(g, HIDDEN) == 13500 && dirtyOf(g) == 0);
  }

  // 1. engine-owned sort unlock: 0x12 -> 0x2A, order 24000 (= maxOrder 210 + 1000 -> floor),
  //    effect -1, reception 1.0, list-dirty set; no list or wheel-count write of ours; converges
  //    once the game has sorted
  build(g);
  setWheelOpen(g, false);
  {
    std::vector<uint64_t> before(COUNT);
    for (uint32_t i = 0; i < COUNT; ++i) before[i] = listAt(g, i);
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(tk.step(t += 2) == S::Waiting);
    for (uint32_t i = 0; i < COUNT; ++i) CHECK(listAt(g, i) == before[i]);
    CHECK(wheelOf(g) == WHEEL);
    CHECK(flagsOf(g, HIDDEN) == 0x2A && orderOf(g, HIDDEN) == 24000 && effectOf(g, HIDDEN) == 0xFFFFFFFFu);
    float reception = -1;
    g.read(station(HIDDEN) + OREC, &reception, 4);
    CHECK(reception == 1.0f);
    CHECK(dirtyOf(g) == 1);
    CHECK(settle(tk, g, t) == S::Active);
    CHECK(wheelOf(g) == WHEEL + 1 && listAt(g, WHEEL) == station(HIDDEN));
    CHECK(dirtyOf(g) == 0 && hookEntry(g) == NoTrackHook::Entry::Ours && nameShown(g) == "Spotify");
    CHECK(g.get<uint8_t>(MGR + ODIRTY + 1) == 0xA5 && g.get<uint8_t>(MGR + ODIRTY + 2) == 0xA5 &&
          g.get<uint8_t>(MGR + ODIRTY + 3) == 0xA5);
    const Saved r = recordOf(g);
    CHECK(recLive(r) && r.unlocked == 1 && r.origFlags == 0x12 && r.origOrder == 13500 &&
          r.origEffect == 0x0020283Cu && r.ownedMask == 0x3C);
  }

  // 2. engine-owned sort undo: only the owned bits go back (0x2B -> 0x13: the bit 0x01 the game
  //    set while we were active stays), original order and effect, list-dirty set. Another
  //    station comes onto the wheel mid-session (wheelCount 23 -> 24) and the undo leaves it be.
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    g.put<uint8_t>(hiddenFlags, 0x2B);
    g.put<uint8_t>(asset(26) + 1, 0x02);
    CHECK(tick(tk, g, t, 1.1) == S::Active);
    CHECK(wheelOf(g) == WHEEL + 2 && flagsOf(g, HIDDEN) == 0x2B);
    tk.undo(1, noSleep);
    CHECK(flagsOf(g, HIDDEN) == 0x13 && orderOf(g, HIDDEN) == 13500 && effectOf(g, HIDDEN) == 0x0020283Cu);
    CHECK(dirtyOf(g) == 1 && wheelOf(g) == WHEEL + 2);  // the game re-sorts; nothing written to the count
    CHECK(nameShown(g) == ORIG && hookEntry(g) == NoTrackHook::Entry::Original && !recLive(recordOf(g)));
    simulateSort(g);
    CHECK(wheelOf(g) == WHEEL + 1 && listAt(g, WHEEL) == station(26) && dirtyOf(g) == 0);
  }

  // 3. re-hide (zone exit) and re-unlock: the first originals are kept, never 0x2A / 24000
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    g.put<uint8_t>(hiddenFlags, 0x12);
    CHECK(tick(tk, g, t, 1.1) == S::Waiting);  // sorted off the wheel, re-applied, sort requested
    const Saved r = recordOf(g);
    CHECK(r.unlocked == 1 && r.origFlags == 0x12 && r.origOrder == 13500 && r.origEffect == 0x0020283Cu);
    CHECK(flagsOf(g, HIDDEN) == 0x2A && orderOf(g, HIDDEN) == 24000);
    CHECK(settle(tk, g, t) == S::Active && wheelOf(g) == WHEEL + 1 && listAt(g, WHEEL) == station(HIDDEN));
    CHECK(recordOf(g).origFlags == 0x12 && recordOf(g).origOrder == 13500);
  }

  // 4. interrupted unlock (the flags write fails after the order and effect were written), then a
  //    restart: everything reconciled, the originals never recaptured
  build(g);
  setWheelOpen(g, false);
  g.failVa = hiddenFlags;
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(tk.step(t += 2) == S::Waiting);
    const Saved r = recordOf(g);
    CHECK(recLive(r) && r.unlocked == 1 && r.origOrder == 13500 && r.origFlags == 0x12);
    CHECK(orderOf(g, HIDDEN) == 24000 && flagsOf(g, HIDDEN) == 0x12 && dirtyOf(g) == 0);
  }
  {
    StationTakeover tk2(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk2, g, t) == S::Active);
    const Saved r = recordOf(g);
    CHECK(r.unlocked == 1 && r.origOrder == 13500 && r.origFlags == 0x12 && r.origEffect == 0x0020283Cu);
    CHECK(flagsOf(g, HIDDEN) == 0x2A && orderOf(g, HIDDEN) == 24000 && wheelOf(g) == WHEEL + 1);
    tk2.undo(1, noSleep);
    simulateSort(g);
    CHECK(flagsOf(g, HIDDEN) == 0x12 && orderOf(g, HIDDEN) == 13500 && wheelOf(g) == WHEEL);
  }

  // 5. PendingSort clears active_: the fast path never reports Active while the game is sorting;
  //    a sort that does not come in 2 s is asked for again (3 times at most, never recaptured)
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    g.put<uint8_t>(hiddenFlags, 0x12);  // the game hides it and sorts it off the wheel
    simulateSort(g);
    CHECK(tk.step(t += 1.1) != S::Active);   // re-applied: sort requested
    CHECK(tk.step(t += 0.01) != S::Active);  // fast path: not Active while converging
    simulateSort(g);
    CHECK(tk.step(t += 1.1) == S::Active);
  }
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(tk.step(t += 2) == S::Waiting);  // unlock sent; the game does not sort
    for (int k = 0; k < 3; ++k) {
      g.put<uint8_t>(MGR + ODIRTY, 0);
      tk.step(t += 2.5);
      CHECK(dirtyOf(g) == 1);  // timed out: asked again
    }
    g.put<uint8_t>(MGR + ODIRTY, 0);
    CHECK(tk.step(t += 2.5) == S::Waiting);
    CHECK(dirtyOf(g) == 0);  // retries used up
    const Saved r = recordOf(g);
    CHECK(r.origFlags == 0x12 && r.origOrder == 13500);
    g.put<uint8_t>(MGR + ODIRTY, 1);  // the game gets to it in the end
    CHECK(settle(tk, g, t) == S::Active);
  }

  // 6. the 1 s invariant repair: overwritten owned bits (0x02 -> 0x2A), at most 5 repairs per 60 s
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    for (int k = 0; k < 6; ++k) {
      g.put<uint8_t>(hiddenFlags, 0x02);
      tick(tk, g, t, 1.5);
      CHECK(flagsOf(g, HIDDEN) == (k < 5 ? 0x2A : 0x02));  // five repairs, then the backoff
    }
    tick(tk, g, t, 61);  // the window is free again
    CHECK(flagsOf(g, HIDDEN) == 0x2A);
    g.put<uint8_t>(hiddenFlags, 0x02);
    tick(tk, g, t, 1.5);
    CHECK(flagsOf(g, HIDDEN) == 0x2A);
    // with the wheel open the repair is deferred (the wheel stays read-only),
    // then runs and asks for the re-sort once closed
    setWheelOpen(g, true);
    g.put<uint8_t>(MGR + ODIRTY, 0);
    g.put<uint8_t>(hiddenFlags, 0x02);
    tick(tk, g, t, 1.5);
    CHECK(flagsOf(g, HIDDEN) == 0x02 && dirtyOf(g) == 0);
    setWheelOpen(g, false);
    tick(tk, g, t, 1.5);
    CHECK(flagsOf(g, HIDDEN) == 0x2A && dirtyOf(g) == 1);
  }

  // 7. an earlier build's TKOV record: migrated once (0x02 -> 0x2A upgrade, the original 0x12 and
  //    13500 kept, name text carried over); an invalid nText is rejected and adopts nothing
  build(g);
  setWheelOpen(g, false);
  arrangeUnlocked(g);
  g.put<uint8_t>(hiddenFlags, 0x02);
  g.put<uint32_t>(hiddenOrder, 24000);
  g.put<uint32_t>(hiddenEffect, 0xFFFFFFFFu);
  {
    LegacyV1 v{};
    std::memcpy(v.magic, "TKOV", 4);
    v.hash = HASH, v.station = station(HIDDEN), v.unlocked = 1, v.origIndex = HIDDEN, v.wheelAfter = WHEEL + 1;
    v.origOrder = 13500, v.origEffect = 0x0020283Cu, v.origFlags = 0x12, v.nText = 1;
    v.textObj[0] = TEXTOBJ, v.textOrig[0] = ORIGSTR;
    g.write(BLOCK + StationTakeover::kOffState, &v, sizeof v);
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    const Saved r = recordOf(g);
    CHECK(recLive(r) && r.version == 2 && r.unlocked == 1 && r.origFlags == 0x12 && r.origOrder == 13500);
    CHECK(r.origEffect == 0x0020283Cu && r.ownedMask == 0x3C && r.station == station(HIDDEN));
    CHECK(r.asset == asset(HIDDEN) && r.nText == 1);
    CHECK(flagsOf(g, HIDDEN) == 0x2A && wheelOf(g) == WHEEL + 1);
    tk.undo(1, noSleep);
    simulateSort(g);
    CHECK(flagsOf(g, HIDDEN) == 0x12 && orderOf(g, HIDDEN) == 13500 && effectOf(g, HIDDEN) == 0x0020283Cu);
    CHECK(nameShown(g) == ORIG && wheelOf(g) == WHEEL);
  }
  build(g);
  setWheelOpen(g, false);
  arrangeUnlocked(g);
  g.put<uint8_t>(hiddenFlags, 0x02);
  g.put<uint32_t>(hiddenOrder, 24000);
  {
    LegacyV1 v{};
    std::memcpy(v.magic, "TKOV", 4);
    v.hash = HASH, v.station = station(HIDDEN), v.unlocked = 1, v.origFlags = 0x12, v.origOrder = 13500;
    v.nText = 9;  // more text objects than we keep: rejected
    g.write(BLOCK + StationTakeover::kOffState, &v, sizeof v);
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    const Saved r = recordOf(g);
    CHECK(r.unlocked == 0 && r.station == station(HIDDEN) && std::memcmp(r.magic, "TKOV", 4) != 0);
    CHECK(flagsOf(g, HIDDEN) == 0x02 && orderOf(g, HIDDEN) == 24000);  // nothing adopted, nothing written
  }

  // 8. a replacement asset on the same station object: our ownership is dropped without writing
  //    the old originals into the new asset; the new asset is then unlocked on its own originals
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    g.put<uint64_t>(station(HIDDEN) + OASSET, AS1);
    g.put<uint32_t>(AS1 + 8, HASH);
    g.put<uint32_t>(AS1 + 0xC, 13500u);
    g.put<uint8_t>(AS1 + 1, 0x12);
    g.put<uint32_t>(AS1 + 0x2C, 0x0020283Cu);
    const uint8_t oldFlags = flagsOf(g, HIDDEN);
    CHECK(tk.step(t += 1.1) == S::Active);  // the station is still on the wheel: nothing is written
    CHECK(recordOf(g).unlocked == 0);
    CHECK(g.get<uint8_t>(AS1 + 1) == 0x12 && g.get<uint32_t>(AS1 + 0xC) == 13500u && g.get<uint32_t>(AS1 + 0x2C) == 0x0020283Cu);
    CHECK(g.get<uint8_t>(asset(HIDDEN) + 1) == oldFlags);
    CHECK(evictArmedOn(g, station(HIDDEN), AS1));  // the old target was disarmed, the new asset armed
    CHECK(tick(tk, g, t, 1.1) != S::Active);  // the new asset is hidden: the game sorts it off, we unlock it
    const Saved r = recordOf(g);
    CHECK(r.unlocked == 1 && r.asset == AS1 && r.origFlags == 0x12 && r.origOrder == 13500);
    CHECK(settle(tk, g, t) == S::Active && wheelOf(g) == WHEEL + 1);
    CHECK(g.get<uint8_t>(AS1 + 1) == 0x2A && g.get<uint32_t>(AS1 + 0xC) == 24000u);
    CHECK(g.get<uint8_t>(asset(HIDDEN) + 1) == oldFlags);  // the old asset untouched by the new unlock
  }

  // 9. a failed restore keeps the record: during release() (another mod hooks in) and during undo()
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    const uint8_t theirs[8] = {0xE9, 0x11, 0x22, 0x33, 0x44, 0x56, 0x53, 0x48};
    g.write(FN, theirs, 8);
    setWheelOpen(g, true);
    CHECK(tk.step(t += 1.5) == S::SteppedAside);  // our name back at once; the unlock waits for the wheel
    CHECK(nameShown(g) == ORIG && recLive(recordOf(g)) && recordOf(g).unlocked == 1);
    setWheelOpen(g, false);
    g.failVa = hiddenFlags;  // the restore's flags write fails
    CHECK(tk.step(t += 1.5) == S::SteppedAside);
    CHECK(recLive(recordOf(g)) && recordOf(g).unlocked == 1 && flagsOf(g, HIDDEN) == 0x2A);
    CHECK(tk.step(t += 1.5) == S::SteppedAside);  // the retry goes through
    CHECK(!recLive(recordOf(g)) && flagsOf(g, HIDDEN) == 0x12 && orderOf(g, HIDDEN) == 13500);
  }
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    g.failVa = hiddenFlags;
    tk.undo(1, noSleep);
    const Saved r = recordOf(g);
    CHECK(recLive(r) && r.unlocked == 1 && r.nText == 1 && flagsOf(g, HIDDEN) == 0x2A);
    CHECK(nameShown(g) == ORIG);  // the name is back regardless
    tk.undo(1, noSleep);          // the retry
    CHECK(!recLive(recordOf(g)) && flagsOf(g, HIDDEN) == 0x12 && orderOf(g, HIDDEN) == 13500);
  }

  // 10. order saturation: an existing wheel station at 99999 keeps ours at 99999 (clamped), and
  //     the wheel membership still converges; a station at 50000 gives 51000 (maxOrder + 1000)
  build(g);
  setWheelOpen(g, false);
  g.put<uint32_t>(asset(3) + 0xC, 99999u);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    CHECK(orderOf(g, HIDDEN) == 99999 && wheelOf(g) == WHEEL + 1);
    uint32_t at = 0;
    for (uint32_t i = 0; i < wheelOf(g); ++i)
      if (listAt(g, i) == station(HIDDEN)) at = i;
    CHECK(at < wheelOf(g));
  }
  build(g);
  setWheelOpen(g, false);
  g.put<uint32_t>(asset(3) + 0xC, 50000u);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    CHECK(orderOf(g, HIDDEN) == 51000);
  }

  // 11. a locked non-Thrillbilly station (0x06, like the vault) reports unsupported eligibility
  //     once, and is never written or retried
  build(g);
  setWheelOpen(g, false);
  g.put<uint8_t>(hiddenFlags, 0x06);
  g.put<uint32_t>(asset(HIDDEN) + 8, 0x5555u);
  {
    StationTakeover tk(g, addrs(), BLOCK, 0x5555u);
    CHECK(tk.step(t += 2) == S::Waiting);
    CHECK(tk.why() && std::strstr(tk.why(), "unsupported") != nullptr);
    CHECK(flagsOf(g, HIDDEN) == 0x06 && dirtyOf(g) == 0);
    const int w0 = g.writes;
    CHECK(tk.step(t += 1.5) == S::Waiting);
    CHECK(tk.step(t += 1.5) == S::Waiting);
    CHECK(g.writes == w0);
  }

  // restart while on the wheel: the record says unlocked, nothing is unlocked a second time
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover a(g, addrs(), BLOCK, HASH);
    CHECK(settle(a, g, t) == S::Active);
  }
  {
    StationTakeover b(g, addrs(), BLOCK, HASH);
    CHECK(settle(b, g, t) == S::Active && wheelOf(g) == WHEEL + 1 && dirtyOf(g) == 0);
    CHECK(recordOf(g).origFlags == 0x12 && recordOf(g).origOrder == 13500);
    b.undo(1, noSleep);
    simulateSort(g);
    CHECK(wheelOf(g) == WHEEL && flagsOf(g, HIDDEN) == 0x12 && nameShown(g) == ORIG);
  }

  // another mod's hook at the entry: nothing written at all
  build(g);
  g.put<uint8_t>(FN, 0xE9);
  {
    StationTakeover a(g, addrs(), BLOCK, HASH);
    CHECK(a.step(t += 2) == S::SteppedAside);
    CHECK(a.step(t += 2) == S::SteppedAside);
    a.undo(1, noSleep);
    // game memory untouched (only our block holds our state)
    CHECK(wheelOf(g) == WHEEL && listAt(g, HIDDEN) == station(HIDDEN) && nameShown(g) == ORIG);
    CHECK(flagsOf(g, HIDDEN) == 0x12 && g.get<uint8_t>(FN) == 0xE9);
  }

  // another mod hooks in while the station is ours (wheel open at first): our name text off at
  // once, its hook left alone, the unlock undone once the wheel closes, nothing written after
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover a(g, addrs(), BLOCK, HASH);
    CHECK(settle(a, g, t) == S::Active);
    a.setText("Spotify", "Song", "Artist");
    a.step(t += 0.01);
    CHECK(nameShown(g) == "Spotify~n~Song~n~Artist");
    const uint8_t theirs[8] = {0xE9, 0x11, 0x22, 0x33, 0x44, 0x56, 0x53, 0x48};
    g.write(FN, theirs, 8);
    setWheelOpen(g, true);
    CHECK(a.step(t += 1.5) == S::SteppedAside);
    CHECK(nameShown(g) == ORIG && wheelOf(g) == WHEEL + 1);
    a.setText("Spotify", "Other", "Song");
    CHECK(a.step(t += 0.01) == S::SteppedAside && nameShown(g) == ORIG);
    CHECK(a.step(t += 1.5) == S::SteppedAside && wheelOf(g) == WHEEL + 1);
    setWheelOpen(g, false);
    CHECK(a.step(t += 1.5) == S::SteppedAside);  // the unlock goes back now
    simulateSort(g);
    CHECK(wheelOf(g) == WHEEL);
    CHECK(flagsOf(g, HIDDEN) == 0x12 && orderOf(g, HIDDEN) == 13500);
    for (uint32_t i = 0; i < WHEEL; ++i) CHECK(listAt(g, i) == station(i));
    uint8_t entry[8];
    g.read(FN, entry, 8);
    CHECK(!std::memcmp(entry, theirs, 8));
    const int w0 = g.writes;
    CHECK(a.step(t += 1.5) == S::SteppedAside);
    a.undo(1, noSleep);
    CHECK(g.writes == w0);
  }

  // their hook goes again before the wheel closed: the station is ours again
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover a(g, addrs(), BLOCK, HASH);
    CHECK(settle(a, g, t) == S::Active);
    const uint8_t theirs[8] = {0xE9, 0x11, 0x22, 0x33, 0x44, 0x56, 0x53, 0x48};
    g.write(FN, theirs, 8);
    setWheelOpen(g, true);
    CHECK(a.step(t += 1.5) == S::SteppedAside && nameShown(g) == ORIG);
    g.write(FN, NoTrackHook::kOriginal, 8);
    setWheelOpen(g, false);
    CHECK(settle(a, g, t) == S::Active && nameShown(g) == "Spotify" && hookEntry(g) == NoTrackHook::Entry::Ours &&
          wheelOf(g) == WHEEL + 1);
    a.undo(1, noSleep);
  }

  // a station the game itself shows (already on the wheel): the list and the flags are never touched
  build(g);
  {
    const uint32_t h = 0x1000u + 3;
    StationTakeover a(g, addrs(), BLOCK, h);
    // give station 3 a text object: reuse the store with its hash
    const uint64_t grp = 0xA000 + ((h >> 7) & 3) * 0x110;
    g.put<uint8_t>(grp + 5, uint8_t(h & 0x7F));
    g.put<uint32_t>(grp + 0x10 + 5 * 16, h);
    g.put<uint64_t>(grp + 0x10 + 5 * 16 + 8, TEXTOBJ);
    CHECK(settle(a, g, t) == S::Active && wheelOf(g) == WHEEL && listAt(g, 3) == station(3));
    CHECK(flagsOf(g, 3) == 0x02 && dirtyOf(g) == 0);
    a.undo(1, noSleep);
    CHECK(wheelOf(g) == WHEEL && nameShown(g) == ORIG);
  }

  // the radio is not loaded yet
  build(g);
  g.put<uint64_t>(MGRG, 0);
  {
    StationTakeover a(g, addrs(), BLOCK, HASH);
    CHECK(a.step(t += 2) == S::Waiting && a.why());
  }

  // a failed write before the list-dirty flag: the flag is not marked at all
  build(g);
  setWheelOpen(g, false);
  g.put<uint8_t>(MGR + ODIRTY, 0x5A);
  g.failVa = hiddenFlags;  // the asset flags write
  {
    StationTakeover a(g, addrs(), BLOCK, HASH);
    CHECK(a.step(t += 2) == S::Waiting && dirtyOf(g) == 0x5A);
  }
  // ...and a failed write during undo: no list-dirty flag either
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover a(g, addrs(), BLOCK, HASH);
    CHECK(settle(a, g, t) == S::Active);
    g.put<uint8_t>(MGR + ODIRTY, 0x5A);
    g.failVa = hiddenFlags;
    a.undo(1, noSleep);
    CHECK(dirtyOf(g) == 0x5A);
  }

  // --- post-review regressions ---

  // PendingSort eligibility re-validation: the owned flags are overwritten before the game
  // sorts; we go back to PendingApply (keeping the original TKV2 snapshot) and converge cleanly
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(tk.step(t += 2) == S::Waiting);  // unlock applied, waiting for the sort
    CHECK(flagsOf(g, HIDDEN) == 0x2A && dirtyOf(g) == 1);
    CHECK(evictArmedOn(g, station(HIDDEN), asset(HIDDEN)));  // armed during PendingSort
    g.put<uint8_t>(hiddenFlags, 0x12);  // zone/reload restores the hidden bits
    CHECK(tk.step(t += 1.1) == S::Waiting);
    CHECK(flagsOf(g, HIDDEN) == 0x12);  // no blind retry: back to PendingApply first
    Saved r = recordOf(g);
    CHECK(r.unlocked == 1 && r.origFlags == 0x12 && r.origOrder == 13500 && r.origEffect == 0x0020283Cu);
    CHECK(tk.step(t += 1.1) == S::Waiting);  // unlock() reconciles all fields with the snapshot
    CHECK(flagsOf(g, HIDDEN) == 0x2A && orderOf(g, HIDDEN) == 24000 && dirtyOf(g) == 1);
    r = recordOf(g);
    CHECK(r.unlocked == 1 && r.origFlags == 0x12 && r.origOrder == 13500 && r.origEffect == 0x0020283Cu);
    CHECK(settle(tk, g, t) == S::Active && wheelOf(g) == WHEEL + 1);
    CHECK(recordOf(g).origFlags == 0x12 && recordOf(g).origOrder == 13500);
  }

  // PendingSort bounded backoff: after 3 retries it waits 10 s, then re-applies (never stuck)
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(tk.step(t += 2) == S::Waiting);
    for (int k = 0; k < 3; ++k) {
      g.put<uint8_t>(MGR + ODIRTY, 0);
      CHECK(tk.step(t += 2.5) == S::Waiting);
      CHECK(dirtyOf(g) == 1);
    }
    g.put<uint8_t>(MGR + ODIRTY, 0);
    for (int k = 0; k < 4; ++k) {
      CHECK(tk.step(t += 2.0) == S::Waiting);
      CHECK(dirtyOf(g) == 0);
    }
    CHECK(tk.step(t += 2.0) == S::Waiting && dirtyOf(g) == 0);  // 8 s: still backing off
    CHECK(tk.step(t += 2.0) == S::Waiting && dirtyOf(g) == 0);  // 10 s: back to PendingApply
    CHECK(tk.step(t += 1.1) == S::Waiting && dirtyOf(g) == 1);  // re-applied, sort requested
    CHECK(flagsOf(g, HIDDEN) == 0x2A);
    const Saved r = recordOf(g);
    CHECK(r.origFlags == 0x12 && r.origOrder == 13500 && r.origEffect == 0x0020283Cu);
    g.put<uint8_t>(MGR + ODIRTY, 1);
    CHECK(settle(tk, g, t) == S::Active);
  }

  // readMgr() temporarily failing resets transient sort state, keeps s_.unlocked, disarms evict
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(tk.step(t += 2) == S::Waiting);
    CHECK(evictArmedOn(g, station(HIDDEN), asset(HIDDEN)));
    g.put<uint64_t>(MGRG, 0);
    CHECK(tk.step(t += 1.1) == S::Waiting);
    CHECK(tk.why() && std::strstr(tk.why(), "radio not loaded") != nullptr);
    Saved r = recordOf(g);
    CHECK(r.unlocked == 1 && r.origFlags == 0x12 && r.origOrder == 13500);
    CHECK(evictSharedOf(g).enabled == 0);
    g.put<uint64_t>(MGRG, MGR);
    CHECK(settle(tk, g, t) == S::Active && wheelOf(g) == WHEEL + 1);
    r = recordOf(g);
    CHECK(r.unlocked == 1 && r.origFlags == 0x12 && r.origOrder == 13500 && r.origEffect == 0x0020283Cu);
    CHECK(evictArmedOn(g, station(HIDDEN), asset(HIDDEN)));
  }

  // Thrillbilly EvictHook is mandatory: a refused arm blocks Active, why() surfaces the reason
  // and refusals back off (no retry within 10 s); after the backoff it converges
  build(g);
  setWheelOpen(g, false);
  g.put<uint64_t>(VEHVT, 0xDEAD);  // vtable fingerprint mismatch: arm refuses
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(tk.step(t += 2) == S::Waiting);
    CHECK(flagsOf(g, HIDDEN) == 0x2A);  // the unlock itself is still applied
    CHECK(!evictArmedOn(g, station(HIDDEN), asset(HIDDEN)));
    CHECK(tk.why() && std::strstr(tk.why(), "fingerprint") != nullptr);
    g.put<uint64_t>(VEHVT, 0xAB00);  // fingerprint fixed, but the 10 s backoff holds
    CHECK(tk.step(t += 1.1) == S::Waiting);
    CHECK(tk.why() && std::strstr(tk.why(), "fingerprint") != nullptr);
    CHECK(!evictArmedOn(g, station(HIDDEN), asset(HIDDEN)));
    CHECK(settle(tk, g, t) == S::Active);
    CHECK(evictArmedOn(g, station(HIDDEN), asset(HIDDEN)));
    CHECK(evictSlotsStub(g));
    tk.undo(1, noSleep);
    CHECK(evictSlotsOriginal(g));
  }
  // another owner's predicate in a slot: refused with that reason, the slot left untouched
  build(g);
  setWheelOpen(g, false);
  g.put<uint64_t>(VEHVT + EVSLOT, 0x12345678);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(tk.step(t += 2) == S::Waiting);
    CHECK(tk.why() && std::strstr(tk.why(), "someone else") != nullptr);
    CHECK(g.get<uint64_t>(VEHVT + EVSLOT) == 0x12345678);
    CHECK(tk.step(t += 1.1) == S::Waiting);
    CHECK(g.get<uint64_t>(VEHVT + EVSLOT) == 0x12345678);
  }
  // without evict addresses Thrillbilly is never Active
  build(g);
  setWheelOpen(g, false);
  {
    TakeoverAddrs none = addrs();
    none.evict = EvictAddrs{};
    StationTakeover tk(g, none, BLOCK, HASH);
    for (int k = 0; k < 12; ++k) CHECK(tick(tk, g, t, 1.1) != S::Active);
    CHECK(tk.why() && std::strstr(tk.why(), "addresses missing") != nullptr);
  }

  // undo removes the reception hook BEFORE undoUnlock() writes the asset back
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    CHECK(evictArmedOn(g, station(HIDDEN), asset(HIDDEN)));
    g.writeLog.clear();
    tk.undo(1, noSleep);
    CHECK(evictSlotsOriginal(g));
    CHECK(!recLive(recordOf(g)) && flagsOf(g, HIDDEN) == 0x12 && orderOf(g, HIDDEN) == 13500);
    bool sawSlot = false, slotBeforeFlags = false;
    for (const auto& w : g.writeLog) {
      if (w.first == VEHVT + EVSLOT || w.first == PORTVT + EVSLOT) sawSlot = true;
      if (w.first == hiddenFlags) {
        slotBeforeFlags = sawSlot;
        break;
      }
    }
    CHECK(sawSlot && slotBeforeFlags);
  }

  // release() with a failed evictRemove() does not go permanently aside: even an already-visible
  // station with nothing else written retries cleanup and restores the hook slots
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, 0x1000u + 3);  // visible station 3, no text object for it
    CHECK(tk.step(t += 2) == S::Waiting);
    CHECK(evictArmedOn(g, station(3), asset(3)));
    CHECK(recordOf(g).unlocked == 0 && recordOf(g).nText == 0);
    const uint8_t theirs[8] = {0xE9, 0x11, 0x22, 0x33, 0x44, 0x56, 0x53, 0x48};
    g.write(FN, theirs, 8);
    g.failVa = VEHVT + EVSLOT;  // restoring the veh predicate slot fails once
    CHECK(tk.step(t += 1.5) == S::SteppedAside);
    CHECK(evictSlotAt(g, VEHVT) == BLOCK + EvictHook::kOffStub);  // not aside with our hook left
    CHECK(tk.step(t += 1.5) == S::SteppedAside);  // retry removes it
    CHECK(evictSlotsOriginal(g));
    const int w0 = g.writes;
    CHECK(tk.step(t += 1.5) == S::SteppedAside);
    CHECK(g.writes == w0);
  }
  // ... and on an unlocked station the failed cleanup keeps the unlock and the saved record
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    const uint8_t theirs[8] = {0xE9, 0x11, 0x22, 0x33, 0x44, 0x56, 0x53, 0x48};
    g.write(FN, theirs, 8);
    g.failVa = VEHVT + EVSLOT;
    CHECK(tk.step(t += 1.5) == S::SteppedAside);
    CHECK(recLive(recordOf(g)) && recordOf(g).unlocked == 1 && flagsOf(g, HIDDEN) == 0x2A);
    CHECK(evictSlotAt(g, VEHVT) == BLOCK + EvictHook::kOffStub);
    CHECK(tk.step(t += 1.5) == S::SteppedAside);
    CHECK(!recLive(recordOf(g)) && flagsOf(g, HIDDEN) == 0x12 && orderOf(g, HIDDEN) == 13500);
    CHECK(evictSlotsOriginal(g));
  }

  // interrupted release: during release() remove()'s first readState() fails, so disarm() fails
  // while remove() still restores both predicate slots to expectedOrig; the next step (hook gone
  // again) must not report Active with the original slots in place: it retries disarm, re-installs
  // both slots, re-arms for (station, asset), and only then returns Active
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    CHECK(evictSlotsStub(g));
    CHECK(evictArmedOn(g, station(HIDDEN), asset(HIDDEN)));
    const uint8_t theirs[8] = {0xE9, 0x11, 0x22, 0x33, 0x44, 0x56, 0x53, 0x48};
    g.write(FN, theirs, 8);  // a foreign no-track hook starts release()
    g.failReadVa = BLOCK + EvictHook::kOffState;  // disarm()'s initial readState fails once
    CHECK(tk.step(t += 1.5) == S::SteppedAside);
    CHECK(evictSlotsOriginal(g));  // remove() still restored both slots to expectedOrig
    CHECK(recLive(recordOf(g)) && recordOf(g).unlocked == 1);  // cleanup is still owed
    // the transient read failure is consumed; the foreign hook goes before the next release retry
    g.failReadVa = ~uint64_t(0);
    g.write(FN, NoTrackHook::kOriginal, 8);
    CHECK(tk.step(t += 1.5) == S::Active);
    CHECK(evictSlotsStub(g));  // never Active with the original slots back in place
    CHECK(evictArmedOn(g, station(HIDDEN), asset(HIDDEN)));
    CHECK(evictSharedOf(g).enabled == 1);
    CHECK(hookEntry(g) == NoTrackHook::Entry::Ours && nameShown(g) == "Spotify");
    tk.undo(1, noSleep);
    CHECK(evictSlotsOriginal(g));
  }

  // station wrapper rebuilt around the surviving asset: originals stay intact for undo, text
  // re-scans and the evict hook re-targets the new wrapper
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    CHECK(wheelOf(g) == WHEEL + 1);
    for (uint32_t i = 0; i < wheelOf(g); ++i)
      if (listAt(g, i) == station(HIDDEN)) g.put<uint64_t>(MGR + OLIST + 8u * i, NEWST);
    g.put<uint64_t>(NEWST + OASSET, asset(HIDDEN));
    g.put<float>(NEWST + OREC, 0.0f);
    CHECK(settle(tk, g, t) == S::Active);
    Saved r = recordOf(g);
    CHECK(r.station == NEWST && r.asset == asset(HIDDEN) && r.unlocked == 1);
    CHECK(r.origFlags == 0x12 && r.origOrder == 13500 && r.origEffect == 0x0020283Cu);
    CHECK(flagsOf(g, HIDDEN) == 0x2A && orderOf(g, HIDDEN) == 24000);
    CHECK(evictArmedOn(g, NEWST, asset(HIDDEN)));
    CHECK(evictSlotsStub(g));
    tk.undo(1, noSleep);
    CHECK(flagsOf(g, HIDDEN) == 0x12 && orderOf(g, HIDDEN) == 13500 && effectOf(g, HIDDEN) == 0x0020283Cu);
    CHECK(!recLive(recordOf(g)));
  }

  // an already-visible station whose asset pointer changes re-arms the evict hook on the new asset
  build(g);
  setWheelOpen(g, false);
  {
    const uint32_t h = 0x1000u + 3;
    const uint64_t grp = 0xA000 + ((h >> 7) & 3) * 0x110;
    g.put<uint8_t>(grp + 5, uint8_t(h & 0x7F));
    g.put<uint32_t>(grp + 0x10 + 5 * 16, h);
    g.put<uint64_t>(grp + 0x10 + 5 * 16 + 8, TEXTOBJ);
    StationTakeover tk(g, addrs(), BLOCK, h);
    CHECK(settle(tk, g, t) == S::Active);
    CHECK(evictArmedOn(g, station(3), asset(3)));
    g.put<uint64_t>(station(3) + OASSET, AS2);
    g.put<uint32_t>(AS2 + 8, h);
    g.put<uint32_t>(AS2 + 0xC, 30u);
    g.put<uint8_t>(AS2 + 1, 0x02);
    g.put<uint32_t>(AS2 + 0x2C, 7u);
    CHECK(tick(tk, g, t, 1.1) == S::Active);
    CHECK(evictArmedOn(g, station(3), AS2));
    CHECK(evictSlotsStub(g));
  }

  // wheel open during repair: deferred read-only, repaired + listDirty once the wheel closes;
  // the repair backoff clears once its 60 s timestamp window is empty
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    setWheelOpen(g, true);
    g.put<uint8_t>(MGR + ODIRTY, 0);
    g.put<uint8_t>(hiddenFlags, 0x02);
    tick(tk, g, t, 1.5);
    CHECK(flagsOf(g, HIDDEN) == 0x02 && dirtyOf(g) == 0);
    const int wOpen = g.writes;
    tick(tk, g, t, 1.5);
    CHECK(g.writes == wOpen);  // no writes at all while the repair is deferred
    setWheelOpen(g, false);
    tick(tk, g, t, 1.5);
    CHECK(flagsOf(g, HIDDEN) == 0x2A && dirtyOf(g) == 1);
  }
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    for (int k = 0; k < 6; ++k) {
      g.put<uint8_t>(hiddenFlags, 0x02);
      tick(tk, g, t, 1.5);
      CHECK(flagsOf(g, HIDDEN) == (k < 5 ? 0x2A : 0x02));  // five repairs, then the backoff
    }
    g.put<uint8_t>(hiddenFlags, 0x2A);  // healthy while the 60 s window empties
    tick(tk, g, t, 61);
    g.put<uint8_t>(hiddenFlags, 0x02);
    tick(tk, g, t, 1.5);
    CHECK(flagsOf(g, HIDDEN) == 0x2A);  // backoff was cleared, repair works again
  }

  // legacy TKOV migration: a transient asset read failure preserves the TKOV record and retries
  build(g);
  setWheelOpen(g, false);
  arrangeUnlocked(g);
  g.put<uint8_t>(hiddenFlags, 0x02);
  g.put<uint32_t>(hiddenOrder, 24000);
  g.put<uint32_t>(hiddenEffect, 0xFFFFFFFFu);
  {
    LegacyV1 v{};
    std::memcpy(v.magic, "TKOV", 4);
    v.hash = HASH, v.station = station(HIDDEN), v.unlocked = 1, v.origIndex = HIDDEN, v.wheelAfter = WHEEL + 1;
    v.origOrder = 13500, v.origEffect = 0x0020283Cu, v.origFlags = 0x12, v.nText = 1;
    v.textObj[0] = TEXTOBJ, v.textOrig[0] = ORIGSTR;
    g.write(BLOCK + StationTakeover::kOffState, &v, sizeof v);
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    g.failReadVa = hiddenFlags;  // the migration's asset flags read fails once
    CHECK(tk.step(t += 2) == S::Waiting);
    CHECK(tk.why() && std::strstr(tk.why(), "migrating") != nullptr);
    LegacyV1 still{};
    g.read(BLOCK + StationTakeover::kOffState, &still, sizeof still);
    CHECK(std::memcmp(still.magic, "TKOV", 4) == 0 && still.hash == HASH && still.unlocked == 1 &&
          still.origFlags == 0x12 && still.origOrder == 13500);
    CHECK(flagsOf(g, HIDDEN) == 0x02 && orderOf(g, HIDDEN) == 24000);  // legacy record not overwritten
    CHECK(settle(tk, g, t) == S::Active);
    const Saved r = recordOf(g);
    CHECK(recLive(r) && r.unlocked == 1 && r.asset == asset(HIDDEN) && r.origFlags == 0x12 && r.origOrder == 13500);
    CHECK(flagsOf(g, HIDDEN) == 0x2A && wheelOf(g) == WHEEL + 1);
    tk.undo(1, noSleep);
    CHECK(flagsOf(g, HIDDEN) == 0x12 && orderOf(g, HIDDEN) == 13500 && effectOf(g, HIDDEN) == 0x0020283Cu);
  }
  // tightened legacy order check: a ragged order is not our old unlock; nothing is adopted
  build(g);
  setWheelOpen(g, false);
  arrangeUnlocked(g);
  g.put<uint8_t>(hiddenFlags, 0x02);
  g.put<uint32_t>(hiddenOrder, 23500);
  g.put<uint32_t>(hiddenEffect, 0xFFFFFFFFu);
  {
    LegacyV1 v{};
    std::memcpy(v.magic, "TKOV", 4);
    v.hash = HASH, v.station = station(HIDDEN), v.unlocked = 1, v.origIndex = HIDDEN, v.wheelAfter = WHEEL + 1;
    v.origOrder = 13500, v.origEffect = 0x0020283Cu, v.origFlags = 0x12, v.nText = 1;
    v.textObj[0] = TEXTOBJ, v.textOrig[0] = ORIGSTR;
    g.write(BLOCK + StationTakeover::kOffState, &v, sizeof v);
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    g.failReadVa = hiddenFlags;
    CHECK(tk.step(t += 2) == S::Waiting);
    CHECK(settle(tk, g, t) == S::Active);  // migration retries on the next step
    const Saved r = recordOf(g);
    CHECK(recLive(r) && r.unlocked == 0 && r.asset == 0);
    CHECK(flagsOf(g, HIDDEN) == 0x02 && orderOf(g, HIDDEN) == 23500);  // untouched
  }

  // asset replacement while the old evict hook cannot be disarmed: step() stays Waiting (never
  // Active) while every disarm write fails, the old target stays live, and the new target is
  // armed as soon as the writes recover
  build(g);
  setWheelOpen(g, false);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk, g, t) == S::Active);
    CHECK(evictArmedOn(g, station(HIDDEN), asset(HIDDEN)));
    g.put<uint64_t>(station(HIDDEN) + OASSET, AS1);
    g.put<uint32_t>(AS1 + 8, HASH);
    g.put<uint32_t>(AS1 + 0xC, 13500u);
    g.put<uint8_t>(AS1 + 1, 0x12);
    g.put<uint32_t>(AS1 + 0x2C, 0x0020283Cu);
    const uint64_t enabledVa = BLOCK + EvictHook::kOffState + offsetof(EvictShared, enabled);
    g.failWrites(enabledVa, 0);  // every disarm publish write fails
    for (int k = 0; k < 4; ++k) {
      CHECK(tick(tk, g, t, 1.1) == S::Waiting);
      CHECK(tk.why() && std::strstr(tk.why(), "waiting to disarm previous evict hook") != nullptr);
      CHECK(evictSharedOf(g).enabled == 1);
      CHECK(evictArmedOn(g, station(HIDDEN), asset(HIDDEN)));
      CHECK(evictSlotsStub(g));
    }
    g.failVa = ~uint64_t(0);
    g.failLeft = 1;  // writes recover
    CHECK(settle(tk, g, t) == S::Active);
    CHECK(evictArmedOn(g, station(HIDDEN), AS1));
    CHECK(evictSlotsStub(g));
    CHECK(g.get<uint8_t>(AS1 + 1) == 0x2A && g.get<uint32_t>(AS1 + 0xC) == 24000u);
    const Saved r = recordOf(g);
    CHECK(recLive(r) && r.unlocked == 1 && r.asset == AS1 && r.origFlags == 0x12 && r.origOrder == 13500 &&
          r.origEffect == 0x0020283Cu);
    tk.undo(1, noSleep);
    simulateSort(g);
    CHECK(g.get<uint8_t>(AS1 + 1) == 0x12 && g.get<uint32_t>(AS1 + 0xC) == 13500u &&
          g.get<uint32_t>(AS1 + 0x2C) == 0x0020283Cu);
    CHECK(evictSlotsOriginal(g) && !recLive(recordOf(g)));
  }

  // hot restart with a transient read failure on the saved TKV2 record: no blank record is
  // written over it, the read retries cleanly, and the originals survive to undo()
  build(g);
  setWheelOpen(g, false);
  Saved before{};
  {
    StationTakeover a(g, addrs(), BLOCK, HASH);
    CHECK(settle(a, g, t) == S::Active);
    CHECK(flagsOf(g, HIDDEN) == 0x2A && orderOf(g, HIDDEN) == 24000);
    before = recordOf(g);
    CHECK(recLive(before) && before.unlocked == 1 && before.origFlags == 0x12 && before.origOrder == 13500 &&
          before.origEffect == 0x0020283Cu && before.nText >= 1);
  }
  {
    StationTakeover b(g, addrs(), BLOCK, HASH);
    g.failReadVa = BLOCK + StationTakeover::kOffState;  // loadState()'s read fails once
    const int w0 = g.writes;
    CHECK(b.step(t += 2) == S::Waiting);
    CHECK(b.why() && std::strstr(b.why(), "waiting to read saved takeover state") != nullptr);
    CHECK(g.writes == w0);  // nothing written: the TKV2 record is left untouched
    const Saved mid = recordOf(g);
    CHECK(recLive(mid) && std::memcmp(&mid, &before, sizeof mid) == 0);
    CHECK(flagsOf(g, HIDDEN) == 0x2A && orderOf(g, HIDDEN) == 24000 && effectOf(g, HIDDEN) == 0xFFFFFFFFu);
    CHECK(settle(b, g, t) == S::Active);  // retries once the record is readable
    CHECK(recLive(recordOf(g)) && recordOf(g).origFlags == 0x12 && recordOf(g).origOrder == 13500 &&
          recordOf(g).origEffect == 0x0020283Cu);
    b.undo(1, noSleep);
    simulateSort(g);
    CHECK(flagsOf(g, HIDDEN) == 0x12 && orderOf(g, HIDDEN) == 13500 && effectOf(g, HIDDEN) == 0x0020283Cu);
    CHECK(!recLive(recordOf(g)) && nameShown(g) == ORIG && wheelOf(g) == WHEEL);
  }

  // text format
  CHECK(StationTakeover::format("Spotify", "A~n~B", "  C\tD ") == "Spotify~n~A-n-B~n~C D");
  CHECK(StationTakeover::format("", "", "") == "Spotify");
  CHECK(StationTakeover::format("Local", "T", "") == "Local~n~T");
  // our hint keeps the game's markup (button glyphs), after an empty line
  CHECK(StationTakeover::format("Spotify", "T", "A", "~INPUT_SCRIPT_RT~ Skip") == "Spotify~n~T~n~A~n~~INPUT_SCRIPT_RT~ Skip");
  const std::string longUtf8 = std::string(76, 'x') + "\xC3\xA9" + "yyyyy";  // 'é' across the cut
  CHECK(StationTakeover::format("S", longUtf8, "") == "S~n~" + std::string(76, 'x') + "...");
  // wheel fields: broken UTF-8, whitespace, long titles cut at a word with "..."
  CHECK(wheelField("Beyonc\xE9 \xC3\xA9t\xC3\xA9", 80) == "Beyonc? \xC3\xA9t\xC3\xA9");  // Latin-1 byte: '?'
  CHECK(wheelField("\xC0\xAF \xED\xA0\x80 \xF0\x9F\x8E\xB5", 80) == "?? ??? \xF0\x9F\x8E\xB5");  // overlong, surrogate; emoji ok
  CHECK(wheelField("A\r\n\n  B \t", 80) == "A B" && wheelField("   ", 80).empty());
  const std::string longTitle = "Symphony No. 9 in D Minor, Op. 125 \"Choral\": IV. Presto - Allegro assai (Ode to Joy)";
  const std::string cut = wheelField(longTitle, 80);
  CHECK(cut == "Symphony No. 9 in D Minor, Op. 125 \"Choral\": IV. Presto - Allegro assai (Ode...");
  CHECK(cut.size() <= 80 && wheelField(std::string(200, 'z'), 80) == std::string(77, 'z') + "...");
  CHECK(wheelField(std::string(10, 'z'), 10) == std::string(10, 'z'));

  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
