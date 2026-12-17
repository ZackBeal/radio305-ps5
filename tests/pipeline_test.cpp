// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Host-only sanity tests: g++ -std=c++17 -O2 -pthread -Isrc tests/pipeline_test.cpp src/audio/pcm_pipeline.cpp
// The checks are assert()s, several with the work inside them: keep them in every build type
// (a Release build defines NDEBUG, which used to compile the whole test away).
#undef NDEBUG
#include <cassert>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>

#include "audio/leveler.hpp"
#include "audio/pcm_pipeline.hpp"

using namespace sr;

static void ringWrapAndOrder() {
  SpscFrameRing<int16_t, 2> r(8);
  std::vector<int16_t> in(2 * 6), out(2 * 6);
  int16_t v = 0;
  for (int round = 0; round < 100; ++round) {
    for (auto& s : in) s = v++;
    assert(r.write(in.data(), 6) == 6);
    assert(r.write(in.data(), 6) == 2);  // only 2 frames left (cap 8)
    assert(r.read(out.data(), 6) == 6);
    for (size_t i = 0; i < out.size(); ++i) assert(out[i] == in[i]);
    r.discard(2);
    assert(r.readable() == 0);
  }
  std::puts("ring: ok");
}

static void resampleRatio() {
  PcmPipeline p(44100, {48000, 2}, 2000);
  std::vector<int16_t> in(44100 * 2, 1000);
  size_t consumed = p.pushInput(reinterpret_cast<uint8_t*>(in.data()), in.size() * 2);
  assert(consumed == in.size() * 2);
  const size_t buffered = p.bufferedFrames();
  assert(buffered > 47990 && buffered <= 48000);
  std::vector<int16_t> out(buffered * 2);
  assert(p.pull(out.data(), buffered) == buffered);
  for (auto s : out) assert(s == 1000);
  std::printf("resample: 44100 -> %zu frames ok\n", buffered);
}

static void backpressureAndFlush() {
  PcmPipeline p(48000, {48000, 2}, 100);  // ~4800 frames -> 8192 pow2
  std::vector<int16_t> in(20000 * 2, 7);
  size_t took = p.pushInput(reinterpret_cast<uint8_t*>(in.data()), in.size() * 2);
  assert(took < in.size() * 2);                     // ring full -> partial
  assert(p.pushInput(reinterpret_cast<uint8_t*>(in.data()), 4) == 0);
  p.requestFlush();
  assert(p.pushInput(reinterpret_cast<uint8_t*>(in.data()), 4) == 0);  // ring still full, not gated
  std::vector<int16_t> out(10 * 2);
  assert(p.pull(out.data(), 10) == 0);              // flushed -> silence
  assert(p.pushInput(reinterpret_cast<uint8_t*>(in.data()), 4) == 4);
  std::puts("backpressure/flush: ok");
}

// Regression: requestFlush() on an empty ring must not gate the producer, so a
// consumer that only pulls when bufferedFrames() > 0 (the natural pullAvailable
// pattern) keeps receiving new audio after a flush (flush-on-empty no starvation).
static void flushOnEmptyNoStarvation() {
  PcmPipeline p(48000, {48000, 2}, 750);
  std::vector<int16_t> chunk(480 * 2, 1234), out(480 * 2);
  auto gatedTick = [&]() {
    return p.bufferedFrames() ? p.pullAvailable(out.data(), 480) : size_t(0);
  };
  assert(p.pushInput(reinterpret_cast<uint8_t*>(chunk.data()), chunk.size() * 2) == chunk.size() * 2);
  assert(gatedTick() == 480 && p.bufferedFrames() == 0);

  p.requestFlush();  // flush on empty ring
  assert(p.pushInput(reinterpret_cast<uint8_t*>(chunk.data()), chunk.size() * 2) == chunk.size() * 2);
  assert(gatedTick() == 480);  // no starvation

  p.requestFlush();  // re-flush
  assert(p.pushInput(reinterpret_cast<uint8_t*>(chunk.data()), chunk.size() * 2) == chunk.size() * 2);
  assert(gatedTick() == 480);
  std::puts("flush-on-empty: no starvation (fixed)");
}

