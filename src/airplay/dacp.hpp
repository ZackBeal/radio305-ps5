// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// DACP remote-control client for AirPlay senders (iTunes).
//
// The RAOP session captures DACP-ID and Active-Remote from the sender's
// RTSP requests. This client resolves the sender's DACP service port over
// mDNS and sends it remote commands ("nextitem", "previtem", "pause",
// "play", ...) as HTTP GETs to /ctrl-int/1/<cmd>. It is standalone: the
// caller owns the mDNS socket and the RTSP session, and hands this client
// the session identity (setSession) plus every incoming mDNS packet
// (onMdnsResponse). Queries this client wants sent are reported through
// the QueryFn callback. One worker thread runs queries and commands;
// callbacks are never invoked while holding the internal mutex, every
// blocking operation polls in 50 ms slices, and stop() joins quickly
// even in the middle of a connect or a slow response.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace sr::airplay {

struct DacpConfig {
  int connectTimeoutMs = 500;
  int ioTimeoutMs = 500;
  int queryRetryMs = 500;
  int maxQueryRetries = 4;
};

class DacpClient {
 public:
  // Ask the caller to send an mDNS query for qname about peerNet (the
  // peer IPv4 address in network byte order, as in sockaddr_in s_addr).
  using QueryFn = std::function<void(const std::string& qname, uint32_t peerNet)>;
  using ReadyFn = std::function<void(bool ready)>;
  explicit DacpClient(DacpConfig cfg = {});
  ~DacpClient();
  DacpClient(const DacpClient&) = delete;
  DacpClient& operator=(const DacpClient&) = delete;

  void setCallbacks(QueryFn onQuery, ReadyFn onReady);
  void start();
  void stop();
  // Begin (or update) the sender session. peerNet is the sender IPv4 in
  // network byte order. An invalid identity (peerNet 0, empty or
  // malformed dacpId/activeRemote) is ignored. Calling again with the
  // same peer and DACP-ID (case-insensitive) only updates the
  // Active-Remote and, when non-zero, the port override; a different
  // sender restarts resolution with a fresh query budget.
  void setSession(uint32_t peerNet, const std::string& dacpId,
                  const std::string& activeRemote, uint16_t portOverride = 0);
  void clearSession();
  // Reset the mDNS query budget when a session is active but unresolved,
  // so the worker sends a fresh query. No-op with no session or when a
  // port is already resolved. Needed because a sender may announce its
  // DACP identity before advertising the service (for example iOS only
  // advertises it by RECORD time).
  void refresh();
  // Feed one received mDNS packet. srcIpNet is the packet source IPv4 in
  // network byte order (for the spoof check against peerNet).
  void onMdnsResponse(const uint8_t* pkt, size_t len, uint32_t srcIpNet);
  // Queue one remote command. Non-blocking. Returns false when there is
  // no session or the command is not 1..32 chars of [a-z0-9_-].
  bool sendCommand(const std::string& cmd);
  bool isReady() const;
  uint16_t resolvedPort() const;

 private:
  void runWorker();
  // Wait (50 ms cv slices, bounded by timeoutMs) for a resolved port in
  // the same session generation. Returns true with the port refreshed.
  bool waitForResolvedPort(uint64_t gen, int timeoutMs, uint16_t& port,
                           std::string& activeRemote, uint32_t& peerNet);
  // Send one queued command to peerNet:port. gen is the session
  // generation the command belongs to; a refused connection clears the
  // resolved port (same generation) and, on attempt 0 only, re-queries
  // once and retries the command at most once on the fresh port.
  void executeCommand(const std::string& cmd, uint32_t peerNet, uint16_t port,
                      const std::string& activeRemote, uint64_t gen,
                      std::chrono::steady_clock::time_point enqueuedAt, int attempt);

  struct QueuedCommand {
    std::string cmd;
    std::chrono::steady_clock::time_point enqueuedAt;
  };

  DacpConfig cfg_;
  mutable std::mutex mu_;
  mutable std::mutex lifecycleMu_;
  std::condition_variable cv_;
  QueryFn onQuery_;
  ReadyFn onReady_;
  std::thread worker_;
  std::atomic<bool> stopping_{false};
  bool running_ = false;  // guarded by mu_
  bool sessionActive_ = false;
  uint32_t peerNet_ = 0;
  std::string dacpId_;
  std::string activeRemote_;
  uint16_t port_ = 0;
  bool ready_ = false;
  std::deque<QueuedCommand> queue_;
  uint64_t sessionGen_ = 0;
  int queriesSent_ = 0;
  bool hasLastQuery_ = false;
  std::chrono::steady_clock::time_point lastQuery_{};
};

}  // namespace sr::airplay
