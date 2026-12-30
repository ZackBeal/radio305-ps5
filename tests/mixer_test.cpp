// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// The in-game mixer image (src/game/mixer/mixer_bin.h), executed for real on the host: loaded
// into an RWX block laid out like ours in the game (code +0, state +0x1000, float block +0x2000,
// ring +0x4000), called as a wave player's GenerateFrame with fake players, mixer tick and
// buffer pool. Checks: our frames land in the owner's buffers, the ring advances once per tick,
// a second player of the station gets silence (the idle-camera spike), other stations are left
// alone, the owner hands over when it stops, an underrun fades out then gives silence and the
// audio after it fades in, disabled = pass-through.
#include <sys/mman.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "game/mixer/mixer_bin.h"

static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

namespace {
struct St {  // = mixer.c
  uint64_t old, mixer, engine;
  uint32_t poolOff, tickOff, target, wpos, rpos, lastTick;
  float gain;
  uint32_t calls, hits, ticks, under, enabled;
  uint64_t owner;
  uint32_t ownerTick, silenced, switches;
  uint32_t jobSeq;
  uint64_t jobSrc, jobDst, jobSlot, jobTex;
  uint32_t jobLen, jobDone, jobOk, jobRefused, jobBusy;
  float lastL, lastR;
  uint32_t quiet;
};
static_assert(offsetof(St, quiet) == 0x9C && offsetof(St, owner) == 0x48 && offsetof(St, switches) == 0x58 && offsetof(St, jobSrc) == 0x60 &&
                  offsetof(St, jobBusy) == 0x90,
              "layout");

int g_origCalls = 0;
uint64_t origGenerate(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
  ++g_origCalls;
  return 7;
}

struct Player {  // the fields the mixer reads: buffer ids +0x8, sound id +0x34, channel count +0x78
  uint8_t b[0x100] = {};
  Player(uint16_t sound, uint16_t buf0, uint16_t buf1, uint16_t channels = 2) {
    std::memcpy(b + 0x8, &buf0, 2), std::memcpy(b + 0xA, &buf1, 2);
    std::memcpy(b + 0x34, &sound, 2);
    std::memcpy(b + 0x78, &channels, 2);
  }
};
}  // namespace