// A flush discards buffered pre-flush audio: pulls skip everything below the
// snapshotted boundary, while fresh pushes after the flush are delivered.
static void flushDiscardsPreFlush() {
  PcmPipeline p(48000, {48000, 2}, 750);
  std::vector<int16_t> stale(480 * 2, 1234), fresh(480 * 2, 5678), out(480 * 2);
  for (int i = 0; i < 2; ++i)
    assert(p.pushInput(reinterpret_cast<uint8_t*>(stale.data()), stale.size() * 2) == stale.size() * 2);
  p.requestFlush();
  assert(p.pull(out.data(), 480) == 0);  // no stale frames, pull pads silence
  for (auto s : out) assert(s == 0);
  assert(p.pullAvailable(out.data(), 480) == 0);  // boundary already consumed
  assert(p.pushInput(reinterpret_cast<uint8_t*>(fresh.data()), fresh.size() * 2) == fresh.size() * 2);
  assert(p.pull(out.data(), 480) == 480);
  for (auto s : out) assert(s == 5678);
  std::puts("flush discards pre-flush frames: ok");
}

// Both pull paths (pull and pullAvailable) skip pre-flush frames identically.
static void bothPullPaths() {
  std::vector<int16_t> stale(480 * 2, 1234), fresh(480 * 2, 5678), out(480 * 2);
  auto prime = [&](PcmPipeline& p) {
    for (int i = 0; i < 3; ++i)
      assert(p.pushInput(reinterpret_cast<uint8_t*>(stale.data()), stale.size() * 2) == stale.size() * 2);
    p.requestFlush();
    assert(p.pushInput(reinterpret_cast<uint8_t*>(fresh.data()), fresh.size() * 2) == fresh.size() * 2);
  };
  PcmPipeline a(48000, {48000, 2}, 750), b(48000, {48000, 2}, 750);
  prime(a);
  assert(a.pull(out.data(), 480) == 480);
  for (auto s : out) assert(s == 5678);
  prime(b);
  assert(b.pullAvailable(out.data(), 480) == 480);
  for (auto s : out) assert(s == 5678);
  std::puts("both pull paths skip pre-flush frames: ok");
}

