// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// StationIcon against a fake game: the radio manager's UI table, the icon index (buckets,
// counts, pages), the asset row, the streaming slots, a streamed icon texture and its 64 KB of
// pixels, our block. Checked: nothing while the icon isn't streamed in, the original saved into
// the block before the first write, our picture written, a reload by the game written over
// again, back to the station's own icon, a picture while streamed out, a payload restart restoring
// from the block, anything but a 256x256 icon left alone.
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#include "game/game_memory.hpp"
#include "game/station_icon.hpp"

using namespace sr;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

namespace {
// Memory in regions; an access outside them fails (as an unmapped address would).
class Regions final : public GameMemory {
 public:
  bool attach() override { return true; }
  bool attached() const override { return true; }
  void add(uint64_t base, size_t n) { r_[base].assign(n, 0); }
  uint8_t* at(uint64_t va, size_t n) {
    auto it = r_.upper_bound(va);
    if (it == r_.begin()) return nullptr;
    --it;
    if (va < it->first || va + n > it->first + it->second.size()) return nullptr;
    return it->second.data() + (va - it->first);
  }
  bool read(uint64_t va, void* d, size_t n) override {
    uint8_t* p = at(va, n);
    return p && (std::memcpy(d, p, n), true);
  }
  bool write(uint64_t va, const void* s, size_t n) override {
    uint8_t* p = at(va, n);
    if (p) std::memcpy(p, s, n), ++writes;
    return p != nullptr;
  }
  template <class T> void put(uint64_t va, T v) { std::memcpy(at(va, sizeof v), &v, sizeof v); }
  int writes = 0;

 private:
  std::map<uint64_t, std::vector<uint8_t>> r_;
};

constexpr uint32_t HASH = 0xFD094486u;
constexpr uint64_t MGRG = 0x1000, MGR = 0x10000, UI = 0x20000, BUCKETS = 0x30000, COUNTS = 0x40000, PAGES = 0x50000;
constexpr uint64_t PAGE = 0x60000, ROWS = 0x70000, SLOTSG = 0x2000, SLOTS = 0x80000, TEX = 0x90000, PX = 0x100000;
constexpr uint64_t BLOCK = 0x200000, VT = 0xA398C50;
constexpr uint64_t KEY = 0x718DC4E912037335ull;
constexpr uint16_t SLOT = 2936;
static const char* ORIGFILE = "station_icon_test_orig.bin";

StationIcon::Addrs addrs() { return {MGRG, 0x8, 0x10, BUCKETS, COUNTS, PAGES, SLOTSG, VT}; }

void setup(Regions& g, uint16_t tiles = 16) {
  for (uint64_t b : {MGRG, SLOTSG}) g.add(b, 8);
  for (uint64_t b : {MGR, UI, BUCKETS, COUNTS, PAGES, PAGE, ROWS, TEX}) g.add(b, 0x10000);
  g.add(SLOTS, 0x10000 * 2), g.add(PX, StationIcon::kBytes), g.add(BLOCK, 0x40000);
  g.put<uint64_t>(MGRG, MGR);
  g.put<uint64_t>(MGR + 0x8, UI);
  g.put<uint16_t>(MGR + 0x10, 3);
  g.put<uint32_t>(UI + 0x18 * 2, HASH);  // entry 2 is ours
  g.put<uint64_t>(UI + 0x18 * 2 + 8, KEY);
  // index: bucket (key & 0xFFF) holds 2 entries; the second matches: low 41 bits = key >> 23,
  // page 3 (bits 41..48), row offset 5 (bits 49..63) * 8
  g.put<uint64_t>(BUCKETS + (KEY & 0xFFF) * 8, BUCKETS + 0x8000);
  g.put<uint16_t>(COUNTS + (KEY & 0xFFF) * 2, 2);
  g.put<uint64_t>(BUCKETS + 0x8000, 0x1234);
  g.put<uint64_t>(BUCKETS + 0x8008, (KEY >> 23) | (3ull << 41) | (5ull << 49));
  g.put<uint64_t>(PAGES + 3 * 8, PAGE);
  g.put<uint64_t>(PAGE, ROWS);
  g.put<uint16_t>(ROWS + 5 * 8 + 6, SLOT);
  g.put<uint64_t>(SLOTSG, SLOTS);
  g.put<uint64_t>(TEX, VT);
  g.put<uint32_t>(TEX + 0x8, 0x1000);
  g.put<uint16_t>(TEX + 0xC, tiles);
  g.put<uint64_t>(TEX + 0x18, PX);
  g.put<uint32_t>(TEX + 0x54, tiles * 0x1000u);
  for (size_t i = 0; i < StationIcon::kBytes; ++i) g.at(PX + i, 1)[0] = uint8_t(i * 7 + 1);  // the game's icon
}
void streamIn(Regions& g, bool in) {
  const uint64_t s = SLOTS + (uint64_t(SLOT) << 4);
  g.put<uint64_t>(s, in ? TEX : 0);
  g.put<uint8_t>(s + 0xC, in), g.put<uint8_t>(s + 0xE, in);
}
std::vector<uint8_t> pixels(Regions& g) { return {g.at(PX, StationIcon::kBytes), g.at(PX, 1) + StationIcon::kBytes}; }
void run(StationIcon& ic, double& t, double secs, bool fast = true) {
  for (double end = t + secs; t < end; t += 0.01) ic.step(t, fast);
}
// Our mixer's copy job (mixer.c), as the game would run it between two of our steps.
constexpr uint64_t JOB = 0x300000;
void mixerCall(Regions& g) {
  auto u32 = [&](uint32_t o) { uint32_t v; std::memcpy(&v, g.at(JOB + o, 4), 4); return v; };
  auto u64 = [&](uint64_t va) { uint64_t v = 0; g.read(va, &v, 8); return v; };
  const uint32_t seq = u32(0x5C);
  if (seq == u32(0x84)) return;
  const uint64_t src = u64(JOB + 0x60), dst = u64(JOB + 0x68), slot = u64(JOB + 0x70), tex = u64(JOB + 0x78);
  const uint32_t len = u32(0x80);
  uint8_t use[3] = {};
  g.read(slot + 0xC, use, 3);
  if (u64(slot) == tex && use[0] && use[2] && u64(tex + 0x18) == dst && len == StationIcon::kBytes)
    std::memcpy(g.at(dst, len), g.at(src, len), len), g.put<uint32_t>(JOB + 0x88, u32(0x88) + 1);
  else
    g.put<uint32_t>(JOB + 0x8C, u32(0x8C) + 1);
  g.put<uint32_t>(JOB + 0x84, seq);
}
void runMixer(StationIcon& ic, Regions& g, double& t, double secs) {
  for (double end = t + secs; t < end; t += 0.01) ic.step(t, true), mixerCall(g);
}
}  // namespace

