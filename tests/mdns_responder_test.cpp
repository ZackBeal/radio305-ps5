// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// mdns::MdnsResponder: start on an ephemeral loopback port, query ->
// response roundtrip over UDP, and a clean, fast stop().
#undef NDEBUG
#include <cassert>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "mdns/mdns.hpp"
#include "mdns/mdns_responder.hpp"

using namespace sr::mdns;

namespace {

// The dotted name in DNS wire form (length-prefixed labels, 0-terminated).
std::string encodedName(const std::string& dotted) {
  std::string out;
  size_t start = 0;
  while (start <= dotted.size()) {
    const size_t dot = dotted.find('.', start);
    const std::string label =
        dot == std::string::npos ? dotted.substr(start) : dotted.substr(start, dot - start);
    if (!label.empty()) {
      out.push_back(static_cast<char>(label.size()));
      out += label;
    }
    if (dot == std::string::npos) break;
    start = dot + 1;
  }
  out.push_back('\0');
  return out;
}

// A one-question mDNS query packet for `dotted` (QTYPE PTR, QCLASS IN).
std::vector<uint8_t> makeQuery(const std::string& dotted) {
  std::vector<uint8_t> q;
  auto put16 = [&q](uint16_t v) {
    q.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    q.push_back(static_cast<uint8_t>(v & 0xFF));
  };
  put16(0);     // ID
  put16(0);     // flags: query
  put16(1);     // QDCOUNT
  put16(0);
  put16(0);
  put16(0);
  for (char c : encodedName(dotted)) q.push_back(static_cast<uint8_t>(c));
  put16(0x000C);  // QTYPE PTR
  put16(0x0001);  // QCLASS IN
  return q;
}

// A query packet with one PTR question per name (QDCOUNT = names.size()).
std::vector<uint8_t> makeMultiQuery(const std::vector<std::string>& dotted) {
  std::vector<uint8_t> q = {0x00, 0x00,                                      // ID
                            0x00, 0x00,                                      // flags: query
                            0x00, static_cast<uint8_t>(dotted.size()),       // QDCOUNT
                            0x00, 0x00, 0x00, 0x00, 0x00, 0x00};            // AN/NS/AR
  for (const std::string& name : dotted) {
    for (char c : encodedName(name)) q.push_back(static_cast<uint8_t>(c));
    q.insert(q.end(), {0x00, 0x0C, 0x00, 0x01});  // QTYPE PTR, QCLASS IN
  }
  return q;
}

bool sendToLocal(int fd, uint16_t port, const std::vector<uint8_t>& pkt) {
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(port);
  if (::inet_pton(AF_INET, "127.0.0.1", &to.sin_addr) != 1) return false;
  return ::sendto(fd, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr*>(&to),
                  sizeof to) == static_cast<ssize_t>(pkt.size());
}

// Waits up to timeoutMs for one datagram on `fd`; returns its bytes (empty
// on timeout).
std::vector<uint8_t> recvWithTimeout(int fd, int timeoutMs) {
  pollfd pfd{};
  pfd.fd = fd;
  pfd.events = POLLIN;
  if (::poll(&pfd, 1, timeoutMs) <= 0 || (pfd.revents & POLLIN) == 0) return {};
  std::vector<uint8_t> buf(4096);
  const ssize_t n = ::recvfrom(fd, buf.data(), buf.size(), 0, nullptr, nullptr);
  if (n <= 0) return {};
  buf.resize(static_cast<size_t>(n));
  return buf;
}

Service testService() {
  Service s;
  s.instance = "TestBox";
  s.serviceType = "_raop._tcp.local";
  s.hostname = "TestBox.local";
  s.ipv4 = 0x7F000001;  // 127.0.0.1
  s.port = 5000;
  s.txt = {"tp=UDP", "sm=false"};
  s.ttl = 120;
  return s;
}

MdnsResponder::Config testConfig() {
  MdnsResponder::Config cfg;
  cfg.service = testService();
  cfg.mdnsPort = 0;           // ephemeral port assigned by the OS
  cfg.joinMulticast = false;  // unicast replies to the sender (test mode)
  return cfg;
}

}  // namespace