int main() {
  const size_t kSize = 0x14000;
  void* mem = mmap(nullptr, kSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) return std::printf("SKIP: no RWX block on this host\n"), 0;
  auto* B = static_cast<uint8_t*>(mem);
  std::memcpy(B, kMixer, sizeof kMixer);
  auto* st = reinterpret_cast<St*>(B + 0x1000);
  auto* ring = reinterpret_cast<int16_t*>(B + 0x4000);
  using Hook = uint64_t (*)(void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
  const Hook hook = reinterpret_cast<Hook>(B);

  // the game's globals: [mixer]+poolOff = buffer pool (0x400 bytes = 256 floats per id), [engine]+tickOff = tick
  static float pool[16 * 256];
  static uint8_t mixerObj[0x40], engineObj[0x40];
  uint64_t mixerG = uint64_t(mixerObj), engineG = uint64_t(engineObj);
  const uint64_t poolPtr = uint64_t(pool);
  std::memcpy(mixerObj + 0x28, &poolPtr, 8);
  uint32_t tick = 100;
  auto setTick = [&](uint32_t t) { std::memcpy(engineObj + 0x10, &t, 4); };
  setTick(tick);

  st->old = uint64_t(&origGenerate);
  st->mixer = uint64_t(&mixerG), st->engine = uint64_t(&engineG);
  st->poolOff = 0x28, st->tickOff = 0x10, st->target = 52, st->gain = 1.0f / 32768.0f, st->enabled = 1;
  // ring: frame i = (L i, R -i)
  for (int i = 0; i < 4096; ++i) ring[2 * i] = int16_t(i), ring[2 * i + 1] = int16_t(-i);
  st->wpos = 4096;

  Player a(52, 0, 1), b(52, 2, 3), other(34, 4, 5);
  auto buf = [&](int id, int i) { return pool[id * 256 + i] * 32768.0f; };
  auto fill = [&](int id, float v) { for (int i = 0; i < 256; ++i) pool[id * 256 + i] = v; };

  // 1. one player: our frames, the ring advances by one block per tick
  CHECK(hook(a.b, 0, 0, 0, 0, 0) == 7 && g_origCalls == 1);
  CHECK(buf(0, 5) == 5.0f && buf(1, 5) == -5.0f && st->rpos == 256 && st->owner == uint64_t(a.b));
  // 2. a second player of the station in the same tick (the idle camera): silence, ring untouched
  fill(2, 0.5f), fill(3, 0.5f);
  hook(b.b, 0, 0, 0, 0, 0);
  CHECK(buf(2, 5) == 0.0f && buf(3, 100) == 0.0f && st->rpos == 256 && st->silenced == 1);
  // 3. another station: left as the game made it
  fill(4, 0.25f);
  hook(other.b, 0, 0, 0, 0, 0);
  CHECK(pool[4 * 256 + 9] == 0.25f && st->hits == 2);
  // 3b. target 0xFFFF ("no sound id yet"): never matches, even a player whose id is 0xFFFF
  {
    Player none(0xFFFF, 6, 7);
    st->target = 0xFFFF;
    fill(6, 0.25f);
    const uint32_t hits = st->hits;
    hook(none.b, 0, 0, 0, 0, 0);
    CHECK(pool[6 * 256 + 9] == 0.25f && st->hits == hits);
    st->target = 52;
  }
  // 4. next tick, both again: only the owner gets the next block
  setTick(++tick);
  fill(2, 0.5f);
  hook(b.b, 0, 0, 0, 0, 0);
  hook(a.b, 0, 0, 0, 0, 0);
  CHECK(buf(0, 0) == 256.0f && buf(2, 0) == 0.0f && st->rpos == 512 && st->switches == 1);
  // 5. the owner stops (3 ticks without it): the other player takes over, the audio continues
  tick += 3, setTick(tick);
  hook(b.b, 0, 0, 0, 0, 0);
  CHECK(st->owner == uint64_t(b.b) && st->switches == 2 && buf(2, 0) == 512.0f && st->rpos == 768);
  // ...and the old owner, back now, is the second one: silence
  fill(0, 0.5f);
  hook(a.b, 0, 0, 0, 0, 0);
  CHECK(buf(0, 0) == 0.0f && st->owner == uint64_t(b.b));
  // 6. underrun: nothing consumed; the first silent block fades from the last frame (767) to 0,
  //    the next is silence, and the audio after it fades in
  setTick(++tick);
  st->wpos = st->rpos + 100;
  fill(2, 0.5f);
  hook(b.b, 0, 0, 0, 0, 0);
  CHECK(buf(2, 0) == 767.0f * 255 / 256 && buf(2, 255) == 0.0f && buf(3, 0) == -767.0f * 255 / 256);
  CHECK(buf(2, 128) < buf(2, 127) && st->under == 1 && st->rpos == 768 && st->quiet == 1);
  setTick(++tick);
  hook(b.b, 0, 0, 0, 0, 0);
  CHECK(buf(2, 0) == 0.0f && buf(2, 100) == 0.0f && st->under == 2);
  setTick(++tick);
  st->wpos = st->rpos + 512;
  hook(b.b, 0, 0, 0, 0, 0);  // frames 768.. : ramped in over the block
  CHECK(buf(2, 255) == 1023.0f && buf(2, 0) == 768.0f / 256 && st->quiet == 0 && st->rpos == 1024);
  setTick(++tick);
  hook(b.b, 0, 0, 0, 0, 0);  // and full level after it
  CHECK(buf(2, 0) == 1024.0f && st->rpos == 1280);
  // 7. disabled: the game's own output stays
  st->enabled = 0;
  setTick(++tick);
  fill(2, 0.5f);
  hook(b.b, 0, 0, 0, 0, 0);
  CHECK(pool[2 * 256 + 7] == 0.5f);
  // the original ran on every call
  CHECK(g_origCalls == int(st->calls) && st->calls == 13);

  // 8. copy jobs (the wheel icon): done in the next call, only while the texture is still the one
  st->enabled = 1;
  {
    static uint8_t src[0x10000], dst[0x10000], slot[16], tex[0x20];
    for (size_t i = 0; i < sizeof src; ++i) src[i] = uint8_t(i * 3 + 1);
    const uint64_t texA = uint64_t(tex), dstA = uint64_t(dst);
    std::memcpy(slot, &texA, 8), slot[0xC] = 1, slot[0xE] = 1;
    std::memcpy(tex + 0x18, &dstA, 8);
    st->jobSrc = uint64_t(src), st->jobDst = dstA, st->jobSlot = uint64_t(slot), st->jobTex = texA, st->jobLen = 0x10000;
    st->jobSeq = 1;
    hook(other.b, 0, 0, 0, 0, 0);  // any player's call does it
    CHECK(st->jobDone == 1 && st->jobOk == 1 && !std::memcmp(src, dst, sizeof src));
    hook(other.b, 0, 0, 0, 0, 0);  // done: not again
    CHECK(st->jobOk == 1);
    // the texture left the slot: refused, nothing copied
    std::memset(dst, 0, sizeof dst);
    slot[0xC] = 0;
    st->jobSeq = 2;
    hook(other.b, 0, 0, 0, 0, 0);
    CHECK(st->jobDone == 2 && st->jobRefused == 1 && dst[5] == 0);
    // disabled: jobs wait
    slot[0xC] = 1, st->jobSeq = 3, st->enabled = 0;
    hook(other.b, 0, 0, 0, 0, 0);
    CHECK(st->jobDone == 2);
  }

  // 9. bounds hardening: implausible channel counts are ignored (no buffer writes, no ownership)
  //    and out-of-range buffer ids skip only their channel.
  st->enabled = 1;
  st->jobDone = st->jobSeq;  // no pending copy job from section 8
  {
    const uint32_t switches = st->switches, rpos = st->rpos;
    st->owner = 0;
    setTick(++tick);
    fill(0, 0.5f), fill(8, 0.75f), fill(9, 0.75f);
    Player bad0(52, 8, 9, 0);
    CHECK(hook(bad0.b, 0, 0, 0, 0, 0) == 7);
    CHECK(st->owner == 0 && st->switches == switches && st->rpos == rpos);
    CHECK(pool[0 * 256 + 3] == 0.5f && pool[8 * 256 + 5] == 0.75f && pool[9 * 256 + 5] == 0.75f);
    for (uint16_t badN : {uint16_t(9), uint16_t(0x1234)}) {
      Player bad(52, 8, 9, badN);
      fill(0, 0.5f), fill(8, 0.75f), fill(9, 0.75f);
      CHECK(hook(bad.b, 0, 0, 0, 0, 0) == 7);
      CHECK(st->owner == 0 && st->switches == switches && st->rpos == rpos);
      CHECK(pool[0 * 256 + 3] == 0.5f && pool[8 * 256 + 5] == 0.75f && pool[9 * 256 + 5] == 0.75f);
    }
    CHECK(g_origCalls == int(st->calls));
  }
  // out-of-range buffer id (0x2000 / 0x7FFF) and 0xFFFF: channel 1 is skipped, channel 0 still plays
  for (uint16_t badId : {uint16_t(0x2000), uint16_t(0x7FFF), uint16_t(0xFFFF)}) {
    st->owner = 0;
    const uint32_t rp0 = st->rpos;
    setTick(++tick);
    st->wpos = rp0 + 512;
    Player p(52, 10, badId, 2);
    fill(10, 0.25f);
    CHECK(hook(p.b, 0, 0, 0, 0, 0) == 7);
    CHECK(st->owner == uint64_t(p.b) && st->rpos == rp0 + 256);
    CHECK(buf(10, 7) == float(rp0 + 7));
  }

  munmap(mem, kSize);
  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
