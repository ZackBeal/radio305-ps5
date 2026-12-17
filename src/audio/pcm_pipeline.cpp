// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "pcm_pipeline.hpp"

#include <algorithm>
#include <cstring>

namespace sr {

namespace {
constexpr size_t kScratchFrames = 1024;
}

PcmPipeline::PcmPipeline(uint32_t inRate, AudioFormat out, uint32_t bufferMs)
    : inRate_(inRate),
      out_(out),
      ring_(static_cast<size_t>(out.sampleRate) * bufferMs / 1000),
      resampler_(inRate, out.sampleRate),
      scratch_(kScratchFrames * 2) {
  lastPullNs_.store(Clock::now().time_since_epoch().count());
}

size_t PcmPipeline::pushInput(const uint8_t* data, size_t bytes) {
  std::lock_guard<std::mutex> l(pushMu_);
  if (resetResampler_.exchange(false)) resampler_.reset();

  const auto* in = reinterpret_cast<const int16_t*>(data);
  const size_t inFrames = bytes / (2 * sizeof(int16_t));
  size_t consumed = 0;

  if (inRate_ == out_.sampleRate) {
    consumed = ring_.write(in, inFrames);
  } else {
    while (consumed < inFrames) {
      const size_t outCap = std::min(kScratchFrames, ring_.writable());
      if (outCap == 0) break;
      size_t used = 0;
      const size_t produced =
          resampler_.process(in + consumed * 2, inFrames - consumed, scratch_.data(), outCap, &used);
      ring_.write(scratch_.data(), produced);  // always fits: outCap <= writable, single producer
      consumed += used;
      if (used == 0 && produced == 0) break;
    }
  }
  stats_.framesIn.fetch_add(consumed, std::memory_order_relaxed);
  return consumed * 2 * sizeof(int16_t);
}

void PcmPipeline::requestFlush() {
  // No producer gate: snapshot the ring's write position under pushMu_ so the
  // boundary covers every write published before this flush; the producer keeps
  // accepting audio while the consumer skips everything below the boundary.
  // A pull that was already in progress when requestFlush() was called may
  // return samples from below the new boundary: intentional, we do not promise
  // retroactive cancellation of an in-flight pull call.
  std::lock_guard<std::mutex> l(pushMu_);
  const uint64_t head = ring_.headAcquire();
  flushBoundary_.store(head, std::memory_order_release);
  resetResampler_.store(true, std::memory_order_release);
  flushGen_.fetch_add(1, std::memory_order_acq_rel);
  stats_.flushes.fetch_add(1, std::memory_order_release);
}

size_t PcmPipeline::pull(int16_t* out, size_t frames) {
  lastPullNs_.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
  // A pull already in progress when requestFlush() was called may return
  // samples from below the new boundary (intentional, no retroactive
  // cancellation). Advance the consumer-owned tail to the boundary snapshot,
  // bounded by the acquired head, so stale audio can't leak past this pull.
  const uint64_t boundary = flushBoundary_.load(std::memory_order_acquire);
  const uint64_t head = ring_.headAcquire();
  uint64_t tail = ring_.tailRelaxed();
  if (tail < boundary) {
    tail = std::min(boundary, head);
    ring_.setTailRelease(tail);
  }
  const size_t got = ring_.read(out, frames);
  if (got < frames) {
    std::memset(out + got * 2, 0, (frames - got) * 2 * sizeof(int16_t));
    stats_.underrunFrames.fetch_add(frames - got, std::memory_order_relaxed);
  }
  stats_.framesOut.fetch_add(got, std::memory_order_relaxed);
  return got;
}

size_t PcmPipeline::pullAvailable(int16_t* out, size_t maxFrames) {
  lastPullNs_.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
  // A pull already in progress when requestFlush() was called may return
  // samples from below the new boundary (intentional, no retroactive
  // cancellation). Advance the consumer-owned tail to the boundary snapshot,
  // bounded by the acquired head, so stale audio can't leak past this pull.
  const uint64_t boundary = flushBoundary_.load(std::memory_order_acquire);
  const uint64_t head = ring_.headAcquire();
  uint64_t tail = ring_.tailRelaxed();
  if (tail < boundary) {
    tail = std::min(boundary, head);
    ring_.setTailRelease(tail);
  }
  const size_t got = ring_.read(out, maxFrames);
  stats_.framesOut.fetch_add(got, std::memory_order_relaxed);
  return got;
}

int64_t PcmPipeline::msSinceLastPull() const {
  const int64_t now = Clock::now().time_since_epoch().count();
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             Clock::duration(now - lastPullNs_.load(std::memory_order_relaxed)))
      .count();
}

}  // namespace sr
