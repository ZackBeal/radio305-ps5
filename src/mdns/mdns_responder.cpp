// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "mdns_responder.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "../platform/platform.hpp"

namespace sr::mdns {
namespace {

constexpr uint16_t kMdnsPort = 5353;
constexpr const char* kDefaultMcastAddr = "224.0.0.251";

// Destination for announces and (in multicast mode) query responses.
sockaddr_in multicastDest(const MdnsResponder::Config& cfg) {
  sockaddr_in dest{};
  dest.sin_family = AF_INET;
  const uint16_t port = cfg.mdnsPort != 0 ? cfg.mdnsPort : kMdnsPort;
  dest.sin_port = htons(port);
  if (::inet_pton(AF_INET, cfg.mcastAddr.c_str(), &dest.sin_addr) != 1) {
    if (!cfg.mcastAddr.empty() && cfg.mcastAddr != kDefaultMcastAddr)
      logf("mdns: mcastAddr \"%s\" is not an IPv4 address, using %s", cfg.mcastAddr.c_str(),
           kDefaultMcastAddr);
    ::inet_pton(AF_INET, kDefaultMcastAddr, &dest.sin_addr);
  }
  return dest;
}

void sendPacket(int fd, const std::vector<uint8_t>& pkt, const sockaddr_in& to) {
  if (fd < 0 || pkt.empty()) return;
  const ssize_t sent = ::sendto(fd, pkt.data(), pkt.size(), 0,
                                reinterpret_cast<const sockaddr*>(&to), sizeof to);
  if (sent < 0)
    logf("mdns: sendto failed: %s", std::strerror(errno));  // non-fatal
}

}  // namespace

MdnsResponder::~MdnsResponder() {
  stop();
}

void MdnsResponder::setResponseCallback(ResponseFn cb) {
  std::lock_guard<std::mutex> cbLock(cbMu_);
  responseCb_ = std::move(cb);
}

bool MdnsResponder::sendQuery(const std::vector<uint8_t>& pkt, uint32_t unicastIpNet,
                              uint16_t port) {
  if (pkt.empty()) return false;
  // Hold fdMu_ across the send so stop() cannot close (and the OS cannot
  // reuse) fd_ underneath us.
  std::lock_guard<std::mutex> fdLock(fdMu_);
  if (fd_ < 0) return false;
  uint16_t targetPort = port;
  if (targetPort == 0) targetPort = cfg_.mdnsPort;
  if (targetPort == 0) targetPort = boundPort_.load();
  if (targetPort == 0) targetPort = kMdnsPort;
  sockaddr_in dest{};
  dest.sin_family = AF_INET;
  dest.sin_port = htons(targetPort);  // no :: prefix: htons is a macro on PS5
  if (unicastIpNet == 0) {
    dest.sin_addr.s_addr = htonl(0xE00000FBu);  // 224.0.0.251
  } else {
    dest.sin_addr.s_addr = unicastIpNet;  // already network byte order
  }
  const ssize_t sent = ::sendto(fd_, pkt.data(), pkt.size(), 0,
                                reinterpret_cast<const sockaddr*>(&dest), sizeof dest);
  return sent == static_cast<ssize_t>(pkt.size());
}

bool MdnsResponder::start(const Config& cfg) {
  std::lock_guard<std::mutex> lifecycleLock(lifecycleMu_);
  if (running_.load()) return true;

  if (!running_.load() && thread_.joinable()) {
    // A prior run() exited early (for example on POLLERR) and cleared
    // running_ without anyone joining it. Reap that thread and close any
    // leftover socket before binding a fresh one, so a later start() can
    // recover without an intervening stop(). Holding lifecycleMu_ here
    // cannot deadlock: run() never locks it.
    if (thread_.get_id() == std::this_thread::get_id()) {
      // start() from the responder thread itself: refuse without touching
      // thread_, fd_ or cfg_. Detaching would leave run() using fd_/cfg_
      // while this call creates a new socket and overwrites them.
      logf("mdns: start() called from responder thread, refusing");
      return false;
    }
    thread_.join();
    {
      std::lock_guard<std::mutex> fdLock(fdMu_);
      if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
      }
    }
    boundPort_.store(0);
  }

  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) {
    logf("mdns: socket failed: %s", std::strerror(errno));
    return false;
  }
  const int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);  // best effort
