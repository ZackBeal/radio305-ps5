// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// StationTakeover against a fake game: radio manager + station list + assets, a text store in
// the game's Swiss-table layout, the now-playing function's entry. Unlock, name, song text,
// the game resetting a text, a crash and a second run, undo, another mod's hook, a station
// the game itself shows, the wheel being open, and the text format.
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
    auto* p = static_cast<uint8_t*>(d);
    for (size_t i = 0; i < n; ++i) {
      auto it = mem.find(va + i);
      p[i] = it == mem.end() ? 0 : it->second;
    }
    return true;
  }
  bool write(uint64_t va, const void* s, size_t n) override {
    for (size_t i = 0; i < n; ++i) mem[va + i] = static_cast<const uint8_t*>(s)[i];
    ++writes;
    return true;
  }
  template <class T> T get(uint64_t va) { T v{}; read(va, &v, sizeof v); return v; }
  template <class T> void put(uint64_t va, T v) { write(va, &v, sizeof v); }
  std::string str(uint64_t va) {
    std::string s;
    for (char c; (c = char(get<uint8_t>(va))); ++va) s += c;
    return s;
  }
  std::map<uint64_t, uint8_t> mem;
  int writes = 0;
};

constexpr uint32_t HASH = 0xFD094486u, COUNT = 30, WHEEL = 22, HIDDEN = 25;
constexpr uint64_t MGRG = 0x1000, MGR = 0x10000, OCOUNT = 0x840, OLIST = 0x40, OWHEEL = 0x964, OCB = 0xD78, OASSET = 0x368;
constexpr uint64_t FN = 0x2000, VTBL = 0x3000, BLOCK = 0x100000;
constexpr uint64_t TCOUNT = 0x4000, TBITMAP = 0x4008, TPOOL = 0x4010, TSTRIDE = 0x4018;
constexpr uint64_t ST0 = 0x200000, AS0 = 0x300000, TEXTOBJ = 0x500000, ORIGSTR = 0x510000;

uint64_t station(int i) { return ST0 + uint64_t(i) * 0x1000; }
uint64_t asset(int i) { return AS0 + uint64_t(i) * 0x100; }

