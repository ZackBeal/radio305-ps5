// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#undef NDEBUG
#include <cassert>
#include <cstring>
#include <map>

#include "game/song_line.hpp"
#include "game/station_takeover.hpp"

namespace {

class Game : public sr::GameMemory {
 public:
  bool attach() override { return true; }
  bool attached() const override { return true; }
  bool read(uint64_t addr, void* dst, size_t n) override {
    if (addr >= pool && addr < pool + 20 * 8 && n == 8) ++poolReads;
    auto* out = static_cast<uint8_t*>(dst);
    for (size_t i = 0; i < n; ++i) {
      const auto it = bytes.find(addr + i);
      out[i] = it == bytes.end() ? 0 : it->second;
    }
    return true;
  }
  bool write(uint64_t addr, const void* src, size_t n) override {
    if (addr == rejectWrite) return false;
    if ((addr >= block + sr::SongLine::kOffText &&
         addr < block + sr::SongLine::kOffText + 4 * sr::SongLine::kTextSize) ||
        (addr >= block + sr::SongLine::kOffState && addr < block + sr::SongLine::kOffState + 0x100))
      ++songWrites;
    auto* in = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < n; ++i) bytes[addr + i] = in[i];
    return true;
  }
  template<class T> void put(uint64_t addr, T v) { assert(write(addr, &v, sizeof v)); }
  template<class T> T get(uint64_t addr) { T v{}; read(addr, &v, sizeof v); return v; }
  std::string stringAt(uint64_t addr) {
    char out[96]{};
    read(addr, out, sizeof out - 1);
    return out;
  }
  std::string textOf(uint64_t obj) { return stringAt(get<uint64_t>(obj + 8)); }

  static constexpr uint64_t block = 0x100000, pool = 0x30000;
  std::map<uint64_t, uint8_t> bytes;
  uint64_t rejectWrite = 0;
  unsigned poolReads = 0, songWrites = 0;
};

constexpr uint64_t block = Game::block, mgrG = 0x1000, mgr = 0x10000, fn = 0x2000, textVt = 0x3000;
constexpr uint64_t name = 0x50000, title1 = 0x50010, artist1 = 0x50020, title2 = 0x50030, artist3 = 0x50040;
constexpr uint64_t ourStation = 0x60000, otherStation = 0x61000, tune = 0xF68, stream1 = 0x70000;
constexpr uint64_t stream2 = 0x71000, streamOther = 0x72000, arrayBase = 0x80000, markerBase = 0x81000;
constexpr uint64_t streamVt = 0x90000, clockFn = 0x90100;
constexpr uint32_t stationHash = 0xFD094486;
constexpr uint64_t orig(uint64_t obj) { return obj * 8; }
constexpr uint64_t vehVt = 0xA0000, portVt = 0xA0100, vehOrig = 0xA0200, portOrig = 0xA0300;
constexpr uint32_t evictSlot = 0x20;

sr::TakeoverAddrs takeoverAddrs() {
  sr::TakeoverAddrs a;
  a.mgrGlobal = mgrG, a.count = 0x840, a.list = 0x40, a.wheel = 0x964, a.callbacks = 0xD78, a.asset = 0x368;
  a.listDirty = 0x978, a.reception = 0x64C;
  a.currentTrack = fn, a.textVtable = textVt;
  a.text = {0x4000, 0x4008, 0x4010, 0x4018};
  a.evict = {vehVt, vehOrig, portVt, portOrig, evictSlot, a.asset, a.reception,
             {0xAB00, 0xAB01, 0xAB02, 0xAB03}, {0xCD00, 0xCD01, 0xCD02, 0xCD03}};
  return a;
}

sr::SongLineAddrs songAddrs() {
  sr::SongLineAddrs a;
  a.mgrGlobal = mgrG, a.tuned = tune, a.textVtable = textVt, a.text = takeoverAddrs().text;
  a.track.vtable = streamVt, a.track.clockFn = clockFn, a.track.clockSlot = 0x90;
  a.track.streamCount = 0x14, a.track.streams = 0x18, a.track.kind = 0x90, a.track.state = 0x54;
  a.track.clockStart = 0x80, a.track.clockOffset = 0x88, a.track.handleRef = 0x344, a.track.handleId = 0x340;
  a.track.markerCount = 0xBC, a.track.markers = 0xC0;
  return a;
}