#endif

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(cfg.mdnsPort);  // no :: prefix: htons is a macro on PS5
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
    logf("mdns: bind :%u failed: %s", static_cast<unsigned>(cfg.mdnsPort), std::strerror(errno));
    ::close(fd);
    return false;
  }

  sockaddr_in bound{};
  socklen_t boundLen = sizeof bound;
  uint16_t port = cfg.mdnsPort;
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0)
    port = ntohs(bound.sin_port);

  // Multicast TTL/loop are needed for our own outgoing announces; the
  // group membership is best-effort (it can fail on loopback-only setups,
  // where unicast replies still work). Never fail start() over these.
  const unsigned char ttl = 255;
  if (::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl) != 0)
    logf("mdns: IP_MULTICAST_TTL failed: %s (continuing)", std::strerror(errno));
  const unsigned char loop = 1;
  if (::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop) != 0)
    logf("mdns: IP_MULTICAST_LOOP failed: %s (continuing)", std::strerror(errno));
  if (cfg.joinMulticast && cfg.service.ipv4 != 0) {
    // Send multicast traffic out the service interface (on a multi-homed
    // host the kernel default may pick another NIC). service.ipv4 is in
    // host byte order; the setsockopt value needs network byte order.
    in_addr iface{};
    iface.s_addr = htonl(cfg.service.ipv4);  // no :: prefix: htonl is a macro on PS5
    if (::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &iface, sizeof iface) != 0)
      logf("mdns: IP_MULTICAST_IF failed: %s (continuing)", std::strerror(errno));
  }
  if (cfg.joinMulticast) {
    ip_mreq mr{};
    if (::inet_pton(AF_INET, cfg.mcastAddr.c_str(), &mr.imr_multiaddr) != 1) {
      logf("mdns: mcastAddr \"%s\" is not an IPv4 address, skipping group join",
           cfg.mcastAddr.c_str());
    } else {
      mr.imr_interface.s_addr = htonl(INADDR_ANY);
      if (::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr) != 0)
        logf("mdns: IP_ADD_MEMBERSHIP %s failed: %s (continuing without multicast)",
             cfg.mcastAddr.c_str(), std::strerror(errno));
    }
  }

  cfg_ = cfg;
  {
    // Publish fd_ under fdMu_ only after cfg_ is fully assigned, so a
    // concurrent sendQuery() either sees fd_ < 0 or sees a complete cfg_.
    std::lock_guard<std::mutex> fdLock(fdMu_);
    fd_ = fd;
  }
  boundPort_.store(port);
  stopping_.store(false);
  running_.store(true);
  try {
    thread_ = std::thread(&MdnsResponder::run, this);
  } catch (...) {
    logf("mdns: responder thread creation failed: %s", std::strerror(errno));
    running_.store(false);
    boundPort_.store(0);
    {
      std::lock_guard<std::mutex> fdLock(fdMu_);
      if (fd_ == fd) fd_ = -1;
    }
    ::close(fd);
    return false;
  }
  logf("mdns: responder bound on :%u for \"%s\"", static_cast<unsigned>(port),
       cfg_.service.serviceType.c_str());
  return true;
}

void MdnsResponder::stop() {
  // Self-stop from run() (a response callback): only flag stopping and return,
  // before taking lifecycleMu_. An external stop() holds that lock while it
  // joins run(), so locking here would deadlock. Do not detach and close fd_
  // underneath run(); the external stop() joins the thread and closes the socket.
  if (thread_.joinable() && thread_.get_id() == std::this_thread::get_id()) {
    stopping_.store(true);
    return;
  }
  std::lock_guard<std::mutex> lifecycleLock(lifecycleMu_);
  if (!running_.load() && fd_ < 0 && !thread_.joinable()) return;

  stopping_.store(true);
  // Also covers an early-exit run() (running_ already false, thread
  // finished but still joinable, fd_ left open by run()): join reaps it
  // at once and the close below releases fd_ if not already closed (-1).
  if (thread_.joinable()) thread_.join();
  running_.store(false);

  {
    // Hold fdMu_ across the byebye send and the close so a concurrent
    // sendQuery() cannot send on a closing (or just-reused) descriptor.
    std::lock_guard<std::mutex> fdLock(fdMu_);
    if (fd_ >= 0) {
      const std::vector<uint8_t> bye = byebyePacket(cfg_.service);
      if (!bye.empty()) sendPacket(fd_, bye, multicastDest(cfg_));
      ::close(fd_);
      fd_ = -1;
    }
  }
  boundPort_.store(0);
}