int main() {
  const auto P = std::make_shared<const std::vector<uint8_t>>(StationIcon::kBytes, uint8_t(0xAB));
  const auto P2 = std::make_shared<const std::vector<uint8_t>>(StationIcon::kBytes, uint8_t(0xCD));
  double t = 10;
  Regions g;
  setup(g);
  const std::vector<uint8_t> orig = pixels(g);
  {
    StationIcon ic(g, addrs(), BLOCK, HASH, ORIGFILE);
    ic.setPicture(P);
    run(ic, t, 1);  // not streamed in: nothing written to the pixels
    CHECK(pixels(g) == orig);
    streamIn(g, true);
    run(ic, t, 1);
    // the original went into the block first, then ours into the texture
    CHECK(pixels(g) == *P && ic.written() == 1);
    // the game reloads its icon: written again within the next check
    std::memcpy(g.at(PX, StationIcon::kBytes), orig.data(), orig.size());
    run(ic, t, 0.5);
    CHECK(pixels(g) == *P && ic.written() == 2);
    // in place, nothing changes: no writes
    const int w = g.writes;
    run(ic, t, 2);
    CHECK(g.writes == w);
    // a new picture while the icon is streamed out: nothing written until it's back
    streamIn(g, false);
    ic.setPicture(P2);
    run(ic, t, 1);
    CHECK(pixels(g) == *P);
    streamIn(g, true);  // back: written whole
    run(ic, t, 1);
    CHECK(pixels(g) == *P2);
    // back to the station's own icon
    ic.setPicture(nullptr);
    run(ic, t, 1);
    CHECK(pixels(g) == orig);
    ic.setPicture(P);
    run(ic, t, 1);
    CHECK(pixels(g) == *P);
  }
  {  // the payload restarts: the next run takes the original from the block, and restore() puts it back
    StationIcon ic(g, addrs(), BLOCK, HASH, ORIGFILE);
    ic.setPicture(P2);
    run(ic, t, 1);
    CHECK(pixels(g) == *P2);
    ic.restore();
    CHECK(pixels(g) == orig);
  }
  {  // the fast path: staged in our block, copied by our mixer in the game; no mixer = direct write
    Regions h;
    setup(h);
    h.add(JOB, 0x100);
    streamIn(h, true);
    const std::vector<uint8_t> o = pixels(h);
    StationIcon::Addrs a = addrs();
    a.job = JOB;
    StationIcon ic(h, a, BLOCK, HASH, "");
    ic.setPicture(P);
    runMixer(ic, h, t, 1);
    uint32_t ok = 0;
    h.read(JOB + 0x88, &ok, 4);
    CHECK(pixels(h) == *P && ok == 1 && !std::memcmp(h.at(BLOCK + StationIcon::kOffStaging, StationIcon::kBytes), P->data(), P->size()));
    // the game reloads its icon: copied again (the staging buffer already holds it)
    std::memcpy(h.at(PX, StationIcon::kBytes), o.data(), o.size());
    runMixer(ic, h, t, 0.5);
    h.read(JOB + 0x88, &ok, 4);
    CHECK(pixels(h) == *P && ok == 2);
    // no mixer calls (no radio playing): written directly after 0.5 s
    ic.setPicture(P2);
    run(ic, t, 1);
    CHECK(pixels(h) == *P2);
    // the texture changes between the post and the copy: refused, then done on the next look
    ic.setPicture(P);
    run(ic, t, 0.15);  // staged + posted, not copied yet
    const uint64_t s = SLOTS + (uint64_t(SLOT) << 4);
    h.put<uint8_t>(s + 0xC, 0);
    mixerCall(h);
    uint32_t ref = 0;
    h.read(JOB + 0x8C, &ref, 4);
    CHECK(ref == 1 && pixels(h) == *P2);
    h.put<uint8_t>(s + 0xC, 1);
    runMixer(ic, h, t, 1);
    CHECK(pixels(h) == *P);
  }
  std::remove(ORIGFILE);
  {  // not a 256x256 icon: left alone
    Regions h;
    setup(h, 8);
    streamIn(h, true);
    const std::vector<uint8_t> o = pixels(h);
    StationIcon ic(h, addrs(), BLOCK, HASH, "");
    ic.setPicture(P);
    run(ic, t, 1);
    CHECK(pixels(h) == o && ic.written() == 0);
  }
  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