void play(Game& g, uint64_t station, uint64_t stream, int32_t marker) {
  const auto a = songAddrs().track;
  const uint64_t list = arrayBase + (station == ourStation ? 0 : 8);
  const uint64_t markers = markerBase + (stream - stream1);
  g.put<uint32_t>(station + a.streamCount, 1);
  g.put(station + a.streams, list);
  g.put(list, stream);
  g.put(stream, streamVt);
  g.put<uint32_t>(stream + a.kind, 1);
  g.put<uint32_t>(stream + a.state, 5);
  g.put(stream + a.clockStart, -1.0);  // using the stored playback offset
  g.put(stream + a.clockOffset, 0.25);
  g.put<uint32_t>(stream + a.markerCount, 1);
  g.put(stream + a.markers, markers);
  g.put(markers, sr::TrackMarker{100, marker});
}

void text(Game& g, unsigned store, unsigned slot, uint32_t hash, uint64_t obj, const char* s) {
  const uint64_t group = 0x40000 + store * 0x200;
  g.put<uint8_t>(group + slot, hash & 0x7F);
  g.put<uint32_t>(group + 0x10 + slot * 16, hash);
  g.put(group + 0x18 + slot * 16, obj);
  g.put(obj, textVt);
  g.put(obj + 8, orig(obj));
  g.write(orig(obj), s, std::strlen(s) + 1);
}

void setup(Game& g) {
  const auto a = takeoverAddrs();
  g.write(fn, sr::NoTrackHook::kOriginal, 8);
  g.put(mgrG, mgr);
  g.put(mgr + tune, ourStation);
  g.put<uint32_t>(mgr + a.count, 2);
  g.put<uint32_t>(mgr + a.wheel, 2);
  g.put(mgr + a.list, ourStation);
  g.put(mgr + a.list + 8, otherStation);
  g.put<uint64_t>(ourStation + a.asset, 0x62000);
  g.put<uint32_t>(0x62008, stationHash);
  // Fake emitter vtables for the reception (evict) hook: fingerprints at +0x00..+0x18 and
  // the original predicate slots at +0x20.
  for (unsigned i = 0; i < 4; ++i) {
    g.put<uint64_t>(vehVt + 8 * i, 0xAB00 + i);
    g.put<uint64_t>(portVt + 8 * i, 0xCD00 + i);
  }
  g.put<uint64_t>(vehVt + evictSlot, vehOrig);
  g.put<uint64_t>(portVt + evictSlot, portOrig);
  g.put(streamVt + songAddrs().track.clockSlot, clockFn);
  play(g, ourStation, stream1, 5042);
  play(g, otherStation, streamOther, 5042);

  g.put<uint32_t>(a.text.count, 20);
  g.put<uint64_t>(a.text.bitmap, 0x6000);
  g.put<uint32_t>(0x6000, 0x000FFFFF);
  g.put(a.text.pool, Game::pool);
  g.put<uint32_t>(a.text.stride, 8);
  for (unsigned i = 0; i < 20; ++i) {
    const uint64_t store = 0x31000 + i * 0x40, table = store + 8, group = 0x40000 + i * 0x200;
    g.put(Game::pool + i * 8, store);
    g.put(store, table);
    g.put<uint32_t>(table, 1);
    g.put(table + 8, group);
    for (unsigned s = 0; s < 16; ++s) g.put<uint8_t>(group + s, 0x80);
  }
  text(g, 0, 0, stationHash, name, "Stock station");
  text(g, 18, 0, sr::trackMarkerHash(5042, 's'), title1, "Stock title");
  text(g, 18, 1, sr::trackMarkerHash(5042, 'a'), artist1, "Stock artist");
  text(g, 18, 2, sr::trackMarkerHash(5068, 's'), title2, "Next stock title");
  text(g, 19, 0, sr::trackMarkerHash(1409, 'a'), artist3, "Artist only");
  g.songWrites = 0;
}

