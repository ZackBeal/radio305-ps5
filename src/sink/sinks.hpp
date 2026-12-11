// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Everything game-specific lives behind these two interfaces. The Spotify
// side never knows whether audio goes into the game, a TCP socket, or /dev/null.
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../audio/pcm_pipeline.hpp"
#include "../spotify/now_playing.hpp"

namespace sr {

class PcmSink {
 public:
  virtual ~PcmSink() = default;
  virtual const char* name() const = 0;
  virtual AudioFormat format() const = 0;
  // Sink starts pulling from `pipe` (its own thread, or from a game callback).
  virtual bool start(PcmPipeline& pipe) = 0;
  virtual void stop() = 0;
  // True if the sink runs its own "station not tuned" policy; otherwise main's
  // generic off-air drain applies.
  virtual bool handlesOffAir() const { return false; }
};

class MetadataSink {
 public:
  virtual ~MetadataSink() = default;
  virtual void onNowPlaying(const NowPlaying& np) = 0;
  virtual void onPlaybackState(bool playing) { (void)playing; }
  // 128x128 RGBA (kIconBytes) album art for the current track.
  virtual void onCoverArt(const std::vector<uint8_t>& rgba) { (void)rgba; }
  // The source's connection (Soloist); sources without one never call it (= Ready).
  virtual void onLink(SourceLink link) { (void)link; }
};

// Streams raw s16le stereo over TCP at real-time pace — emulates a game that
// pulls audio. For a remote listener, set net_bind to a LAN address:
//   nc <ps5-ip> 9203 | ffplay -f s16le -ar 48000 -ch_layout stereo -nodisp -
class TcpDebugSink final : public PcmSink {
 public:
  explicit TcpDebugSink(uint16_t port = 9203, std::string bindAddress = "127.0.0.1")
      : port_(port), bindAddress_(std::move(bindAddress)) {}
  ~TcpDebugSink() override { stop(); }
  const char* name() const override { return "tcp-debug"; }
  AudioFormat format() const override { return {48000, 2}; }
  bool start(PcmPipeline& pipe) override;
  void stop() override;

 private:
  void run(PcmPipeline* pipe);
  uint16_t port_;
  std::string bindAddress_;
  int listenFd_ = -1;
  std::atomic<bool> running_{false};
  std::thread thread_;
};

// NativeSink (the game) lives in native_sink.hpp.

// System toast on track change (with sink=tcp, where there is no station to show it).
class NotificationMetadataSink final : public MetadataSink {
 public:
  void onNowPlaying(const NowPlaying& np) override;
};

}  // namespace sr
