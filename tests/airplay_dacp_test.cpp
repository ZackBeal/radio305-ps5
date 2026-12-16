// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// airplay dacp: the DACP client against a loopback mock HTTP server, with
// hand-built mDNS SRV+A wire packets for resolution, spoof rejection and
// TTL=0 goodbye handling, plus refused-port and fast-stop behaviour.
#undef NDEBUG
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "airplay/dacp.hpp"
#include "mdns/mdns.hpp"

namespace ap = sr::airplay;

namespace {

using namespace std::chrono_literals;

uint32_t peer127(uint8_t last) {
  return static_cast<uint32_t>(htonl(0x7f000000u | last));
}

template <typename Pred>
bool waitFor(Pred&& pred, int timeoutMs) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(5ms);
  }
  return pred();
}

// A loopback HTTP server that records each request and replies 200.
// Nonblocking accept loop; an optional response delay (in slices that
// watch the stop flag) simulates a slow server.
class MockServer {
 public:
  MockServer() : fd_(::socket(AF_INET, SOCK_STREAM, 0)) {
    assert(fd_ >= 0);
    int one = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(0);
    addr.sin_addr.s_addr = htonl(0x7f000001u);
    assert(::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    assert(::listen(fd_, 8) == 0);
    sockaddr_in bound{};
    socklen_t len = sizeof bound;
    assert(::getsockname(fd_, reinterpret_cast<sockaddr*>(&bound), &len) == 0);
    port_ = ntohs(bound.sin_port);
    thread_ = std::thread(&MockServer::run, this);
  }
  ~MockServer() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    ::close(fd_);
  }
  MockServer(const MockServer&) = delete;
  MockServer& operator=(const MockServer&) = delete;

  uint16_t port() const { return port_; }
  void setDelayMs(int ms) { delayMs_.store(ms); }
  std::vector<std::string> requests() const {
    std::lock_guard<std::mutex> lk(mu_);
    return requests_;
  }
  size_t requestCount() const {
    std::lock_guard<std::mutex> lk(mu_);
    return requests_.size();
  }
  bool sawRequestContaining(const std::string& needle) const {
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& r : requests_) {
      if (r.find(needle) != std::string::npos) return true;
    }
    return false;
  }

 private:
  void run() {
    while (!stop_.load()) {
      pollfd pf{};
      pf.fd = fd_;
      pf.events = POLLIN;
      const int pr = ::poll(&pf, 1, 50);
      if (pr <= 0) continue;
      const int client = ::accept(fd_, nullptr, nullptr);
      if (client >= 0) handle(client);
    }
  }
  void handle(int client) {
    std::string req;
    const auto deadline = std::chrono::steady_clock::now() + 3000ms;
    while (req.find("\r\n\r\n") == std::string::npos &&
           std::chrono::steady_clock::now() < deadline && !stop_.load()) {
      pollfd pf{};
      pf.fd = client;
      pf.events = POLLIN;
      if (::poll(&pf, 1, 50) <= 0) continue;
      char buf[512];
      const ssize_t n = ::recv(client, buf, sizeof buf, 0);
      if (n <= 0) break;
      req.append(buf, static_cast<size_t>(n));
    }
    {
      std::lock_guard<std::mutex> lk(mu_);
      requests_.push_back(req);
    }
    const auto until = std::chrono::steady_clock::now() +
                       std::chrono::milliseconds(delayMs_.load());
    while (!stop_.load() && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(10ms);
    }
#ifdef MSG_NOSIGNAL
      constexpr int kFlags = MSG_NOSIGNAL;
#else
      constexpr int kFlags = 0;
#endif
    const char resp[] = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    if (!stop_.load()) {
      ssize_t ignored = ::send(client, resp, sizeof resp - 1, kFlags);
      (void)ignored;
    }
    ::close(client);
  }

  int fd_ = -1;
  uint16_t port_ = 0;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<int> delayMs_{0};
  mutable std::mutex mu_;
  std::vector<std::string> requests_;
};

