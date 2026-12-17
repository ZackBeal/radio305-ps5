// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// SoloistLink: talks to Spotify Soloist's local WebSocket API (soloist --ws ADDR:PORT)
// when Soloist runs on the same console (port/slx):
//   - follows playback_state / track_changed -> wheel label (title, artist) + cover art
//   - turns the wheel's controls into Soloist commands (skip_next, skip_prev, pause, play)
// Covers come from i.scdn.co over HTTPS when a CA bundle is readable (else plain HTTP); names
// are resolved with a tiny DNS client against `dns` (the payload sandbox has no resolver).
// Hang handling (L5-2): a silent socket is reconnected; repeated stalls after Soloist has answered
// once publish /data/soloist/hang for sr-launch. Identity (L5-15): /data/soloist/slx.id, written by sr-launch.
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "../sink/sinks.hpp"
#include "controllable.hpp"

namespace sr {

// Why a bounded WebSocket read stopped (L5-2). Only WsStallTimeout counts towards hang escalation.
enum class ReadOutcome { Ok, StoppedByRequest, WsStallTimeout, PeerClosed, IoError };

// State the cover downloads share with SoloistLink. A detached worker holds a shared_ptr to it, so
// the worker can outlive the link: the destructor clears `alive` under `mu`, and from then on no
// download touches the sinks. It sits at namespace scope so a free worker function can name it.
struct SoloistCovers {
  std::mutex mu;
  bool alive = true;
  uint32_t gen = 0;     // newest request; older downloads are dropped
  std::vector<MetadataSink*> meta;
  std::string dns, ca;  // resolver and CA bundle, copied in: a worker needs no `this`
  // L5-12: one download at a time. `inflight` is set while a worker runs; `pending` holds the newest
  // request that arrived meanwhile (an older pending one is replaced: drop-oldest).
  bool inflight = false;
  struct Pending {
    std::string url;
    uint32_t gen;
  };
  std::optional<Pending> pending;
  // Test seams (tests/soloist_link_test.cpp). Production leaves `fetch` empty and `failSpawn` false.
  std::function<std::vector<uint8_t>(const std::string& url)> fetch;
  bool failSpawn = false;  // the next spawn throws, as a failed std::thread construction does
};

class SoloistLinkTest;  // tests/soloist_link_test.cpp: drives the private helpers directly

class SoloistLink final : public Controllable {
  friend class SoloistLinkTest;

 public:
  static constexpr size_t kMaxMessage = 4u << 20;  // one WebSocket message (Soloist's states are ~10 KB)
  static constexpr double kOfflineAfterS = 45;     // unreachable this long: Offline (before: Connecting)

  SoloistLink(std::string wsHostPort, std::string dnsServer, std::string caBundle, std::vector<MetadataSink*> meta);
  ~SoloistLink() override;

  void next() override { command("skip_next"); }
  void previous() override { command("skip_prev"); }
  void setPaused(bool p) override { command(p ? "pause" : "play"); }

 private:
  // The Soloist process as sr-launch published it in slx.id (one key=value per line).
  struct SlxId {
    int pid = 0;
    std::string comm;
    long long start_sec = 0;
    long long start_usec = 0;
    bool valid = false;
  };
  static constexpr const char* kSlxIdPath = "/data/soloist/slx.id";
  static constexpr const char* kHangPath = "/data/soloist/hang";
  static constexpr unsigned kEscalateStalls = 3;  // stalls in a row (once Soloist has answered) before a hang file

  void run();
  void handle(const std::string& text);
  void command(const char* name);
  void fetchCover(std::string url);
  void setLink(SourceLink l);  // to the sinks, on change
  void waitStop(int ms);       // cancelable sleep: returns early once running_ is cleared
  // Reads slx.id; a missing, oversized or malformed file leaves slxId_ invalid (never throws).
  void readSlxId(const char* path = kSlxIdPath);
  // Writes the hang file for sr-launch. False when slx.id is invalid or the write fails.
  bool publishHangFile(const char* path = kHangPath);
  // A new WebSocket connection is up: the per-connection hang flag is cleared (run() thread).
  void startConnection();
  // A connection ended with `outcome`. Returns true when the caller must publish the hang file now.
  bool recordDisconnect(ReadOutcome outcome);
  // Pure escalation decision: enough stalls in a row, Soloist has answered at least once in this
  // process's lifetime, and no hang file yet this session.
  static bool shouldEscalate(unsigned stalls, bool hadAnyFrameEver, bool alreadyPublishedThisSession);

  std::string host_;
  uint16_t port_ = 9090;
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
  SlxId slxId_;                          // run() thread only
  std::atomic<unsigned> consecutiveStalls_{0};  // WS stalls in a row; any complete frame resets it
  std::atomic<bool> hadAnyFrameEver_{false};    // never reset; persists across reconnects
  bool hangPublishedThisSession_ = false;       // run() thread only; cleared per connection
  // Cover downloads run detached (a dead network can hold one for ~30 s, which must not hold up a
  // stop) and deliver through this shared state (SoloistCovers above). At most one runs at a time.
  std::shared_ptr<SoloistCovers> covers_ = std::make_shared<SoloistCovers>();
};

}  // namespace sr