void build(Sparse& g) {
  g.mem.clear();
  g.put<uint64_t>(MGRG, MGR);
  g.put<uint32_t>(MGR + OCOUNT, COUNT);
  g.put<uint32_t>(MGR + OWHEEL, WHEEL);
  for (int i = 0; i < int(COUNT); ++i) {
    g.put<uint64_t>(MGR + OLIST + 8u * i, station(i));
    g.put<uint64_t>(station(i) + OASSET, asset(i));
    g.put<uint32_t>(asset(i) + 8, i == int(HIDDEN) ? HASH : 0x1000u + i);
    g.put<uint32_t>(asset(i) + 0xC, 10u * i);
    g.put<uint8_t>(asset(i) + 1, i == int(HIDDEN) ? 0x16 : 0x06);
    g.put<uint32_t>(asset(i) + 0x2C, 7);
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
}

TakeoverAddrs addrs() {
  TakeoverAddrs a;
  a.mgrGlobal = MGRG, a.count = OCOUNT, a.list = OLIST, a.wheel = OWHEEL, a.callbacks = OCB, a.asset = OASSET;
  a.currentTrack = FN, a.textVtable = VTBL;
  a.text = {TCOUNT, TBITMAP, TPOOL, TSTRIDE};
  return a;
}

void setWheelOpen(Sparse& g, bool open) { g.put<uint32_t>(MGR + OCB + 0x14, open ? 1 : 0); }
uint64_t listAt(Sparse& g, int i) { return g.get<uint64_t>(MGR + OLIST + 8u * i); }
std::string nameShown(Sparse& g) { return g.str(g.get<uint64_t>(TEXTOBJ + 8)); }

void noSleep(double) {}

// step() until the sliced text lookup is through: begin, a slice per call, then the 1 s check.
StationTakeover::Status settle(StationTakeover& tk, double& t) {
  tk.step(t += 2);
  for (int i = 0; i < 4; ++i) tk.step(t += 0.01);
  return tk.step(t += 1.1);
}

int main() {
  using S = StationTakeover::Status;
  Sparse g;
  build(g);
  double t = 100;

  // the wheel is open: nothing is moved
  setWheelOpen(g, true);
  {
    StationTakeover tk(g, addrs(), BLOCK, HASH);
    CHECK(tk.step(t) == S::Waiting && g.get<uint32_t>(MGR + OWHEEL) == WHEEL && listAt(g, HIDDEN) == station(HIDDEN));
  }
  setWheelOpen(g, false);
  StationTakeover tk(g, addrs(), BLOCK, HASH);
  CHECK(settle(tk, t) == S::Active);
  // unlocked: at index WHEEL, the stations in between moved up one, wheel + 1, asset changed
  CHECK(g.get<uint32_t>(MGR + OWHEEL) == WHEEL + 1 && listAt(g, WHEEL) == station(HIDDEN));
  CHECK(listAt(g, WHEEL + 1) == station(WHEEL) && listAt(g, HIDDEN) == station(HIDDEN - 1) && listAt(g, HIDDEN + 1) == station(HIDDEN + 1));
  CHECK(g.get<uint8_t>(asset(HIDDEN) + 1) == 0x06 && g.get<uint32_t>(asset(HIDDEN) + 0xC) == 10u * (WHEEL - 1) + 1000 &&
        g.get<uint32_t>(asset(HIDDEN) + 0x2C) == 0xFFFFFFFFu);
  // hook on, for this station
  NoTrackHook probe(g, FN, BLOCK + StationTakeover::kOffStub);
  CHECK(probe.entry() == NoTrackHook::Entry::Ours);
  CHECK(g.get<uint64_t>(BLOCK + StationTakeover::kOffStub + 0xA0) == station(HIDDEN));
  CHECK(nameShown(g) == "Spotify");

  // a song: shown at once (not after the 1 s check), through the other buffer
  const uint64_t p0 = g.get<uint64_t>(TEXTOBJ + 8);
  tk.setText("Spotify", "Master of Puppets", "Metallica");
  tk.step(t += 0.01);
  CHECK(nameShown(g) == "Spotify~n~Master of Puppets~n~Metallica" && g.get<uint64_t>(TEXTOBJ + 8) != p0);
  {  // an open wheel still holding the old pointer reads the new song too
    std::string old;
    for (uint64_t a = p0; char c = char(g.get<uint8_t>(a)); ++a) old += c;
    CHECK(old == "Spotify~n~Master of Puppets~n~Metallica");
  }
  // the same text again: no writes
  int w0 = g.writes;
  tk.step(t += 0.01);
  CHECK(g.writes == w0);
  // the once-a-second check writes nothing when all is in place
  w0 = g.writes;
  tk.step(t += 1.5);
  CHECK(g.writes == w0);

  // the game puts its own string back: ours again on the next check; that string is the new original
  const uint64_t NEWSTR = 0x520000;
  g.write(NEWSTR, "Thrillbilly (reloaded)", 23);
  g.put<uint64_t>(TEXTOBJ + 8, NEWSTR);
  tk.step(t += 1.5);
  CHECK(nameShown(g) == "Spotify~n~Master of Puppets~n~Metallica");

  // the text object is freed (no longer a text object): dropped, never written, looked up again
  {
    const uint64_t keep = g.get<uint64_t>(TEXTOBJ);
    g.put<uint64_t>(TEXTOBJ, 0x4242);
    const uint64_t before = g.get<uint64_t>(TEXTOBJ + 8);
    tk.setText("Spotify", "Next", "Song");
    tk.step(t += 1.5);
    CHECK(g.get<uint64_t>(TEXTOBJ + 8) == before && g.get<uint64_t>(TEXTOBJ) == 0x4242);
    g.put<uint64_t>(TEXTOBJ, keep);  // the game makes it again, with its own string: found by the next lookup
    g.put<uint64_t>(TEXTOBJ + 8, NEWSTR);
    settle(tk, t);
    CHECK(nameShown(g) == "Spotify~n~Next~n~Song");
    tk.setText("Spotify", "Master of Puppets", "Metallica");
    tk.step(t += 0.01);
  }

  // the payload dies; the next run adopts the state: no second unlock, and undo still works
  {
    StationTakeover tk2(g, addrs(), BLOCK, HASH);
    CHECK(settle(tk2, t) == S::Active && g.get<uint32_t>(MGR + OWHEEL) == WHEEL + 1 && listAt(g, WHEEL) == station(HIDDEN));
    tk2.undo(2, noSleep);
  }
  CHECK(g.get<uint32_t>(MGR + OWHEEL) == WHEEL);
  for (int i = 0; i < int(COUNT); ++i) CHECK(listAt(g, i) == station(i));
  CHECK(g.get<uint8_t>(asset(HIDDEN) + 1) == 0x16 && g.get<uint32_t>(asset(HIDDEN) + 0xC) == 10u * HIDDEN &&
        g.get<uint32_t>(asset(HIDDEN) + 0x2C) == 7);
  CHECK(g.get<uint64_t>(TEXTOBJ + 8) == NEWSTR);
  CHECK(probe.entry() == NoTrackHook::Entry::Original);

  // undo with the wheel open: name and hook back, the station stays on the wheel
  build(g);
  {
    StationTakeover a(g, addrs(), BLOCK, HASH);
    CHECK(settle(a, t) == S::Active);
    setWheelOpen(g, true);
    a.undo(1, noSleep);
    CHECK(g.get<uint32_t>(MGR + OWHEEL) == WHEEL + 1 && nameShown(g) == "Thrillbilly Mud Club Radio" &&
          probe.entry() == NoTrackHook::Entry::Original);
  }

  // another mod's hook at the entry: nothing written at all
  build(g);
  g.put<uint8_t>(FN, 0xE9);
  {
    StationTakeover a(g, addrs(), BLOCK, HASH);
    CHECK(a.step(t += 2) == S::SteppedAside);
    CHECK(a.step(t += 2) == S::SteppedAside);
    a.undo(1, noSleep);
    // game memory untouched (only our block holds our saved state)
    CHECK(g.get<uint32_t>(MGR + OWHEEL) == WHEEL && listAt(g, HIDDEN) == station(HIDDEN) && nameShown(g) == "Thrillbilly Mud Club Radio" &&
          g.get<uint8_t>(FN) == 0xE9);
  }

  // another mod hooks in while the station is ours (wheel open at first): our name text off at
  // once, its hook left alone, the unlock undone once the wheel closes, nothing written after
  build(g);
  {
    StationTakeover a(g, addrs(), BLOCK, HASH);
    CHECK(settle(a, t) == S::Active);
    a.setText("Spotify", "Song", "Artist");
    a.step(t += 0.01);
    CHECK(nameShown(g) == "Spotify~n~Song~n~Artist");
    const uint8_t theirs[8] = {0xE9, 0x11, 0x22, 0x33, 0x44, 0x56, 0x53, 0x48};
    g.write(FN, theirs, 8);
    setWheelOpen(g, true);
    CHECK(a.step(t += 1.5) == S::SteppedAside);
    CHECK(nameShown(g) == "Thrillbilly Mud Club Radio" && g.get<uint32_t>(MGR + OWHEEL) == WHEEL + 1);
    a.setText("Spotify", "Other", "Song");
    CHECK(a.step(t += 0.01) == S::SteppedAside && nameShown(g) == "Thrillbilly Mud Club Radio");
    CHECK(a.step(t += 1.5) == S::SteppedAside && g.get<uint32_t>(MGR + OWHEEL) == WHEEL + 1);
    setWheelOpen(g, false);
    CHECK(a.step(t += 1.5) == S::SteppedAside);
    CHECK(g.get<uint32_t>(MGR + OWHEEL) == WHEEL);
    for (int i = 0; i < int(COUNT); ++i) CHECK(listAt(g, i) == station(i));
    CHECK(g.get<uint8_t>(asset(HIDDEN) + 1) == 0x16 && g.get<uint32_t>(asset(HIDDEN) + 0xC) == 10u * HIDDEN &&
          g.get<uint32_t>(asset(HIDDEN) + 0x2C) == 7);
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
  {
    StationTakeover a(g, addrs(), BLOCK, HASH);
    CHECK(settle(a, t) == S::Active);
    uint8_t ours[8];
    g.read(FN, ours, 8);
    const uint8_t theirs[8] = {0xE9, 0x11, 0x22, 0x33, 0x44, 0x56, 0x53, 0x48};
    g.write(FN, theirs, 8);
    setWheelOpen(g, true);
    CHECK(a.step(t += 1.5) == S::SteppedAside && nameShown(g) == "Thrillbilly Mud Club Radio");
    g.write(FN, NoTrackHook::kOriginal, 8);
    setWheelOpen(g, false);
    CHECK(settle(a, t) == S::Active && nameShown(g) == "Spotify" && probe.entry() == NoTrackHook::Entry::Ours &&
          g.get<uint32_t>(MGR + OWHEEL) == WHEEL + 1);
    a.undo(1, noSleep);
  }

  // a station the game itself shows (already on the wheel): the list is never touched
  build(g);
  {
    StationTakeover a(g, addrs(), BLOCK, 0x1000u + 3);
    // give station 3 a text object: reuse the store with its hash
    const uint32_t h = 0x1000u + 3;
    const uint64_t grp = 0xA000 + ((h >> 7) & 3) * 0x110;
    g.put<uint8_t>(grp + 5, h & 0x7F);
    g.put<uint32_t>(grp + 0x10 + 5 * 16, h);
    g.put<uint64_t>(grp + 0x10 + 5 * 16 + 8, TEXTOBJ);
    CHECK(settle(a, t) == S::Active && g.get<uint32_t>(MGR + OWHEEL) == WHEEL && listAt(g, 3) == station(3));
    a.undo(1, noSleep);
    CHECK(g.get<uint32_t>(MGR + OWHEEL) == WHEEL && nameShown(g) == "Thrillbilly Mud Club Radio");
  }

  // the radio not loaded yet
  build(g);
  g.put<uint64_t>(MGRG, 0);
  {
    StationTakeover a(g, addrs(), BLOCK, HASH);
    CHECK(a.step(t += 2) == S::Waiting && a.why());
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