struct Recorder {
  void attach(ap::DacpClient& client) {
    client.setCallbacks(
        [this](const std::string& qname, uint32_t peerNet) {
          std::lock_guard<std::mutex> lk(mu);
          queries.push_back(qname);
          queryPeers.push_back(peerNet);
        },
        [this](bool ready) {
          std::lock_guard<std::mutex> lk(mu);
          readyEvents.push_back(ready);
        });
  }
  size_t queryCount() const {
    std::lock_guard<std::mutex> lk(mu);
    return queries.size();
  }
  std::vector<bool> readySnapshot() const {
    std::lock_guard<std::mutex> lk(mu);
    return readyEvents;
  }
  bool sawReady(bool want) const {
    std::lock_guard<std::mutex> lk(mu);
    for (bool b : readyEvents) {
      if (b == want) return true;
    }
    return false;
  }

  mutable std::mutex mu;
  std::vector<std::string> queries;
  std::vector<uint32_t> queryPeers;
  std::vector<bool> readyEvents;
};

// ---- Hand-built mDNS wire packets (uncompressed SRV answer + A additional)

void put16(std::vector<uint8_t>& out, uint16_t v) {
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
  out.push_back(static_cast<uint8_t>(v & 0xff));
}
void put32(std::vector<uint8_t>& out, uint32_t v) {
  for (int shift = 24; shift >= 0; shift -= 8) {
    out.push_back(static_cast<uint8_t>((v >> shift) & 0xff));
  }
}
void encodeName(std::vector<uint8_t>& out, const std::string& dotted) {
  size_t start = 0;
  while (start <= dotted.size()) {
    const size_t dot = dotted.find('.', start);
    const std::string label =
        dot == std::string::npos ? dotted.substr(start) : dotted.substr(start, dot - start);
    if (!label.empty()) {
      out.push_back(static_cast<uint8_t>(label.size()));
      out.insert(out.end(), label.begin(), label.end());
    }
    if (dot == std::string::npos) break;
    start = dot + 1;
  }
  out.push_back(0);
}
void appendRecord(std::vector<uint8_t>& out, const std::string& owner, uint16_t type,
                  uint32_t ttl, const std::vector<uint8_t>& rdata) {
  encodeName(out, owner);
  put16(out, type);
  put16(out, 1);  // IN
  put32(out, ttl);
  put16(out, static_cast<uint16_t>(rdata.size()));
  out.insert(out.end(), rdata.begin(), rdata.end());
}

// One SRV answer for iTunes_Ctrl_<id>._dacp._tcp.local pointing at
// sender.local:port, plus one A additional sender.local -> 127.0.0.<last>.
std::vector<uint8_t> mdnsPacket(const std::string& dacpId, uint16_t port, uint8_t ipLast,
                                uint32_t ttl) {
  const std::string owner = "iTunes_Ctrl_" + dacpId + "._dacp._tcp.local";
  const std::string target = "sender.local";
  std::vector<uint8_t> out;
  put16(out, 0);
  put16(out, 0x8400);  // QR + AA
  put16(out, 0);       // QDCOUNT
  put16(out, 1);       // ANCOUNT (SRV)
  put16(out, 0);       // NSCOUNT
  put16(out, 1);       // ARCOUNT (A)

  std::vector<uint8_t> srv;
  put16(srv, 0);
  put16(srv, 0);
  put16(srv, port);
  encodeName(srv, target);
  appendRecord(out, owner, 0x0021, ttl, srv);

  std::vector<uint8_t> a = {127, 0, 0, ipLast};
  appendRecord(out, target, 0x0001, ttl, a);
  return out;
}

