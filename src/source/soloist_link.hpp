// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// SoloistLink: talks to Spotify Soloist's local WebSocket API (soloist --ws ADDR:PORT)
// when Soloist runs on the same console (port/slx):
//   - follows playback_state / track_changed -> wheel label (title, artist) + cover art
//   - turns the wheel's controls into Soloist commands (skip_next, skip_prev, pause, play)
// Covers come from i.scdn.co over HTTPS when a CA bundle is readable (else plain HTTP); names
// are resolved with a tiny DNS client against `dns` (the payload sandbox has no resolver).
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../sink/sinks.hpp"
#include "controllable.hpp"

namespace sr {

class SoloistLink final : public Controllable {
 public:
  static constexpr size_t kMaxMessage = 4u << 20;  // one WebSocket message (Soloist's states are ~10 KB)
  static constexpr double kOfflineAfterS = 45;     // unreachable this long: Offline (before: Connecting)

  SoloistLink(std::string wsHostPort, std::string dnsServer, std::string caBundle, std::vector<MetadataSink*> meta);
  ~SoloistLink() override;

  void next() override { command("skip_next"); }
  void previous() override { command("skip_prev"); }
  void setPaused(bool p) override { command(p ? "pause" : "play"); }

 private:
  void run();
  void handle(const std::string& text);
  void command(const char* name);
  void fetchCover(std::string url);
  void setLink(SourceLink l);  // to the sinks, on change
  void waitStop(int ms);       // cancelable sleep: returns early once running_ is cleared

  std::string host_;
  uint16_t port_ = 9090;
  std::string dns_, ca_;
  std::vector<MetadataSink*> meta_;
  std::thread thread_;
  std::atomic<bool> running_{true};
  std::mutex stopMu_;
  std::condition_variable stopCv_;  // wakes the reconnect/backoff waits on stop
  int backoffMs_ = 2000;            // capped exponential reconnect delay
  std::mutex wsMx_;
  int fd_ = -1;  // guarded by wsMx_ for writes
  std::string lastKey_, lastStatus_, lastCover_;
  SourceLink link_ = SourceLink::Ready;  // run() thread; starts at Connecting
  // Cover downloads run detached (a dead network can hold one for ~30 s, which must not hold up a
  // stop), so what they deliver to lives here: the destructor clears `alive` under the lock, after
  // which no download touches the sinks.
  struct Covers {
    std::mutex mu;
    bool alive = true;
    uint32_t gen = 0;  // newest request; older downloads are dropped
    std::vector<MetadataSink*> meta;
  };
  std::shared_ptr<Covers> covers_ = std::make_shared<Covers>();
};

}  // namespace sr