void steps(sr::StationTakeover& tk, double& now, int n = 150) {
  for (int i = 0; i < n; ++i) tk.step(now += 0.01);
}

}  // namespace

int main() {
  const auto song = songAddrs();
  const auto a = takeoverAddrs();
  auto noSleep = [](double) {};
  {
    Game g;
    setup(g);
    sr::NoTrackHook hook(g, fn, block + sr::StationTakeover::kOffStub);
    assert(hook.install({ourStation}));
    sr::SongLine line(g, song, block);
    line.setText("My song", "My artist");
    assert(!line.step(10.0, ourStation, hook));  // starts the slow title walk
    assert(!line.step(10.01, ourStation, hook) && g.poolReads <= 16);
    for (int i = 2; i < 15; ++i) line.step(10.0 + i * 0.01, ourStation, hook);
    assert(line.ours() && g.textOf(title1) == "My song" && g.textOf(artist1) == "My artist");
    assert(g.poolReads < 27);  // slow title walk, artist found in the remembered store
    sr::NoTrackHook::Stats stats{};
    assert(hook.stats(stats) && stats.count == 0 && hook.entry() == sr::NoTrackHook::Entry::Ours);

    const auto firstBuffer = g.get<uint64_t>(title1 + 8);
    line.setText("Our second song", "Same artist");
    assert(line.step(10.16, ourStation, hook));
    assert(g.get<uint64_t>(title1 + 8) != firstBuffer && g.stringAt(firstBuffer) == "My song");

    play(g, ourStation, stream2, 5068);
    g.poolReads = 0;
    assert(line.step(10.3, ourStation, hook));  // originals back before looking up the next marker
    assert(g.get<uint64_t>(title1 + 8) == orig(title1) && g.get<uint64_t>(artist1 + 8) == orig(artist1));
    assert(g.poolReads == 1);  // new title found via the remembered-store fast path
    for (int i = 1; i < 20; ++i) line.step(10.3 + i * 0.01, ourStation, hook);
    assert(line.ours() && g.textOf(title2) == "Our second song");  // no stock artist for this one
    assert(line.restore() && g.get<uint64_t>(title2 + 8) == orig(title2));
  }
  {
    Game g;
    setup(g);
    sr::NoTrackHook hook(g, fn, block + sr::StationTakeover::kOffStub);
    assert(hook.install({ourStation}));
    sr::SongLine line(g, song, block);
    line.setText("Our song", "Artist");
    // The title write succeeds but the artist write fails. Never reveal that half-pair.
    g.rejectWrite = artist1 + 8;
    for (int i = 0; i < 15; ++i) line.step(10 + i * 0.01, ourStation, hook);
    sr::NoTrackHook::Stats stats{};
    assert(!line.ours() && hook.stats(stats) && stats.count == 1);
    assert(g.get<uint64_t>(title1 + 8) == orig(title1) && g.get<uint64_t>(artist1 + 8) == orig(artist1));
    g.rejectWrite = 0;
    for (int i = 0; i < 30; ++i) line.step(10.26 + i * 0.01, ourStation, hook);
    assert(line.ours());
    // An interrupted restore retains the journal for retry, even after an instance is lost.
    g.rejectWrite = artist1 + 8;
    assert(!line.restore() && g.get<uint64_t>(title1 + 8) == orig(title1));
    g.rejectWrite = 0;
    sr::SongLine recovered(g, song, block);
    assert(recovered.restore() && g.get<uint64_t>(artist1 + 8) == orig(artist1));
  }
  {
    Game g;
    setup(g);
    sr::StationTakeover tk(g, a, block, stationHash, &song);
    double now = 100;
    tk.setText("Spotify", "Current song", "Performer", "Hint");
    steps(tk, now);
    assert(tk.songLineOurs() && g.textOf(name) == "Spotify~n~Hint");
    const uint64_t reset = 0xA10000;
    g.put(title1 + 8, reset);
    steps(tk, now, 30);
    assert(tk.songLineOurs() && g.textOf(title1) == "Current song");
    g.put(mgr + tune, otherStation);  // its marker is the same as ours
    steps(tk, now, 30);
    assert(!tk.songLineOurs() && g.get<uint64_t>(title1 + 8) == reset);
    assert(g.textOf(name) == "Spotify~n~Current song~n~Performer~n~Hint");
    sr::NoTrackHook hook(g, fn, block + sr::StationTakeover::kOffStub);
    sr::NoTrackHook::Stats stats{};
    assert(hook.stats(stats) && stats.count == 1);

    g.put(mgr + tune, ourStation);
    play(g, ourStation, stream2, 1409);  // artist exists in a different store, no title
    steps(tk, now, 40);
    assert(!tk.songLineOurs() && g.get<uint64_t>(artist3 + 8) == orig(artist3));
    play(g, ourStation, stream2, 1);
    steps(tk, now, 30);
    assert(!tk.songLineOurs() && hook.stats(stats) && stats.count == 1);
    play(g, ourStation, stream1, 5042);
    steps(tk, now, 40);
    assert(tk.songLineOurs());
    tk.undo(0, noSleep);
    assert(g.get<uint64_t>(title1 + 8) == reset && g.get<uint64_t>(artist1 + 8) == orig(artist1));
    assert(g.textOf(name) == "Stock station" && hook.entry() == sr::NoTrackHook::Entry::Original);
  }
  {
    Game g;
    setup(g);
    double now = 100;
    {
      sr::StationTakeover first(g, a, block, stationHash, &song);
      first.setText("Spotify", "Before crash", "Artist");
      steps(first, now);
      assert(first.songLineOurs());  // disappears without undo
    }
    sr::StationTakeover second(g, a, block, stationHash, &song);
    second.step(now += 0.01);
    assert(g.textOf(title1) == "Stock title" && g.textOf(artist1) == "Stock artist");
    second.setText("Spotify", "After restart", "Artist");
    steps(second, now);
    assert(second.songLineOurs() && g.textOf(title1) == "After restart");
    const uint8_t foreign[8] = {0xe9, 0x11, 0x22, 0x33, 0x44, 0x56, 0x53, 0x48};
    g.write(fn, foreign, sizeof foreign);
    steps(second, now);
    assert(!second.songLineOurs() && g.textOf(title1) == "Stock title" && g.textOf(name) == "Stock station");
    uint8_t entry[8]{};
    g.read(fn, entry, sizeof entry);
    assert(!std::memcmp(entry, foreign, sizeof entry));
  }
  {
    Game g;
    setup(g);
    double now = 100;
    {
      sr::StationTakeover first(g, a, block, stationHash, &song);
      first.setText("Spotify", "Before rollback", "Artist");
      steps(first, now);
      assert(first.songLineOurs());  // crash before undo
    }
    const uint64_t journal = block + sr::SongLine::kOffState;
    assert(g.get<uint64_t>(journal) && g.textOf(title1) == "Before rollback");
    sr::StationTakeover off(g, a, block, stationHash);
    off.step(now += 0.01);
    assert(g.get<uint64_t>(title1 + 8) == orig(title1) && g.get<uint64_t>(artist1 + 8) == orig(artist1));
    assert(g.get<uint64_t>(journal) == 0);
    const unsigned writes = g.songWrites;
    steps(off, now);
    off.undo(0, noSleep);
    assert(g.songWrites == writes);
  }
  {
    Game g;
    setup(g);
    double now = 100;
    sr::StationTakeover off(g, a, block, stationHash);
    off.setText("Spotify", "Legacy song", "Artist");
    steps(off, now);
    assert(!off.songLineOurs() && !g.songWrites && g.textOf(title1) == "Stock title");
    assert(g.textOf(name) == "Spotify~n~Legacy song~n~Artist");
    off.undo(0, noSleep);
    assert(!g.songWrites);
  }
}
