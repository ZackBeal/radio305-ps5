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

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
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

  // Restart after stop works, and leaving scope without stop() is clean
  // (the destructor stops the responder).
  {
    MdnsResponder scoped;
    assert(scoped.start(testConfig()));
    assert(scoped.running());
    assert(scoped.boundPort() != 0);
  }

  std::printf("ok\n");
  return 0;
}
