// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Host-only test: NetSource must deliver framed PCM/FLUSH, and a new connection must
// supersede a stale/idle/stalled client (its partial frame discarded, never leaked).
#undef NDEBUG
#include <cassert>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "audio/pcm_pipeline.hpp"
#include "source/net_source.hpp"

using namespace sr;

namespace {

uint16_t pickFreePort() {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  assert(fd >= 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = 0;  // ephemeral
  assert(bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
  sockaddr_in bound{};
  socklen_t len = sizeof bound;
  assert(getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &len) == 0);
  const uint16_t port = ntohs(bound.sin_port);
  close(fd);
  assert(port != 0);
  return port;
}

int connectLoopback(uint16_t port) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  for (;;) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    assert(inet_pton(AF_INET, "127.0.0.1", &a.sin_addr) == 1);
    if (connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) return fd;
    close(fd);
    assert(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

void sendAll(int fd, const uint8_t* p, size_t n) {
  while (n > 0) {
    const ssize_t r = ::send(fd, p, n, MSG_NOSIGNAL);
    if (r < 0 && errno == EINTR) continue;
    assert(r > 0);
    p += size_t(r);
    n -= size_t(r);
  }
}

void sendAll(int fd, const std::vector<uint8_t>& v) { sendAll(fd, v.data(), v.size()); }

// Bridge framing: [u8 type][u32 little-endian length][payload]
std::vector<uint8_t> frame(uint8_t type, const std::vector<uint8_t>& payload) {
  std::vector<uint8_t> out;
  out.reserve(5 + payload.size());
  out.push_back(type);
  const uint32_t len = static_cast<uint32_t>(payload.size());
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((len >> (8 * i)) & 0xffu));
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

// s16le stereo frames with L == R == base, base+1, ... (little-endian byte order).
std::vector<uint8_t> pcmPayload(int16_t base, size_t frames) {
  std::vector<uint8_t> out(frames * 4);
  for (size_t i = 0; i < frames; ++i) {
    const uint16_t v = static_cast<uint16_t>(static_cast<int32_t>(base) + static_cast<int32_t>(i));
    out[i * 4] = static_cast<uint8_t>(v & 0xffu);
    out[i * 4 + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    out[i * 4 + 2] = out[i * 4];
    out[i * 4 + 3] = out[i * 4 + 1];
  }
  return out;
}

void expectEof(int fd) {
  pollfd pf{fd, POLLIN, 0};
  int pr = 0;
  do {
    pf.revents = 0;
    pr = poll(&pf, 1, 5000);
  } while (pr < 0 && errno == EINTR);
  assert(pr > 0);
  assert(pf.revents & (POLLIN | POLLHUP | POLLERR));
  char c = 0;
  ssize_t r = -1;
  do {
    r = ::recv(fd, &c, 1, 0);
  } while (r < 0 && errno == EINTR);
  if (r < 0 && (errno == ECONNRESET || errno == EPIPE)) return;  // closed with unread data: RST reads as EOF
  assert(r == 0);
}

struct Fixture {
  PcmPipeline pipe{48000, {48000, 2}};
  std::vector<int16_t> pulled;  // every real frame pulled, in order

  size_t frames() const { return pulled.size() / 2; }

  size_t pullSome() {
    int16_t buf[512];
    const size_t n = pipe.pullAvailable(buf, 256);
    pulled.insert(pulled.end(), buf, buf + n * 2);
    return n;
  }

  // Waits for the next requestFlush (on accept / FLUSH), then pulls once to perform
  // the discard, which is what un-gates the producer side of the pipeline.
  void waitFlushAfter(uint64_t prev) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (pipe.flushGeneration() <= prev) {
      assert(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    pullSome();
  }

  void waitFramesSince(size_t mark, size_t want) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (frames() < mark + want) {
      pullSome();
      assert(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }

  void assertSeq(size_t mark, int16_t base, size_t count) const {
    assert(pulled.size() >= (mark + count) * 2);
    for (size_t i = 0; i < count; ++i) {
      const int16_t want = static_cast<int16_t>(base + static_cast<int16_t>(i));
      assert(pulled[(mark + i) * 2] == want);
      assert(pulled[(mark + i) * 2 + 1] == want);
    }
  }
};

}  // namespace

int main() {
  Fixture fx;
  const uint16_t port = pickFreePort();
  NetSource source(port, {}, "127.0.0.1");
  std::atomic<bool> running{true};
  std::thread server([&] { source.run(fx.pipe, running); });

  // 1. Normal framed PCM + FLUSH over loopback TCP.
  const uint64_t g0 = fx.pipe.flushGeneration();
  const int c1 = connectLoopback(port);
  fx.waitFlushAfter(g0);  // accept flush, performed
  size_t mark = fx.frames();
  sendAll(c1, frame(1, pcmPayload(100, 32)));  // PCM
  fx.waitFramesSince(mark, 32);
  fx.assertSeq(mark, 100, 32);
  const uint64_t g1 = fx.pipe.flushGeneration();
  sendAll(c1, frame(4, {}));  // FLUSH
  fx.waitFlushAfter(g1);
  assert(fx.pipe.bufferedFrames() == 0);
  assert(fx.pullSome() == 0);
  std::puts("net_source: normal PCM + FLUSH ok");

  // 2. Superseding an idle open client: c1 stays open and idle, c2 connects.
  const uint64_t g2 = fx.pipe.flushGeneration();
  const int c2 = connectLoopback(port);
  expectEof(c1);
  fx.waitFlushAfter(g2);  // c2 accepted (flush), performed
  mark = fx.frames();
  sendAll(c2, frame(1, pcmPayload(2000, 32)));
  fx.waitFramesSince(mark, 32);
  fx.assertSeq(mark, 2000, 32);
  close(c2);
  std::puts("net_source: idle client superseded ok");

  // 3. Superseding a mid-frame stalled client: c3 first sends a complete
  // odd-length (6-byte) PCM frame, leaving 2 bytes in carry_; it then stalls
  // mid-frame (header claims 1024 bytes, 12 sentinel bytes sent). c4's valid
  // PCM must arrive unmixed and aligned (carry_ cleared on supersede).
  const int16_t kSentinel = static_cast<int16_t>(0x5AA5);
  const uint64_t g3 = fx.pipe.flushGeneration();
  const int c3 = connectLoopback(port);
  fx.waitFlushAfter(g3);  // c3 accepted (flush), performed
  const int16_t kCarryFrame = 3000;
  std::vector<uint8_t> odd = pcmPayload(kCarryFrame, 1);  // 4 bytes: one whole frame
  odd.push_back(0xFF);                                   // + 2 leftover bytes -> carry_
  odd.push_back(0x7F);
  const size_t mark3 = fx.frames();
  sendAll(c3, frame(1, odd));
  fx.waitFramesSince(mark3, 1);
  fx.assertSeq(mark3, kCarryFrame, 1);
  std::vector<uint8_t> partial;
  partial.push_back(1);  // PCM header claiming `claimed` bytes, then stalled below
  const uint32_t claimed = 1024;
  for (int i = 0; i < 4; ++i) partial.push_back(static_cast<uint8_t>((claimed >> (8 * i)) & 0xffu));
  for (int i = 0; i < 12; ++i) partial.push_back(static_cast<uint8_t>((i % 2 == 0) ? 0xA5 : 0x5A));
  sendAll(c3, partial);
  std::this_thread::sleep_for(std::chrono::milliseconds(150));  // let the server consume it and stall mid-frame
  fx.pullSome();
  assert(fx.frames() == mark3 + 1);  // only the odd frame above; nothing from the partial frame delivered

  const uint64_t g4 = fx.pipe.flushGeneration();
  const int c4 = connectLoopback(port);
  expectEof(c3);
  close(c3);
  fx.waitFlushAfter(g4);  // c4 accepted (flush), performed
  mark = fx.frames();
  sendAll(c4, frame(1, pcmPayload(4000, 32)));
  fx.waitFramesSince(mark, 32);
  fx.assertSeq(mark, 4000, 32);
  for (int16_t s : fx.pulled) assert(s != kSentinel);  // zero garbage bytes leaked
  std::puts("net_source: mid-frame stalled client superseded ok");

  running.store(false);
  server.join();
  close(c1);
  close(c4);
  std::puts("all tests passed");
  return 0;
}
