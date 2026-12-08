#include <cstdlib>
#include <algorithm>
#include <cmath>
// Host-only sanity tests: g++ -std=c++17 -O2 -pthread -Isrc tests/pipeline_test.cpp src/audio/pcm_pipeline.cpp
#include <cassert>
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
  assert(p.pushInput(reinterpret_cast<uint8_t*>(in.data()), 4) == 0);  // gated until consumer discards
  std::vector<int16_t> out(10 * 2);
  assert(p.pull(out.data(), 10) == 0);              // flushed -> silence
  assert(p.pushInput(reinterpret_cast<uint8_t*>(in.data()), 4) == 4);
  std::puts("backpressure/flush: ok");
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

int main() {
  ringWrapAndOrder();
  resampleRatio();
  backpressureAndFlush();
  threaded();
  leveler();
  std::puts("all tests passed");
}