// SRV response using DNS compression pointers: the answer owner is a
// pointer to the question name, the SRV target is "sender" plus a
// pointer to the "local" suffix of that name, and the A owner is a
// pointer to the target name.
std::vector<uint8_t> mdnsPacketCompressed(const std::string& dacpId, uint16_t port) {
  const std::string owner = "iTunes_Ctrl_" + dacpId + "._dacp._tcp.local";
  std::vector<uint8_t> out;
  put16(out, 0);
  put16(out, 0x8400);  // QR + AA
  put16(out, 1);       // QDCOUNT (question below)
  put16(out, 1);       // ANCOUNT (SRV)
  put16(out, 0);       // NSCOUNT
  put16(out, 1);       // ARCOUNT (A)
  const size_t questionOffset = out.size();
  encodeName(out, owner);
  const size_t localOffset = questionOffset + owner.size() - 5;  // length byte of "local"
  put16(out, 0x0021);  // QTYPE SRV in the question
  put16(out, 1);       // QCLASS IN

  put16(out, static_cast<uint16_t>(0xC000u | questionOffset));
  put16(out, 0x0021);  // SRV
  put16(out, 1);       // IN
  put32(out, 120);     // TTL
  const uint16_t rdlen = 6 + 1 + 6 + 2;  // prio+weight+port, "sender", pointer
  put16(out, rdlen);
  put16(out, 0);
  put16(out, 0);
  put16(out, port);
  const size_t targetOffset = out.size();
  out.push_back(6);
  const char sender[] = "sender";
  out.insert(out.end(), sender, sender + 6);
  put16(out, static_cast<uint16_t>(0xC000u | localOffset));

  put16(out, static_cast<uint16_t>(0xC000u | targetOffset));
  put16(out, 0x0001);  // A
  put16(out, 1);
  put32(out, 120);
  put16(out, 4);
  out.push_back(127);
  out.push_back(0);
  out.push_back(0);
  out.push_back(1);
  return out;
}

void feed(ap::DacpClient& client, const std::vector<uint8_t>& pkt, uint32_t srcIpNet) {
  client.onMdnsResponse(pkt.data(), pkt.size(), srcIpNet);
}

uint16_t closedLoopbackPort() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  assert(fd >= 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(0);
  addr.sin_addr.s_addr = htonl(0x7f000001u);
  assert(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
  sockaddr_in bound{};
  socklen_t len = sizeof bound;
  assert(::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &len) == 0);
  const uint16_t port = ntohs(bound.sin_port);
  ::close(fd);
  return port;
}

ap::DacpConfig fastCfg() {
  ap::DacpConfig cfg;
  cfg.connectTimeoutMs = 400;
  cfg.ioTimeoutMs = 400;
  cfg.queryRetryMs = 100;
  cfg.maxQueryRetries = 4;
  return cfg;
}

