// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Non-Spotify sources for bring-up: a 440 Hz tone and a looping WAV file. Both push
// into the pipeline exactly like a real source (partial accepts, backpressure)
// and both answer the same controls as the real sources.
#include <atomic>
#include <cstdint>
#include <string>

#include "../audio/pcm_pipeline.hpp"
#include "controllable.hpp"

namespace sr {

class ToneSource final : public Controllable {
 public:
  static constexpr uint32_t kRate = 44100;  // 44.1 kHz like most music: exercises the resampler
  void run(PcmPipeline& pipe, const std::atomic<bool>& running);
  void setPaused(bool p) override { paused_ = p; }

 private:
  std::atomic<bool> paused_{false};
};

struct WavInfo {
  uint32_t rate = 0;
  uint16_t channels = 0;
  uint64_t dataOffset = 0, dataBytes = 0;
};
// Parses a RIFF/WAVE header: PCM (or WAVE_FORMAT_EXTENSIBLE) 16-bit, 1 or 2 channels.
bool parseWav(const std::string& path, WavInfo& out, std::string& err);

class WavSource final : public Controllable {
 public:
  explicit WavSource(std::string path) : path_(std::move(path)) {}
  bool open(std::string& err) { return parseWav(path_, info_, err); }
  const WavInfo& info() const { return info_; }
  // Loops the file until `running` goes false. "next"/"prev" restart it.
  void run(PcmPipeline& pipe, const std::atomic<bool>& running);
  void next() override { restart_ = true; }
  void previous() override { restart_ = true; }
  void setPaused(bool p) override { paused_ = p; }

 private:
  std::string path_;
  WavInfo info_;
  std::atomic<bool> restart_{false}, paused_{false};
};

}  // namespace sr
