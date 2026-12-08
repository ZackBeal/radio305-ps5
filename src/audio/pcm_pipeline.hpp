#pragma once
// Glue between the Spotify source (push, 44.1 kHz s16 stereo) and a game-side
// sink (pull, sink-defined rate). Backpressure is the whole point: when the
// game stops pulling (pause menu, loading), pushInput() returns 0 and cspot
// stops decoding instead of us dropping audio.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <vector>

#include "resampler.hpp"
#include "spsc_ring.hpp"

namespace sr {

struct AudioFormat {
  uint32_t sampleRate = 48000;
  uint32_t channels = 2;  // interleaved s16 only, for now
};

struct PipelineStats {
  std::atomic<uint64_t> framesIn{0};
  std::atomic<uint64_t> framesOut{0};
  std::atomic<uint64_t> underrunFrames{0};
  std::atomic<uint64_t> flushes{0};
};

class PcmPipeline {
 public:
  PcmPipeline(uint32_t inRate, AudioFormat out, uint32_t bufferMs = 750);

  // ---- producer side (cspot data callback thread) ----
  // Returns BYTES of input consumed; cspot re-offers the remainder later.
  size_t pushInput(const uint8_t* data, size_t bytes);

  // Any thread. Drop everything buffered (seek / skip / new context).
  // Producer refuses input until the consumer has performed the discard, so
  // stale audio can't leak past a flush.
  void requestFlush();

  // ---- consumer side (sink thread) ----
  // Fills exactly `frames` frames; zero-pads on underrun.
  // Returns frames that came from real audio.
  size_t pull(int16_t* out, size_t frames);
  // Like pull() but never pads: returns only real frames (up to maxFrames).
  // For sinks that queue into their own buffer (the VI-Patch game ring).
  size_t pullAvailable(int16_t* out, size_t maxFrames);

  // Bumped on every requestFlush(); sinks with their own downstream buffer
  // compare it to know when to drop that buffer too.
  uint64_t flushGeneration() const { return stats_.flushes.load(std::memory_order_acquire); }

  // ms since the sink last pulled; used by the off-air drain policy.
  int64_t msSinceLastPull() const;

  const AudioFormat& outFormat() const { return out_; }
  size_t bufferedFrames() const { return ring_.readable(); }
  const PipelineStats& stats() const { return stats_; }

 private:
  using Clock = std::chrono::steady_clock;

  const uint32_t inRate_;
  const AudioFormat out_;
  SpscFrameRing<int16_t, 2> ring_;
  LinearResampler resampler_;          // producer-owned
  std::vector<int16_t> scratch_;       // producer-owned
  std::atomic<bool> flushPending_{false};
  std::atomic<bool> resetResampler_{false};
  std::atomic<int64_t> lastPullNs_{0};
  PipelineStats stats_;
};

}  // namespace sr
