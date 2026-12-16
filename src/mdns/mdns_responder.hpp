// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Socket-owning mDNS responder (RFC 6762): binds the multicast UDP port,
// joins the multicast group, sends a gratuitous announce on start and
// periodically, answers matching queries, and sends a byebye (TTL=0)
// packet on stop. Packet bytes come from mdns.hpp.
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "mdns.hpp"

namespace sr::mdns {

// Invoked (on the responder thread, with no lock held) for each incoming
// response packet (QR bit set). srcIpNet is the sender IPv4 address in
// network byte order, as in sockaddr_in.sin_addr.s_addr.
using ResponseFn = std::function<void(const uint8_t* pkt, size_t len, uint32_t srcIpNet)>;

class MdnsResponder {
 public:
  struct Config {
    Service service;
    uint16_t mdnsPort = 5353;  // 0 lets the OS pick an ephemeral port (tests)
    std::string mcastAddr = "224.0.0.251";
    bool joinMulticast = true;
    int announceIntervalMs = 60000;  // <= 0 disables periodic re-announce
  };

  MdnsResponder() = default;
  ~MdnsResponder();

  MdnsResponder(const MdnsResponder&) = delete;
  MdnsResponder& operator=(const MdnsResponder&) = delete;

  // Creates the UDP socket, binds INADDR_ANY:cfg.mdnsPort, sets reuse,
  // multicast TTL/loop, and (when cfg.joinMulticast) group membership,
  // then starts the responder thread. Multicast setup failures are logged
  // and non-fatal (the socket can still answer unicast queries).
  // Returns false only if socket/bind/thread creation fails.
  bool start(const Config& cfg);

  // Sets the stopping flag, joins the thread (poll timeout is 100 ms, so
  // this returns well within 250 ms), sends one byebye packet, and closes
  // the socket. Safe to call when not running, and more than once. Called
  // from the responder thread itself, it only sets the stopping flag and
  // returns; a later external stop() joins the thread and closes the socket.
  void stop();

  bool running() const { return running_.load(); }
  uint16_t boundPort() const { return boundPort_.load(); }

  // Install (or clear, with nullptr) the callback invoked for incoming
  // response packets. Thread-safe; the callback is copied under cbMu_
  // and invoked outside the lock.
  void setResponseCallback(ResponseFn cb);

  // Send a raw packet (for example a buildQuery query) on the responder
  // socket. Thread-safe against stop()/close() via fdMu_. The target
  // port is `port` when non-zero, else the configured mDNS port (or the
  // bound ephemeral port, or 5353). With unicastIpNet == 0 the packet
  // goes to 224.0.0.251, else to that address (network byte order).
  // Returns false if the packet is empty, the socket is closed, or the
  // send fails.
  bool sendQuery(const std::vector<uint8_t>& pkt, uint32_t unicastIpNet = 0,
                 uint16_t port = 0);

 private:
  void run();
  bool sleepSliceMs(int ms);  // true if stopping_ was set during the sleep

  Config cfg_{};
  // Serializes start()/stop() lifecycle transitions. run() never locks
  // this, so stop() can join the thread while holding it without a
  // deadlock, and a self-stop from run() returns without closing fd_.
  std::mutex lifecycleMu_;
  // Guards fd_ against sendQuery() racing stop()/close(): sendQuery
  // holds it across its sendto, and every close of fd_ takes it first.
  mutable std::mutex fdMu_;
  mutable std::mutex cbMu_;
  ResponseFn responseCb_;
  int fd_ = -1;
  std::thread thread_;
  std::atomic<bool> stopping_{false};
  std::atomic<bool> running_{false};
  std::atomic<uint16_t> boundPort_{0};
};

}  // namespace sr::mdns