void testResolutionSpoofGoodbyeAndCommands() {
  MockServer server;
  Recorder rec;
  ap::DacpClient client(fastCfg());
  rec.attach(client);
  client.start();
  client.setSession(peer127(1), "ABC123", "123456789");

  assert(waitFor([&] { return rec.queryCount() >= 1; }, 2000));
  {
    std::lock_guard<std::mutex> lk(rec.mu);
    assert(rec.queries.front() == "iTunes_Ctrl_ABC123._dacp._tcp.local");
    assert(rec.queryPeers.front() == peer127(1));
  }
  assert(!client.isReady());
  assert(client.resolvedPort() == 0);

  // Invalid commands are refused and never reach the server.
  const std::vector<std::string> badCmds = {"",       "NextItem", "next item", "next/item",
                                            "next\r\nInjected: x", "play!",     std::string(33, 'a')};
  for (const std::string& bad : badCmds) assert(!client.sendCommand(bad));
  assert(server.requestCount() == 0);

  // Spoofed source with a non-peer A record: rejected.
  feed(client, mdnsPacket("ABC123", server.port(), 2, 120), peer127(2));
  std::this_thread::sleep_for(80ms);
  assert(client.resolvedPort() == 0);
  assert(!client.isReady());

  // Spoofed source even when the A record matches the peer: rejected.
  // Strict trust requires srcIpNet == peerNet, with no A-record fallback.
  feed(client, mdnsPacket("ABC123", server.port(), 1, 120), peer127(2));
  std::this_thread::sleep_for(80ms);
  assert(client.resolvedPort() == 0);
  assert(!client.isReady());

  // Wrong service name from the right peer: rejected.
  feed(client, mdnsPacket("FFFFFF", server.port(), 1, 120), peer127(1));
  std::this_thread::sleep_for(80ms);
  assert(client.resolvedPort() == 0);

  // Genuine resolution from the peer itself.
  feed(client, mdnsPacket("ABC123", server.port(), 1, 120), peer127(1));
  assert(client.resolvedPort() == server.port());
  assert(client.isReady());
  assert(rec.sawReady(true));

  // Same-session update (case-insensitive DACP-ID) keeps the port and
  // only refreshes Active-Remote: no ready flap.
  const size_t readyBefore = rec.readySnapshot().size();
  client.setSession(peer127(1), "abc123", "555");
  assert(client.resolvedPort() == server.port());
  assert(rec.readySnapshot().size() == readyBefore);

  // The four remote commands reach the server with the right path,
  // Host and the refreshed Active-Remote header.
  const char* cmds[] = {"nextitem", "previtem", "pause", "play"};
  for (size_t i = 0; i < 4; ++i) {
    assert(client.sendCommand(cmds[i]));
    assert(waitFor([&] { return server.requestCount() > i; }, 3000));
  }
  const std::vector<std::string> reqs = server.requests();
  assert(reqs.size() == 4);
  for (size_t i = 0; i < 4; ++i) {
    assert(reqs[i].find(std::string("GET /ctrl-int/1/") + cmds[i] + " HTTP/1.1\r\n") == 0);
    assert(reqs[i].find("Active-Remote: 555\r\n") != std::string::npos);
    assert(reqs[i].find("Host: 127.0.0.1:" + std::to_string(server.port()) + "\r\n") !=
           std::string::npos);
    assert(reqs[i].find("Connection: close\r\n") != std::string::npos);
  }

  // TTL=0 goodbye clears the port and reports not-ready.
  feed(client, mdnsPacket("ABC123", server.port(), 1, 0), peer127(1));
  assert(client.resolvedPort() == 0);
  assert(!client.isReady());
  assert(rec.sawReady(false));

  // A packet from another LAN host is rejected even when its A record
  // matches the peer address: strict srcIpNet == peerNet is required.
  feed(client, mdnsPacket("ABC123", server.port(), 1, 120), peer127(9));
  std::this_thread::sleep_for(80ms);
  assert(client.resolvedPort() == 0);
  assert(!client.isReady());

  // Re-resolution from the peer itself works again after the goodbye.
  feed(client, mdnsPacket("ABC123", server.port(), 1, 120), peer127(1));
  assert(client.resolvedPort() == server.port());
  assert(client.isReady());

  client.clearSession();
  assert(!client.isReady());
  assert(client.resolvedPort() == 0);
  assert(!client.sendCommand("pause"));
  client.stop();
  std::printf("dacp resolution, spoof rejection, goodbye, commands: ok\n");
}

void testQueuedCommandWaitsForResolution() {
  MockServer server;
  Recorder rec;
  ap::DacpClient client(fastCfg());
  rec.attach(client);
  client.start();
  client.setSession(peer127(1), "ABC123", "77");

  assert(client.sendCommand("pause"));
  std::this_thread::sleep_for(60ms);
  assert(server.requestCount() == 0);
  feed(client, mdnsPacket("ABC123", server.port(), 1, 120), peer127(1));
  assert(waitFor([&] { return server.sawRequestContaining("GET /ctrl-int/1/pause "); }, 3000));
  client.stop();
  std::printf("dacp queued command resolves then sends: ok\n");
}

