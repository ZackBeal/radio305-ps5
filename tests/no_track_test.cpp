// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// NoTrackHook on the host, executed for real: a fake "current track" function with the game's
// first 8 bytes and our stub share one RWX page; GameMemory maps straight onto local memory.
#include <sys/mman.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "game/game_memory.hpp"
#include "game/no_track.hpp"

namespace {
int g_fail = 0;
#define CHECK(c)                                                    \
  do {                                                              \
    if (!(c)) std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c), ++g_fail; \
  } while (0)

class LocalMemory final : public sr::GameMemory {
 public:
  bool attach() override { return true; }
  bool attached() const override { return true; }
  bool read(uint64_t va, void* d, size_t n) override { return std::memcpy(d, reinterpret_cast<void*>(va), n), true; }
  bool write(uint64_t va, const void* s, size_t n) override {
    ++writes;
    return std::memcpy(reinterpret_cast<void*>(va), s, n), true;
  }
  int writes = 0;
};

// push rbp; mov rbp,rsp; push r14; push rbx; mov rax,rdi; pop rbx; pop r14; pop rbp; ret
// (bytes 0..7 equal the game's; it returns its argument, so "a track" = the station itself)
const uint8_t kFake[] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x56, 0x53, 0x48, 0x89, 0xF8, 0x5B, 0x41, 0x5E, 0x5D, 0xC3};
using Fn = uint64_t (*)(uint64_t);
}  // namespace

int main() {
  void* page = mmap(nullptr, 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (page == MAP_FAILED) return std::printf("SKIP: no RWX page on this host\n"), 0;
  auto* p = static_cast<uint8_t*>(page);
  std::memcpy(p, kFake, sizeof kFake);
  const uint64_t fn = uint64_t(p), stub = uint64_t(p + 0x1000);
  const Fn call = reinterpret_cast<Fn>(p);
  LocalMemory mem;
  sr::NoTrackHook h(mem, fn, stub);

  CHECK(h.entry() == sr::NoTrackHook::Entry::Original);
  CHECK(call(0x1111) == 0x1111);

  std::string why;
  CHECK(h.install({0x2222, 0x3333}, &why));
  CHECK(h.entry() == sr::NoTrackHook::Entry::Ours);
  CHECK(call(0x1111) == 0x1111);  // not ours: the game's function runs
  CHECK(call(0x2222) == 0);       // ours: no track
  CHECK(call(0x3333) == 0);
  sr::NoTrackHook::Stats s;
  CHECK(h.stats(s) && s.calls == 3 && s.nulls == 2 && s.count == 2);

  CHECK(h.setStations({0x1111}));
  CHECK(call(0x1111) == 0 && call(0x2222) == 0x2222);
  CHECK(h.install({0x4444}, &why));  // again while installed: only the table, counters kept
  CHECK(h.stats(s) && s.calls == 5 && s.count == 1);
  CHECK(call(0x4444) == 0 && call(0x1111) == 0x1111);
  CHECK(h.setStations({}) && call(0x4444) == 0x4444);

  CHECK(h.remove(&why));
  CHECK(h.entry() == sr::NoTrackHook::Entry::Original && !std::memcmp(p, kFake, sizeof kFake));
  CHECK(call(0x4444) == 0x4444);
  CHECK(h.remove());  // nothing to do

  // someone else's hook at the entry: nothing is written, not even the stub
  p[0] = 0xE9;
  const int before = mem.writes;
  CHECK(!h.install({0x2222}, &why) && h.entry() == sr::NoTrackHook::Entry::Foreign && mem.writes == before);
  CHECK(!h.remove(&why) && p[0] == 0xE9);
  p[0] = 0x55;

  // our jump at the entry but a foreign stub there: refused
  CHECK(h.install({0x2222}));
  p[0x1000] ^= 0xFF;
  CHECK(!h.install({0x2222}, &why));
  p[0x1000] ^= 0xFF;
  CHECK(h.remove());

  // out of rel32 reach
  sr::NoTrackHook far(mem, fn, fn + (1ull << 33));
  uint8_t e[8];
  CHECK(!far.entryBytes(e) && !far.install({1}));

  munmap(page, 0x2000);
  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
