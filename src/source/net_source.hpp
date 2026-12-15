// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// source=net: Spotify's audio over TCP. On the console it comes from Soloist through slx's
// built-in fake libpulse (slx-ps5: port/slx/fakepulse); for tests it can come from a PC bridge
// (scripts/soloist-bridge.py).
//
// Protocol on TCP :9204, one client at a time (the sender reconnects after a drop):
//   bridge -> payload: frames [u8 type][u32 little-endian length][payload]
//     1 PCM    s16le stereo 48 kHz, any length (whole frames)
//     2 META   UTF-8 "title\nartist\nalbum\ntrackId"
//     3 COVER  JPEG/PNG bytes (the payload decodes it; the console needs no internet)
//     4 FLUSH  empty: drop buffered audio (track change, seek)
//     5 STATE  1 byte: 1 playing, 0 paused
//   payload -> bridge: text lines "next", "prev", "pause", "resume"
//
// The capture is live, so there is no backpressure: when the pipeline is full
// (pause menu, or the PC clock running slightly fast) incoming audio is dropped.
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../audio/pcm_pipeline.hpp"
#include "../sink/sinks.hpp"
#include "controllable.hpp"

namespace sr {

class NetSource final : public Controllable {
 public:
  static constexpr uint32_t kRate = 48000;
  static constexpr uint32_t kMaxFrame = 8u << 20;  // covers are < 8 MB

  NetSource(uint16_t port, std::vector<MetadataSink*> meta, std::string bindAddress = "127.0.0.1")
      : port_(port), bindAddress_(std::move(bindAddress)), meta_(std::move(meta)) {}
  // Blocks until `running` goes false.
  void run(PcmPipeline& pipe, const std::atomic<bool>& running);

  void next() override { send("next\n"); }
  void previous() override { send("prev\n"); }
  void setPaused(bool p) override { send(p ? "pause\n" : "resume\n"); }

  uint64_t droppedFrames() const { return dropped_; }
  // While a music folder is tuned, Spotify's audio is dropped (it is paused anyway).
  std::atomic<bool> muted{false};

 private:
  // Returns true if superseded by a pending connection on ls, false on EOF/error/stop.
  bool serve(int ls, int fd, PcmPipeline& pipe, const std::atomic<bool>& running);
  void handle(uint8_t type, std::vector<uint8_t>& body, PcmPipeline& pipe);
  void send(const char* line);

  uint16_t port_;
  std::string bindAddress_;
  std::vector<MetadataSink*> meta_;
  std::mutex fdMx_;
  int clientFd_ = -1;  // guarded by fdMx_
  std::atomic<uint64_t> dropped_{0};
  std::vector<uint8_t> carry_;   // a partial PCM frame split across messages
  std::vector<uint8_t> joined_;  // carry_ + the next message (reused: no allocation per message)
  uint64_t flushes_ = 0;
};

}  // namespace sr