bool MdnsResponder::sleepSliceMs(int ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (!stopping_.load()) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) break;
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    std::this_thread::sleep_for(
        std::chrono::milliseconds(remaining < 10 ? remaining : 10));
  }
  return stopping_.load();
}

void MdnsResponder::run() {
  const int fd = fd_;
  const sockaddr_in mcast = multicastDest(cfg_);
  const std::vector<uint8_t> announce = announcePacket(cfg_.service);

  // Initial gratuitous announce: two bursts 250 ms apart so a listener
  // that misses the first still learns about us (RFC 6762 section 8.1).
  sendPacket(fd, announce, mcast);
  if (!sleepSliceMs(250)) sendPacket(fd, announce, mcast);
  auto lastAnnounce = std::chrono::steady_clock::now();
  // Reply suppression, bounded and not per-source:
  //  - per question: the same question is answered at most once per second
  //    (16-entry round-robin table; the slot being written is the oldest);
  //  - aggregate: at most one answered query packet per 10 ms (100/s). The cap
  //    gates a whole packet, so distinct questions in one query are all answered.
  struct QEntry {
    std::string q;
    std::chrono::steady_clock::time_point t;
  };
  std::array<QEntry, 16> recent{};
  size_t recentNext = 0;  // round-robin writer
  auto aggLast = std::chrono::steady_clock::time_point::min();

  std::vector<uint8_t> buf(4096);
  while (!stopping_.load()) {
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int ready = ::poll(&pfd, 1, 100);
    if (ready > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      logf("mdns: poll error revents=0x%x, responder thread exiting",
           static_cast<unsigned>(pfd.revents));
      break;
    }
    if (ready > 0 && (pfd.revents & POLLIN) != 0) {
      sockaddr_in from{};
      socklen_t fromLen = sizeof from;
      const ssize_t n = ::recvfrom(fd, buf.data(), buf.size(), 0,
                                   reinterpret_cast<sockaddr*>(&from), &fromLen);
      if (n > 0) {
        if (static_cast<size_t>(n) >= 12 && (buf[2] & 0x80) != 0) {
          // A response packet: hand it to the callback (copied under
          // cbMu_, invoked outside the lock) instead of dropping it.
          ResponseFn cb;
          {
            std::lock_guard<std::mutex> cbLock(cbMu_);
            cb = responseCb_;
          }
          if (cb) cb(buf.data(), static_cast<size_t>(n), from.sin_addr.s_addr);
        } else {
          const auto questions =
              incomingQuestions(buf.data(), static_cast<size_t>(n));
          const auto now = std::chrono::steady_clock::now();
          const bool aggregateOpen = aggLast == std::chrono::steady_clock::time_point::min() ||
                                     now - aggLast >= std::chrono::milliseconds(10);
          bool answered = false;
          for (const std::string& question : questions) {
            if (!aggregateOpen) break;
            const std::vector<uint8_t> reply = respondTo(cfg_.service, question);
            if (reply.empty()) continue;
            bool suppressed = false;
            for (const QEntry& e : recent) {
              if (!e.q.empty() && e.q == question &&
                  now - e.t < std::chrono::milliseconds(1000)) {
                suppressed = true;
                break;
              }
            }
            if (suppressed) continue;
            recent[recentNext] = {question, now};
            recentNext = (recentNext + 1) % recent.size();
            // Multicast mode answers the group; unicast/test mode (no group
            // join) answers the sender directly so a local querier sees it.
            sendPacket(fd, reply, cfg_.joinMulticast ? mcast : from);
            answered = true;
          }
          if (answered) aggLast = now;
        }
      }
    }

    if (cfg_.announceIntervalMs > 0 && !stopping_.load() &&
        std::chrono::steady_clock::now() - lastAnnounce >=
            std::chrono::milliseconds(cfg_.announceIntervalMs)) {
      sendPacket(fd, announce, mcast);
      lastAnnounce = std::chrono::steady_clock::now();
    }
  }
  // Clear running_ on every exit path, including an early poll error
  // break above, so running() reflects reality and a later start() can
  // reap this thread and bind a fresh socket without a preceding stop().
  running_.store(false);
}

}  // namespace sr::mdns