void testRefusedClearsPortAndRequeries() {
  MockServer server;
  Recorder rec;
  ap::DacpClient client(fastCfg());
  rec.attach(client);
  client.start();
  const uint16_t deadPort = closedLoopbackPort();
  client.setSession(peer127(1), "DEF456", "42", deadPort);
  assert(client.isReady());
  assert(client.resolvedPort() == deadPort);
  const size_t queriesAtStart = rec.queryCount();

  assert(client.sendCommand("nextitem"));
  assert(waitFor([&] { return client.resolvedPort() == 0 && !client.isReady(); }, 3000));
  // onReady(false) fires after mu_ is released on the worker thread, so
  // isReady() may flip false slightly before the callback lands.
  assert(waitFor([&] { return rec.sawReady(false); }, 3000));
  // One re-query is triggered after the refusal, for the same peer.
  assert(waitFor([&] { return rec.queryCount() > queriesAtStart; }, 3000));
  {
    std::lock_guard<std::mutex> lk(rec.mu);
    assert(rec.queries.back() == "iTunes_Ctrl_DEF456._dacp._tcp.local");
    assert(rec.queryPeers.back() == peer127(1));
  }

  // Resolving a live port within the retry window delivers the refused
  // command exactly once (the single bounded retry), with no loop.
  feed(client, mdnsPacket("DEF456", server.port(), 1, 120), peer127(1));
  assert(client.resolvedPort() == server.port());
  assert(waitFor([&] { return server.sawRequestContaining("GET /ctrl-int/1/nextitem "); }, 3000));
  std::this_thread::sleep_for(150ms);
  assert(server.requestCount() == 1);

  // The same session still sends fresh commands on the new port.
  assert(client.sendCommand("play"));
  assert(waitFor([&] { return server.sawRequestContaining("GET /ctrl-int/1/play "); }, 3000));
  client.stop();
  std::printf("dacp ECONNREFUSED clears port, re-queries, retries once: ok\n");
}

void testCompressedPointerResolution() {
  MockServer server;
  Recorder rec;
  ap::DacpClient client(fastCfg());
  rec.attach(client);
  client.start();
  client.setSession(peer127(1), "ABC123", "9");

  // Compressed packet from another host: rejected by strict peer trust.
  feed(client, mdnsPacketCompressed("ABC123", server.port()), peer127(2));
  std::this_thread::sleep_for(80ms);
  assert(client.resolvedPort() == 0);

  // The same compression-pointer packet from the peer resolves.
  feed(client, mdnsPacketCompressed("ABC123", server.port()), peer127(1));
  assert(client.resolvedPort() == server.port());
  assert(client.isReady());
  assert(client.sendCommand("pause"));
  assert(waitFor([&] { return server.sawRequestContaining("GET /ctrl-int/1/pause "); }, 3000));
  client.stop();
  std::printf("dacp compression-pointer SRV resolution: ok\n");
}

void testGoodbyeRestoresQueryBudgetAndReResolves() {
  MockServer server1;
  MockServer server2;
  Recorder rec;
  ap::DacpConfig cfg = fastCfg();
  cfg.maxQueryRetries = 3;
  ap::DacpClient client(cfg);
  rec.attach(client);
  client.start();
  client.setSession(peer127(1), "ABC123", "9");

  // Exhaust the query budget with no resolution.
  assert(waitFor([&] { return rec.queryCount() >= 3; }, 3000));
  std::this_thread::sleep_for(250ms);
  assert(rec.queryCount() == 3);

  feed(client, mdnsPacket("ABC123", server1.port(), 1, 120), peer127(1));
  assert(client.resolvedPort() == server1.port());

  // TTL=0 goodbye from the peer clears the port and restores the budget.
  feed(client, mdnsPacket("ABC123", server1.port(), 1, 0), peer127(1));
  assert(client.resolvedPort() == 0);
  assert(!client.isReady());
  assert(waitFor([&] { return rec.queryCount() > 3; }, 3000));

  // A fresh announcement re-resolves, to the new port.
  feed(client, mdnsPacket("ABC123", server2.port(), 1, 120), peer127(1));
  assert(client.resolvedPort() == server2.port());
  assert(client.isReady());
  assert(client.sendCommand("play"));
  assert(waitFor([&] { return server2.sawRequestContaining("GET /ctrl-int/1/play "); }, 3000));
  client.stop();
  std::printf("dacp TTL=0 goodbye restores budget and re-resolves: ok\n");
}