// Concurrent producer / consumer / flusher: a pull that completes with no flush
// in flight must never return a frame whose sequence precedes the latest flush
// boundary it observed. Ordinary full-ring drops (a chunk retried until accepted,
// or frames left unpushed at stop) simply never appear in the output and do not
// violate the invariant. An in-flight pull overlapping a flush is skipped here
// because it may legitimately return pre-flush samples.
static void concurrentFlushAndPush() {
  PcmPipeline p(48000, {48000, 2}, 250);  // 12000 -> 16384 frames
  constexpr size_t kChunkFrames = 256;
  constexpr size_t kPullFrames = 256;
  constexpr uint64_t kMaxGens = 256;
  std::atomic<bool> running{true};
  std::atomic<uint16_t> completedChunks{0};
  std::atomic<uint16_t> floorByGen[kMaxGens];
  for (auto& f : floorByGen) f.store(0, std::memory_order_relaxed);

  std::thread producer([&] {
    std::vector<int16_t> chunk(kChunkFrames * 2);
    uint16_t seq = 0;
    while (running.load(std::memory_order_relaxed) && seq < 30000) {
      for (size_t i = 0; i < kChunkFrames; ++i)
        chunk[2 * i] = chunk[2 * i + 1] = static_cast<int16_t>(seq);
      size_t off = 0, bytes = chunk.size() * 2;
      while (off < bytes && running.load(std::memory_order_relaxed)) {
        const size_t took = p.pushInput(reinterpret_cast<uint8_t*>(chunk.data()) + off, bytes - off);
        if (!took) {
          std::this_thread::yield();
          continue;
        }
        off += took;
      }
      if (off == bytes) completedChunks.store(static_cast<uint16_t>(seq + 1), std::memory_order_release);
      ++seq;
      std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
  });

  std::thread flusher([&] {
    uint64_t gen = 0;
    while (running.load(std::memory_order_relaxed)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      if (!running.load(std::memory_order_relaxed)) break;
      const uint16_t floor = completedChunks.load(std::memory_order_acquire);
      ++gen;
      if (gen < kMaxGens) floorByGen[gen].store(floor, std::memory_order_release);
      p.requestFlush();
    }
  });

  struct Rec {
    uint16_t seq;
    uint16_t floor;
  };
  std::vector<Rec> recs;
  std::thread consumer([&] {
    std::vector<int16_t> out(kPullFrames * 2);
    while (running.load(std::memory_order_relaxed)) {
      const uint64_t genBefore = p.flushGeneration();
      const size_t n = p.pullAvailable(out.data(), kPullFrames);
      const uint64_t genAfter = p.flushGeneration();
      if (genBefore == genAfter) {
        const uint16_t floor =
            genBefore < kMaxGens ? floorByGen[genBefore].load(std::memory_order_acquire) : 0;
        for (size_t i = 0; i < n; ++i)
          recs.push_back({static_cast<uint16_t>(out[2 * i]), floor});
      }
      std::this_thread::yield();
    }
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  running.store(false, std::memory_order_relaxed);
  producer.join();
  flusher.join();
  consumer.join();

  assert(!recs.empty());
  assert(p.flushGeneration() > 0);
  for (const auto& r : recs) assert(r.seq >= r.floor);
  std::printf("concurrent flush/push: %zu frames checked, %llu flushes ok\n", recs.size(),
              static_cast<unsigned long long>(p.flushGeneration()));
}

static void threaded() {
  PcmPipeline p(44100, {48000, 2}, 200);
  constexpr size_t kFrames = 44100 * 5;
  std::thread prod([&] {
    std::vector<int16_t> chunk(512 * 2);
    size_t sent = 0;
    while (sent < kFrames) {
      for (size_t i = 0; i < 512; ++i) chunk[2 * i] = chunk[2 * i + 1] = int16_t((sent + i) & 0x3fff);
      size_t off = 0, bytes = chunk.size() * 2;
      while (off < bytes) {
        off += p.pushInput(reinterpret_cast<uint8_t*>(chunk.data()) + off, bytes - off);
        std::this_thread::yield();
      }
      sent += 512;
    }
  });
  std::vector<int16_t> out(480 * 2);
  size_t got = 0;
  while (got < 48000 * 5 - 1000) got += p.pull(out.data(), 480);
  prod.join();
  std::printf("threaded: pulled %zu frames ok\n", got);
}

static void leveler() {
  sr::Leveler lv;
  lv.setBoostDb(6.0f);
  // Quiet sine: boosted by ~2x, no limiting.
  std::vector<int16_t> q(48000 * 2);
  for (size_t i = 0; i < 48000; ++i) q[2 * i] = q[2 * i + 1] = int16_t(5000 * std::sin(i * 0.05));
  lv.process(q.data(), 48000);
  int pk = 0;
  for (auto v : q) pk = std::max(pk, std::abs(int(v)));
  assert(pk > 9500 && pk < 10100);
  // Full-scale sine: limited under the ceiling, never clips, still loud.
  std::vector<int16_t> l(48000 * 2);
  for (size_t i = 0; i < 48000; ++i) l[2 * i] = l[2 * i + 1] = int16_t(32000 * std::sin(i * 0.05));
  lv.process(l.data(), 48000);
  pk = 0;
  for (auto v : l) pk = std::max(pk, std::abs(int(v)));
  assert(pk <= 30001 && pk > 29000);
  assert(lv.limiterGain() < 0.6f);
  std::printf("leveler: quiet peak x2, loud peak %d (limited) ok\n", pk);
}

// Two sources pushing at once (Spotify's net thread and the file player around an input switch):
// every frame arrives whole (L and R from the same source) and none is lost or duplicated.
static void twoProducers() {
  PcmPipeline p(48000, {48000, 2}, 50);
  constexpr size_t kPer = 200000;
  std::atomic<bool> done[2] = {{false}, {false}};
  auto produce = [&](int id) {
    std::vector<int16_t> chunk(2 * 97);
    for (size_t i = 0; i < chunk.size(); i += 2) chunk[i] = chunk[i + 1] = int16_t(id + 1);
    size_t left = kPer;
    while (left) {
      const size_t n = std::min<size_t>(left, 97);
      const size_t took = p.pushInput(reinterpret_cast<const uint8_t*>(chunk.data()), n * 4) / 4;
      left -= took;
      if (!took) std::this_thread::yield();
    }
    done[id] = true;
  };
  std::thread a(produce, 0), b(produce, 1);
  size_t got[3] = {}, torn = 0;
  std::vector<int16_t> out(2 * 256);
  while (!(done[0] && done[1]) || p.bufferedFrames()) {
    const size_t n = p.pullAvailable(out.data(), 256);
    for (size_t i = 0; i < n; ++i) {
      if (out[2 * i] != out[2 * i + 1] || out[2 * i] < 1 || out[2 * i] > 2) ++torn;
      else ++got[out[2 * i]];
    }
  }
  a.join(), b.join();
  assert(torn == 0 && got[1] == kPer && got[2] == kPer);
  std::puts("two producers: ok");
}

int main() {
  ringWrapAndOrder();
  twoProducers();
  resampleRatio();
  backpressureAndFlush();
  flushOnEmptyNoStarvation();
  flushDiscardsPreFlush();
  bothPullPaths();
  concurrentFlushAndPush();
  threaded();
  leveler();
  std::puts("all tests passed");
}
