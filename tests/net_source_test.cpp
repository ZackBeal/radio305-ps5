// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Host-only test: NetSource must deliver framed PCM/FLUSH, and a new connection must
// supersede a stale/idle/stalled client (its partial frame discarded, never leaked).
#undef NDEBUG
#include <cassert>

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "audio/pcm_pipeline.hpp"
#include "platform/log.hpp"
#include "platform/platform.hpp"
#include "platform/redact.hpp"
#include "source/net_source.hpp"

using namespace sr;

namespace {

void removeTree(const std::string& path) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0) return;
  if (S_ISDIR(st.st_mode)) {
    DIR* d = ::opendir(path.c_str());
    if (d) {
      while (const dirent* e = ::readdir(d)) {
        const std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        removeTree(path + "/" + name);
      }
      ::closedir(d);
    }
    ::rmdir(path.c_str());
  } else {
    ::unlink(path.c_str());
  }
}

struct TempDirGuard {
  std::string root;
  std::string prevCwd;
  ~TempDirGuard() {
    if (!prevCwd.empty()) (void)::chdir(prevCwd.c_str());
    if (!root.empty()) removeTree(root);
  }
};

// Try $TMPDIR, then /tmp/opencode (local dev), then /tmp (CI runners
// usually have no /tmp/opencode). Returns empty when all fail.
std::string makeTempDir(const char* prefix) {
  std::vector<std::string> candidates;
  if (const char* env = std::getenv("TMPDIR"); env && *env) candidates.emplace_back(env);
  candidates.emplace_back("/tmp/opencode");
  candidates.emplace_back("/tmp");
  for (std::string base : candidates) {
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    char tmpl[512];
    const int n = std::snprintf(tmpl, sizeof tmpl, "%s/%s_XXXXXX", base.c_str(), prefix);
    if (n < 0 || static_cast<size_t>(n) >= sizeof tmpl) continue;
    if (::mkdtemp(tmpl)) return tmpl;
  }
  return {};
}

std::string readTextFile(const std::string& path) {
  std::string out;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return out;
  char buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
  std::fclose(f);
  return out;
}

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

int connectLoopback(uint16_t port, int rcvBuf = 0) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  for (;;) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    if (rcvBuf > 0) (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof rcvBuf);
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