void testRefusedRetryDoesNotLoopOnPermanentRefusal() {
  Recorder rec;
  ap::DacpConfig cfg = fastCfg();
  cfg.maxQueryRetries = 1;
  ap::DacpClient client(cfg);
  rec.attach(client);
  client.start();
  const uint16_t dead1 = closedLoopbackPort();
  uint16_t dead2 = closedLoopbackPort();
  while (dead2 == dead1) dead2 = closedLoopbackPort();
  client.setSession(peer127(1), "DEF456", "42", dead1);
  const size_t queriesAtStart = rec.queryCount();

  assert(client.sendCommand("nextitem"));
  // The single bounded re-query after the first refusal.
  assert(waitFor([&] { return rec.queryCount() > queriesAtStart; }, 3000));
  // Resolve to a second dead port: the one retry is refused again.
  feed(client, mdnsPacket("DEF456", dead2, 1, 120), peer127(1));
  assert(waitFor([&] { return client.resolvedPort() == 0 && !client.isReady(); }, 3000));
  std::this_thread::sleep_for(600ms);
  // No further re-query and no looping retry of the dropped command.
  assert(rec.queryCount() == queriesAtStart + 1);
  assert(client.resolvedPort() == 0);
  client.stop();
  std::printf("dacp permanent refusal retries at most once: ok\n");
}

void testCommandDroppedWhenPortUnresolved() {
  MockServer server;
  Recorder rec;
  ap::DacpClient client(fastCfg());
  rec.attach(client);
  client.start();
  client.setSession(peer127(1), "ABC123", "77");

  assert(client.sendCommand("pause"));
  // Wait until the worker is in its bounded resolution wait, then let
  // the 400 ms window lapse with no port.
  assert(waitFor([&] { return rec.queryCount() >= 1; }, 3000));
  std::this_thread::sleep_for(650ms);

  // The port resolving now must not execute the expired command late.
  feed(client, mdnsPacket("ABC123", server.port(), 1, 120), peer127(1));
  assert(client.resolvedPort() == server.port());
  std::this_thread::sleep_for(400ms);
  assert(server.requestCount() == 0);
  assert(!server.sawRequestContaining("pause"));

  // Fresh commands still work on the resolved port.
  assert(client.sendCommand("play"));
  assert(waitFor([&] { return server.sawRequestContaining("GET /ctrl-int/1/play "); }, 3000));
  client.stop();
  std::printf("dacp unresolved-port command dropped after 400 ms: ok\n");
}

void testRefreshResetsQueryBudgetWhenUnresolved() {
  MockServer server;
  Recorder rec;
  ap::DacpConfig cfg = fastCfg();
  cfg.maxQueryRetries = 3;
  ap::DacpClient client(cfg);
  rec.attach(client);
  client.start();

  // No session yet: refresh() is a no-op and sends nothing.
  client.refresh();
  client.setSession(peer127(1), "ABC123", "9");

  // Exhaust the query budget with no resolution.
  assert(waitFor([&] { return rec.queryCount() >= 3; }, 3000));
  std::this_thread::sleep_for(250ms);
  assert(rec.queryCount() == 3);

  // refresh() with port_ == 0 restores the budget: a fresh query goes out.
  client.refresh();
  assert(waitFor([&] { return rec.queryCount() > 3; }, 3000));

  // Resolve, then refresh() with port_ != 0 is a no-op: the port and the
  // ready state survive and no further query is triggered.
  feed(client, mdnsPacket("ABC123", server.port(), 1, 120), peer127(1));
  assert(client.resolvedPort() == server.port());
  assert(client.isReady());
  const size_t queriesBefore = rec.queryCount();
  client.refresh();
  std::this_thread::sleep_for(300ms);
  assert(rec.queryCount() == queriesBefore);
  assert(client.resolvedPort() == server.port());
  assert(client.isReady());

  assert(client.sendCommand("play"));
  assert(waitFor([&] { return server.sawRequestContaining("GET /ctrl-int/1/play "); }, 3000));
  client.stop();
  std::printf("dacp refresh resets budget when unresolved, no-op when resolved: ok\n");
}