int main() {
  MdnsResponder responder;
  assert(!responder.running());
  assert(responder.boundPort() == 0);

  // Start on 127.0.0.1 with an ephemeral port: boundPort() reports it.
  const bool started = responder.start(testConfig());
  assert(started);
  assert(responder.running());
  const uint16_t port = responder.boundPort();
  assert(port != 0);
  std::printf("mdns_responder_test: bound on 127.0.0.1:%u\n", static_cast<unsigned>(port));

  // A second start() while running is a no-op success.
  assert(responder.start(testConfig()));
  assert(responder.boundPort() == port);

  const int client = ::socket(AF_INET, SOCK_DGRAM, 0);
  assert(client >= 0);

  // An unrelated question gets no response within 300 ms.
  const std::vector<uint8_t> wrongQuery = makeQuery("_http._tcp.local");
  assert(sendToLocal(client, port, wrongQuery));
  assert(recvWithTimeout(client, 300).empty());

  // A query for our service type gets a response naming the instance.
  const std::vector<uint8_t> query = makeQuery("_raop._tcp.local");
  assert(sendToLocal(client, port, query));
  std::vector<uint8_t> reply;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (reply.empty() && std::chrono::steady_clock::now() < deadline)
    reply = recvWithTimeout(client, 200);
  assert(!reply.empty());
  assert(reply.size() > 12);
  assert(reply[2] == 0x84 && reply[3] == 0x00);  // QR=1, AA=1 response flags
  const std::string replyStr(reply.begin(), reply.end());
  assert(replyStr.find(encodedName("TestBox._raop._tcp.local")) != std::string::npos);
  assert(replyStr.find("tp=UDP") != std::string::npos);  // TXT rides along

  ::close(client);

  // stop() joins the thread promptly (poll timeout is 100 ms), is
  // idempotent, and clears the running/bound state.
  const auto t0 = std::chrono::steady_clock::now();
  responder.stop();
  const auto stopMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  std::printf("mdns_responder_test: stop() took %lld ms\n", static_cast<long long>(stopMs));
  assert(stopMs < 250);
  assert(!responder.running());
  assert(responder.boundPort() == 0);
  responder.stop();  // second stop: harmless no-op

  // The same instance restarts cleanly after stop(): start() binds a
  // fresh socket, the responder answers on the new port, and running()
  // becomes false again after the second stop().
  assert(responder.start(testConfig()));
  assert(responder.running());
  const uint16_t restartedPort = responder.boundPort();
  assert(restartedPort != 0);
  const int client2 = ::socket(AF_INET, SOCK_DGRAM, 0);
  assert(client2 >= 0);
  assert(sendToLocal(client2, restartedPort, query));
  std::vector<uint8_t> reply2;
  const auto restartDeadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (reply2.empty() && std::chrono::steady_clock::now() < restartDeadline)
    reply2 = recvWithTimeout(client2, 200);
  assert(!reply2.empty());
  ::close(client2);
  responder.stop();
  assert(!responder.running());
  assert(responder.boundPort() == 0);

  // Repeated stop/start cycles: each start binds and reports a non-zero
  // port, a second start() while running keeps that port, stop() clears
  // running/boundPort, and stop() on an already stopped responder is a
  // harmless no-op. This also covers the state stop() must clean up after
  // an early-exit run(): running() false, thread to reap, fd_ to close.
  for (int cycle = 0; cycle < 3; ++cycle) {
    assert(!responder.running());
    assert(responder.boundPort() == 0);
    responder.stop();
    assert(!responder.running());
    assert(responder.boundPort() == 0);
    assert(responder.start(testConfig()));
    assert(responder.running());
    const uint16_t cyclePort = responder.boundPort();
    assert(cyclePort != 0);
    assert(responder.start(testConfig()));
    assert(responder.running());
    assert(responder.boundPort() == cyclePort);
    responder.stop();
    assert(!responder.running());
    assert(responder.boundPort() == 0);
  }

  // setResponseCallback + sendQuery loopback on ephemeral ports: a
  // response packet (QR bit set) sent with sendQuery() to a bound
  // receiver socket arrives intact, and one sent to the responder
  // itself is delivered to the response callback with the sender IP.
  {
    assert(responder.start(testConfig()));
    assert(responder.running());
    const uint16_t srPort = responder.boundPort();
    assert(srPort != 0);

    const int receiver = ::socket(AF_INET, SOCK_DGRAM, 0);
    assert(receiver >= 0);
    sockaddr_in raddr{};
    raddr.sin_family = AF_INET;
    raddr.sin_addr.s_addr = htonl(INADDR_ANY);
    raddr.sin_port = htons(0);  // ephemeral
    assert(::bind(receiver, reinterpret_cast<sockaddr*>(&raddr), sizeof raddr) == 0);
    sockaddr_in rbound{};
    socklen_t rboundLen = sizeof rbound;
    assert(::getsockname(receiver, reinterpret_cast<sockaddr*>(&rbound), &rboundLen) == 0);
    const uint16_t receiverPort = ntohs(rbound.sin_port);
    assert(receiverPort != 0);

    std::atomic<int> cbCount{0};
    std::atomic<uint32_t> cbSrc{0};
    std::mutex cbMu;
    std::string cbData;
    responder.setResponseCallback(
        [&](const uint8_t* pkt, size_t len, uint32_t srcIpNet) {
          {
            std::lock_guard<std::mutex> lock(cbMu);
            cbData.assign(reinterpret_cast<const char*>(pkt), len);
          }
          cbSrc.store(srcIpNet);
          cbCount.fetch_add(1);
        });

    std::vector<uint8_t> respPkt = buildQuery("_dacp._tcp.local", kTypePtr);
    assert(!respPkt.empty() && respPkt.size() >= 12);
    respPkt[2] = static_cast<uint8_t>(respPkt[2] | 0x80);  // mark as a response
    const uint32_t loopNet = htonl(0x7F000001u);           // 127.0.0.1, network order

    // sendQuery to the receiver socket on its ephemeral port.
    assert(!responder.sendQuery({}, loopNet, receiverPort));  // empty packet refused
    assert(responder.sendQuery(respPkt, loopNet, receiverPort));
    const std::vector<uint8_t> got = recvWithTimeout(receiver, 2000);
    assert(got == respPkt);

    // A response sent straight to the responder reaches the callback.
    assert(sendToLocal(receiver, srPort, respPkt));
    {
      const auto cbDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (cbCount.load() < 1 && std::chrono::steady_clock::now() < cbDeadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(cbCount.load() >= 1);
    assert(cbSrc.load() == loopNet);
    {
      std::lock_guard<std::mutex> lock(cbMu);
      assert(cbData.size() == respPkt.size());
      assert(!cbData.empty() && (static_cast<uint8_t>(cbData[2]) & 0x80) != 0);
    }

    // sendQuery with no explicit port defaults to the bound port, so a
    // unicast packet to loopback arrives back at this responder.
    const int beforeDefault = cbCount.load();
    assert(responder.sendQuery(respPkt, loopNet));
    {
      const auto cbDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (cbCount.load() <= beforeDefault && std::chrono::steady_clock::now() < cbDeadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(cbCount.load() > beforeDefault);

    // Clearing the callback stops further deliveries.
    responder.setResponseCallback(nullptr);
    const int beforeClear = cbCount.load();
    assert(sendToLocal(receiver, srPort, respPkt));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    assert(cbCount.load() == beforeClear);

    ::close(receiver);
    responder.stop();
    assert(!responder.running());
    assert(!responder.sendQuery(respPkt, loopNet, receiverPort));  // socket closed
  }

  // Restart after stop works, and leaving scope without stop() is clean
  // (the destructor stops the responder).
  {
    MdnsResponder scoped;
    assert(scoped.start(testConfig()));
    assert(scoped.running());
    assert(scoped.boundPort() != 0);
  }

  // A response callback that calls stop() on the responder thread, while an
  // external stop() holds the lifecycle lock and joins that thread, must not
  // deadlock: the self-stop returns at once and the join completes.
  {
    MdnsResponder racer;
    assert(racer.start(testConfig()));
    const uint16_t racePort = racer.boundPort();
    assert(racePort != 0);
    std::atomic<int> raceCb{0};
    racer.setResponseCallback([&racer, &raceCb](const uint8_t*, size_t, uint32_t) {
      raceCb.fetch_add(1);
      // Keep the callback in flight while the external stop() takes the lock and joins.
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      racer.stop();  // must not block on the lifecycle lock
    });
    std::vector<uint8_t> racePkt = makeQuery("_dacp._tcp.local");
    racePkt[2] = static_cast<uint8_t>(racePkt[2] | 0x80);  // a response packet
    const int raceClient = ::socket(AF_INET, SOCK_DGRAM, 0);
    assert(raceClient >= 0);
    assert(sendToLocal(raceClient, racePort, racePkt));
    ::close(raceClient);
    const auto raceDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (raceCb.load() < 1 && std::chrono::steady_clock::now() < raceDeadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    assert(raceCb.load() == 1);
    auto ext = std::async(std::launch::async, [&racer] { racer.stop(); });
    // On a deadlock, assert aborts here (the future's destructor never runs).
    assert(ext.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    assert(!racer.running());
    assert(racer.boundPort() == 0);
  }

  // Reply suppression: distinct questions in one query packet are all answered
  // (the rate cap gates the packet, not each question); the same question asked
  // again within 1 s gets no reply; after 1 s it is answered again.
  {
    MdnsResponder rr;
    assert(rr.start(testConfig()));
    const uint16_t rrPort = rr.boundPort();
    assert(rrPort != 0);
    const int rc = ::socket(AF_INET, SOCK_DGRAM, 0);
    assert(rc >= 0);

    const std::vector<std::string> three = {"_raop._tcp.local", "TestBox._raop._tcp.local",
                                            "TestBox.local"};
    assert(sendToLocal(rc, rrPort, makeMultiQuery(three)));
    // Collect the three replies and measure the 1-s suppression window from the
    // first reply (the responder has a 250 ms announce burst before it processes
    // incoming queries, so measuring from send-time would be too tight).
    int got = 0;
    auto firstReply = std::chrono::steady_clock::time_point::min();
    const auto collectDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (got < 3 && std::chrono::steady_clock::now() < collectDeadline) {
      if (!recvWithTimeout(rc, 100).empty()) {
        if (firstReply == std::chrono::steady_clock::time_point::min())
          firstReply = std::chrono::steady_clock::now();
        ++got;
      }
    }
    assert(got == 3);
    assert(firstReply != std::chrono::steady_clock::time_point::min());

    // The same question about 100 ms later (within 1 s of the first answer): silent.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    assert(sendToLocal(rc, rrPort, makeQuery("_raop._tcp.local")));
    assert(recvWithTimeout(rc, 300).empty());

    // Once more than 1 s has passed since the first reply, it is answered again.
    std::this_thread::sleep_for(firstReply + std::chrono::milliseconds(1200) -
                                std::chrono::steady_clock::now());
    assert(sendToLocal(rc, rrPort, makeQuery("_raop._tcp.local")));
    std::vector<uint8_t> again;
    const auto againDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (again.empty() && std::chrono::steady_clock::now() < againDeadline)
      again = recvWithTimeout(rc, 200);
    assert(!again.empty());

    ::close(rc);
    rr.stop();
  }

  std::printf("ok\n");
  return 0;
}