// s16le stereo frames with both channels at `value` (0 = digital silence, 33 = just audible).
std::vector<uint8_t> pcmConst(int16_t value, size_t frames) {
  std::vector<uint8_t> out(frames * 4);
  const uint16_t v = static_cast<uint16_t>(value);
  for (size_t i = 0; i < frames; ++i) {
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

// Drains queued bytes until EOF (a connection invalidated after a partial command write).
void drainEof(int fd) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  char buf[1024];
  for (;;) {
    pollfd pf{fd, POLLIN, 0};
    int pr = 0;
    do {
      pf.revents = 0;
      pr = poll(&pf, 1, 100);
    } while (pr < 0 && errno == EINTR);
    assert(std::chrono::steady_clock::now() < deadline);
    if (pr == 0) continue;
    assert(pr > 0);
    ssize_t r;
    do {
      r = ::recv(fd, buf, sizeof buf, 0);
    } while (r < 0 && errno == EINTR);
    if (r == 0) return;
    if (r < 0) {
      assert(errno == ECONNRESET || errno == EPIPE);
      return;
    }
  }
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
  // Isolate this test's log and observe Debug-level per-flush lines too.
  const std::string tmp = makeTempDir("net_source_test");
  assert(!tmp.empty());
  if (tmp.empty()) return 1;
  std::string prevCwd;
  {
    char cwd[4096];
    if (::getcwd(cwd, sizeof cwd)) prevCwd = cwd;
  }
  TempDirGuard tmpGuard{tmp, prevCwd};
  assert(::chdir(tmp.c_str()) == 0);
  sr::gLogLevelAtomic.store(int(sr::LogLevel::Debug));
  const std::string logPath = "./.radio305/radio305.log";
  Fixture fx;
  const uint16_t port = pickFreePort();
  NetSource source(port, {}, "127.0.0.1");
  // Hang detection (Issue #1): before any PCM, the probe reports nothing received.
  assert(source.lastPcmArrivalMs() == 0);
  assert(source.lastBridgeAcceptMs() == 0);
  assert(!source.hasEverReceivedPcm());
  assert(source.lastNonSilencePcmMs() == 0);
  assert(source.lastActiveAudioMs() == 0);
  assert(!source.hasReceivedNonSilencePcm());
  assert(source.droppedFrames() == 0);
  // Fix D: event-site timing hook (bridge-accept / pcm-first, with the event timestamp).
  std::mutex timingMx;
  std::vector<std::pair<std::string, uint64_t>> timing;
  source.setTimingHook([&](const char* event, uint64_t atMs) {
    std::lock_guard<std::mutex> lk(timingMx);
    timing.emplace_back(event, atMs);
  });
  auto timingCopy = [&] {
    std::lock_guard<std::mutex> lk(timingMx);
    return timing;
  };
  auto countEvent = [&](const char* name) {
    const auto t = timingCopy();
    size_t n = 0;
    for (const auto& e : t)
      if (e.first == name) ++n;
    return n;
  };
  std::atomic<bool> running{true};
  std::thread server([&] { source.run(fx.pipe, running); });

  // 1. Normal framed PCM + FLUSH over loopback TCP.
  const uint64_t g0 = fx.pipe.flushGeneration();
  const int c1 = connectLoopback(port);
  fx.waitFlushAfter(g0);  // accept flush, performed
  // Fix A: the accept stamped its own clock; no PCM has arrived yet, so the PCM clock stays 0.
  const uint64_t accept1 = source.lastBridgeAcceptMs();
  assert(accept1 != 0);
  assert(source.lastPcmArrivalMs() == 0);
  // Fix D: bridge-accept fired at the accept site before any PCM; no pcm-first yet.
  {
    const auto t = timingCopy();
    assert(t.size() == 1 && t[0].first == "bridge-accept" && t[0].second == accept1);
    assert(countEvent("pcm-first") == 0);
  }
  size_t mark = fx.frames();
  sendAll(c1, frame(1, pcmPayload(100, 32)));  // PCM
  fx.waitFramesSince(mark, 32);
  fx.assertSeq(mark, 100, 32);
  // Hang detection: valid PCM advanced the arrival probe.
  const uint64_t pcmAt = source.lastPcmArrivalMs();
  assert(pcmAt != 0);
  assert(source.hasEverReceivedPcm());
  // peak/audio-active signal: an audible frame (peak > kSilenceThreshold) advanced both clocks.
  assert(source.lastNonSilencePcmMs() != 0);
  assert(source.hasReceivedNonSilencePcm());
  assert(source.lastActiveAudioMs() == source.lastNonSilencePcmMs());
  // Fix D: pcm-first fired once, at the PCM event site's timestamp, after bridge-accept.
  {
    const auto t = timingCopy();
    assert(t.size() == 2 && t[1].first == "pcm-first" && t[1].second == pcmAt);
    assert(t[0].first == "bridge-accept");
  }
  const uint64_t g1 = fx.pipe.flushGeneration();
  // A zero-byte PCM frame and a FLUSH frame are not PCM arrivals: neither moves the timestamp.
  sendAll(c1, frame(1, {}));  // empty PCM payload: ignored by the probe
  sendAll(c1, frame(4, {}));  // FLUSH
  fx.waitFlushAfter(g1);
  assert(source.lastPcmArrivalMs() == pcmAt);
  assert(fx.pipe.bufferedFrames() == 0);
  assert(fx.pullSome() == 0);
  std::puts("net_source: normal PCM + FLUSH ok");

  // 2. Superseding an idle open client: c1 stays open and idle, c2 connects.
  const uint64_t g2 = fx.pipe.flushGeneration();
  std::this_thread::sleep_for(std::chrono::milliseconds(5));  // distinct accept timestamp
  const int c2 = connectLoopback(port);
  expectEof(c1);
  fx.waitFlushAfter(g2);  // c2 accepted (flush), performed
  // Fix A: every accept advances the bridge-accept clock; it never moves the PCM clock.
  const uint64_t accept2 = source.lastBridgeAcceptMs();
  assert(accept2 > accept1);
  assert(source.lastPcmArrivalMs() == pcmAt);
  // Fix D: a new connection gets its own bridge-accept and a fresh one-shot pcm-first.
  assert(countEvent("bridge-accept") == 2);
  assert(countEvent("pcm-first") == 1);
  mark = fx.frames();
  sendAll(c2, frame(1, pcmPayload(2000, 32)));
  fx.waitFramesSince(mark, 32);
  fx.assertSeq(mark, 2000, 32);
  assert(countEvent("pcm-first") == 2);
  {
    const auto t = timingCopy();
    assert(t.back().first == "pcm-first");
    assert(t[t.size() - 2].first == "bridge-accept" && t[t.size() - 2].second == accept2);
    assert(t.back().second >= accept2);
  }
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

  // 4. `dropped_` is per connection (Issue #1 log analysis): flooding PCM while nothing pulls
  // drops frames, and the next accepted connection starts the counter at 0 again.
  close(c4);  // end the test-3 session
  const uint64_t g5 = fx.pipe.flushGeneration();
  const int c5 = connectLoopback(port);
  fx.waitFlushAfter(g5);  // c5 accepted (flush), performed: the accept reset has happened
  assert(source.droppedFrames() == 0);
  // 240000 frames (5 s at 48 kHz) with the sink not pulling: well past any reasonable ring
  // buffer (the default pipeline buffer is ~250 ms), so the overflow must be dropped.
  sendAll(c5, frame(1, pcmPayload(0, 240000)));
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (source.droppedFrames() == 0) {
      assert(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  assert(source.droppedFrames() > 0);
  const uint64_t g6 = fx.pipe.flushGeneration();
  const int c6 = connectLoopback(port);  // disconnect + reconnect
  expectEof(c5);
  close(c5);
  fx.waitFlushAfter(g6);  // c6 accepted (flush), performed
  assert(source.droppedFrames() == 0);  // per connection, not the lifetime total
  mark = fx.frames();
  sendAll(c6, frame(1, pcmPayload(5000, 32)));
  fx.waitFramesSince(mark, 32);
  fx.assertSeq(mark, 5000, 32);
  assert(source.droppedFrames() == 0);
  std::puts("net_source: drop counter reset on reconnect ok");

  // 5. peak/audio-active secondary signal (Issue #1): a wedged Soloist keeps writing valid but
  // zero-filled PCM frames, which keeps lastPcmArrivalMs() fresh. lastNonSilencePcmMs() must
  // only advance on frames with a peak above kSilenceThreshold, and the per-connection
  // hasReceivedNonSilencePcm() flag must reset on the next accept.
  const uint64_t g7 = fx.pipe.flushGeneration();
  const int c7 = connectLoopback(port);
  expectEof(c6);  // c7 supersedes the still-open test-4 client
  fx.waitFlushAfter(g7);  // c7 accepted (flush), performed
  assert(!source.hasReceivedNonSilencePcm());  // reset per connection
  const uint64_t prevAudible = source.lastNonSilencePcmMs();
  const uint64_t prevActive = source.lastActiveAudioMs();
  assert(prevAudible != 0);  // advanced by the earlier audible frames
  assert(prevActive == prevAudible);
  mark = fx.frames();
  sendAll(c7, frame(1, pcmConst(0, 480)));  // 10 ms of digital silence
  fx.waitFramesSince(mark, 480);
  assert(source.lastNonSilencePcmMs() == prevAudible);  // zero fill does not advance it
  assert(source.lastActiveAudioMs() == prevActive);
  assert(!source.hasReceivedNonSilencePcm());
  assert(source.lastPcmArrivalMs() != 0);  // ... but the arrival clock did advance
  std::this_thread::sleep_for(std::chrono::milliseconds(5));  // distinct steady-clock ms
  sendAll(c7, frame(1, pcmConst(NetSource::kSilenceThreshold + 1, 48)));  // quiet but audible
  fx.waitFramesSince(mark, 480 + 48);
  assert(source.lastNonSilencePcmMs() > prevAudible);
  assert(source.lastActiveAudioMs() == source.lastNonSilencePcmMs());
  assert(source.hasReceivedNonSilencePcm());
  const uint64_t audibleAt = source.lastNonSilencePcmMs();
  // A quiet frame at the threshold itself is still silence (strictly greater than).
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  sendAll(c7, frame(1, pcmConst(NetSource::kSilenceThreshold, 48)));
  fx.waitFramesSince(mark, 480 + 48 + 48);
  assert(source.lastNonSilencePcmMs() == audibleAt);
  assert(source.lastActiveAudioMs() == audibleAt);
  // The audible clock is not reset by an accept; the per-connection flag is.
  const uint64_t g8 = fx.pipe.flushGeneration();
  const int c8 = connectLoopback(port);
  expectEof(c7);
  close(c7);
  fx.waitFlushAfter(g8);  // c8 accepted (flush), performed
  assert(!source.hasReceivedNonSilencePcm());
  assert(source.lastNonSilencePcmMs() == audibleAt);
  assert(source.lastActiveAudioMs() == audibleAt);
  std::puts("net_source: peak/audio-active signal ok");

  // 6. AUDIO_SIGNAL (type 6): phone volume 0 / low volume keeps lastActiveAudioMs fresh
  // independently of the post-gain PCM peak; malformed short bodies are ignored.
  {
    size_t m = fx.frames();
    size_t want = 0;
    auto sendPcm = [&](const std::vector<uint8_t>& payload) {
      sendAll(c8, frame(1, payload));
      want += 48;
      fx.waitFramesSince(m, want);
    };
    auto signal = [](uint16_t pre, uint16_t gain) {
      std::vector<uint8_t> p(4);
      p[0] = static_cast<uint8_t>(pre & 0xff);
      p[1] = static_cast<uint8_t>((pre >> 8) & 0xff);
      p[2] = static_cast<uint8_t>(gain & 0xff);
      p[3] = static_cast<uint8_t>((gain >> 8) & 0xff);
      return frame(6, p);
    };
    const uint64_t activeBefore = source.lastActiveAudioMs();
    const uint64_t nonBefore = source.lastNonSilencePcmMs();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    sendPcm(pcmConst(0, 48));  // zero PCM alone does not advance active
    assert(source.lastActiveAudioMs() == activeBefore);

    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    sendAll(c8, signal(0, 0));  // gain==0: phone muted
    sendPcm(pcmConst(0, 48));
    assert(source.lastActiveAudioMs() > activeBefore);
    assert(source.lastNonSilencePcmMs() == nonBefore);  // post-gain silence stays silence
    const uint64_t activeGain0 = source.lastActiveAudioMs();

    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    sendAll(c8, signal(NetSource::kSilenceThreshold + 1, 500));  // pre-gain peak > threshold
    sendPcm(pcmConst(0, 48));
    assert(source.lastActiveAudioMs() > activeGain0);
    const uint64_t activePre = source.lastActiveAudioMs();

    sendAll(c8, signal(0, 500));  // pre-gain silent + nonzero gain: inactive again
    sendPcm(pcmConst(0, 48));
    assert(source.lastActiveAudioMs() == activePre);

    sendAll(c8, frame(6, std::vector<uint8_t>{1, 2, 3}));  // short signal body ignored
    sendPcm(pcmConst(0, 48));
    assert(source.lastActiveAudioMs() == activePre);

    // Astra m4: AUDIO_SIGNAL keeps zero-filled PCM "active" only while the telemetry is fresh
    // (kAudioSignalFreshMs = 3000 ms). Once type-6 reports stop while zero-filled PCM continues,
    // lastActiveAudioMs_ must stop advancing so the hang detector can see the wedge.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    sendAll(c8, signal(0, 0));  // phone muted, fresh active report
    sendPcm(pcmConst(0, 48));
    const uint64_t freshActive = source.lastActiveAudioMs();
    assert(freshActive > activePre);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));  // still inside the 3 s window
    sendPcm(pcmConst(0, 48));
    const uint64_t withinWindow = source.lastActiveAudioMs();
    assert(withinWindow > freshActive);
    std::this_thread::sleep_for(std::chrono::milliseconds(3000));  // report now stale (> 3.5 s old)
    sendPcm(pcmConst(0, 48));
    assert(source.lastActiveAudioMs() == withinWindow);  // stale report no longer refreshes active
    sendAll(c8, signal(0, 0));  // a fresh report restores the attenuation explanation
    sendPcm(pcmConst(0, 48));
    assert(source.lastActiveAudioMs() > withinWindow);
  }
  std::puts("net_source: AUDIO_SIGNAL active clock ok");

  // 7. META redaction: long title/artist are truncated/redacted in the log (never raw).
  {
    const std::string title = std::string(60, 'T') + "SECRET_TITLE_TOKEN";
    const std::string artist = std::string(60, 'A') + "SECRET_ARTIST_TOKEN";
    const std::string meta = title + "\n" + artist + "\nalbum\ntrack-id";
    const std::string logMark = readTextFile(logPath);
    size_t m = fx.frames();
    sendAll(c8, frame(2, std::vector<uint8_t>(meta.begin(), meta.end())));
    sendAll(c8, frame(1, pcmConst(0, 48)));
    fx.waitFramesSince(m, 48);
    const std::string fresh = readTextFile(logPath).substr(logMark.size());
    assert(fresh.find("net: now playing:") != std::string::npos);
    assert(fresh.find(redactTitle(artist, 40)) != std::string::npos);
    assert(fresh.find(redactTitle(title, 40)) != std::string::npos);
    assert(fresh.find("SECRET_TITLE_TOKEN") == std::string::npos);
    assert(fresh.find("SECRET_ARTIST_TOKEN") == std::string::npos);
  }
  std::puts("net_source: META redaction ok");

  // 8. Non-blocking command send (MSG_DONTWAIT, Astra m5): a bridge that never reads fills the
  // socket. A full send buffer drops commands (EAGAIN/EWOULDBLOCK) without closing, while a
  // partial write must invalidate the connection so a truncated command prefix is never left on
  // the stream. Neither path may block under fdMx_.
  {
    const std::string logMark = readTextFile(logPath);
    auto freshLog = [&] {
      const std::string all = readTextFile(logPath);
      return all.size() >= logMark.size() ? all.substr(logMark.size()) : all;
    };
    const uint64_t g9 = fx.pipe.flushGeneration();
    const int c9 = connectLoopback(port, 512);
    expectEof(c8);
    close(c8);
    fx.waitFlushAfter(g9);
    bool wouldBlock = false;
    bool partial = false;
    for (int i = 0; i < 4000000 && !partial; ++i) {
      source.next();
      if ((i & 16383) == 16383) {
        const std::string fresh = freshLog();
        if (fresh.find("net: command send would block; dropped") != std::string::npos) {
          wouldBlock = true;
          break;
        }
        if (fresh.find("net: partial command write; connection dropped") != std::string::npos) {
          partial = true;
          break;
        }
      }
    }
    assert(wouldBlock || partial);
    if (partial) {
      drainEof(c9);  // the server shutdown/cleared the connection after the partial write
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (freshLog().find("net: bridge disconnected") == std::string::npos) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      source.next();  // clientFd_ is -1: further commands are silent no-ops
      source.previous();
      assert(freshLog().find("net: partial command write; connection dropped") !=
             std::string::npos);
    }
    close(c9);
  }
  std::puts("net_source: MSG_DONTWAIT command send ok");

  running.store(false);
  server.join();
  close(c1);
  close(c6);
  std::puts("all tests passed");
  return 0;
}