void testInvalidSessionsAndLongCommand() {
  MockServer server;
  Recorder rec;
  ap::DacpClient client(fastCfg());
  rec.attach(client);
  client.start();

  client.setSession(peer127(1), "", "123");
  client.setSession(peer127(1), "not-hex!", "123");
  client.setSession(peer127(1), "ABC", "12x");
  client.setSession(peer127(1), std::string(33, 'a'), "123");
  client.setSession(peer127(1), " ABC ", "1 2");
  client.setSession(0, "ABC", "123");
  std::this_thread::sleep_for(200ms);
  assert(rec.queryCount() == 0);
  assert(!client.sendCommand("pause"));

  client.setSession(peer127(1), "ABC", "123", server.port());
  assert(waitFor([&] { return client.isReady(); }, 2000));

  // Boundary: a 32-char command is valid and is sent.
  const std::string longCmd(32, 'a');
  assert(client.sendCommand(longCmd));
  assert(waitFor([&] { return server.sawRequestContaining("/ctrl-int/1/" + longCmd + " "); },
                 3000));
  assert(!client.sendCommand(std::string(33, 'a')));
  client.stop();
  std::printf("dacp invalid sessions and command boundaries: ok\n");
}

void testStopDuringSlowServer() {
  MockServer server;
  server.setDelayMs(3000);
  Recorder rec;
  ap::DacpConfig cfg = fastCfg();
  cfg.ioTimeoutMs = 10000;
  ap::DacpClient client(cfg);
  rec.attach(client);
  client.start();
  client.setSession(peer127(1), "111AAA", "7", server.port());
  assert(client.sendCommand("play"));
  assert(waitFor([&] { return server.requestCount() >= 1; }, 3000));

  const auto t0 = std::chrono::steady_clock::now();
  client.stop();
  const long long ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  assert(ms <= 120);
  std::printf("dacp stop during slow server: ok (%lld ms)\n", ms);
}

void testStopDuringBlackholeConnect() {
  Recorder rec;
  ap::DacpConfig cfg = fastCfg();
  cfg.connectTimeoutMs = 10000;
  ap::DacpClient client(cfg);
  rec.attach(client);
  client.start();
  // 192.0.2.1 (TEST-NET-1): unanswered SYNs, connect stays in progress.
  client.setSession(peer127(1), "222BBB", "7", 65000);
  client.setSession(peer127(1), "222BBB", "7", 65000);
  // Point the same session at the blackhole address instead.
  client.clearSession();
  client.setSession(static_cast<uint32_t>(htonl(0xc0000201u)), "222BBB", "7", 65000);
  assert(client.sendCommand("nextitem"));
  std::this_thread::sleep_for(150ms);

  const auto t0 = std::chrono::steady_clock::now();
  client.stop();
  const long long ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  assert(ms <= 120);
  std::printf("dacp stop during blackhole connect: ok (%lld ms)\n", ms);
}

}  // namespace

int main() {
  testResolutionSpoofGoodbyeAndCommands();
  testCompressedPointerResolution();
  testGoodbyeRestoresQueryBudgetAndReResolves();
  testQueuedCommandWaitsForResolution();
  testRefusedClearsPortAndRequeries();
  testRefusedRetryDoesNotLoopOnPermanentRefusal();
  testCommandDroppedWhenPortUnresolved();
  testRefreshResetsQueryBudgetWhenUnresolved();
  testInvalidSessionsAndLongCommand();
  testStopDuringSlowServer();
  testStopDuringBlackholeConnect();
  std::printf("airplay_dacp_test: all passed\n");
  return 0;
}
