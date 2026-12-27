// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// SoloistLink hardening: slx.id parsing (L5-15), the hang file and the stall escalation
// decision (L5-2), the IPv4-literal warning (L5-4), and redaction of Soloist text in the log
// (L5-11). The network loop is not exercised here: the link points at a closed local port.
#undef NDEBUG
#include <cassert>

#include <dirent.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "platform/platform.hpp"
#include "platform/redact.hpp"
#include "source/net_source.hpp"
#include "source/soloist_link.hpp"

namespace sr {

// Test-only access to SoloistLink's private helpers (it is a friend of SoloistLink).
class SoloistLinkTest {
 public:
  static SoloistCovers& covers(SoloistLink& l) { return *l.covers_; }
  static std::weak_ptr<SoloistCovers> coversWeak(SoloistLink& l) { return l.covers_; }
  static void fetchCover(SoloistLink& l, const std::string& url) { l.fetchCover(url); }
  static const std::string& lastCover(const SoloistLink& l) { return l.lastCover_; }
  static void readSlxId(SoloistLink& l, const char* path) { l.readSlxId(path); }
  static bool publishHangFile(SoloistLink& l, const char* path) { return l.publishHangFile(path); }
  static void handle(SoloistLink& l, const std::string& text) { l.handle(text); }
  static const SoloistLink::SlxId& slxId(const SoloistLink& l) { return l.slxId_; }
  static unsigned stalls(const SoloistLink& l) { return l.consecutiveStalls_.load(); }
  static void setHadFrame(SoloistLink& l, bool v) { l.hadAnyFrameEver_.store(v); }
  static void startConnection(SoloistLink& l) { l.startConnection(); }
  static bool recordDisconnect(SoloistLink& l, ReadOutcome o) { return l.recordDisconnect(o); }
  static bool shouldEscalate(unsigned n, bool hadFrame, bool published) {
    return SoloistLink::shouldEscalate(n, hadFrame, published);
  }
  // Issue #1 silent-but-alive hang detection seams.
  static void setAudioWatch(SoloistLink& l, const PcmArrivalProbe* p, const std::atomic<bool>* muted) {
    l.setAudioWatch(p, muted);
  }
  static void setClock(SoloistLink& l, std::function<uint64_t()> f) { l.nowMs_ = std::move(f); }
  static void setHangPath(SoloistLink& l, const std::string& p) { l.hangPath_ = p; }
  static void setStatus(SoloistLink& l, const std::string& s) { l.lastStatus_ = s; }
  static void setCoreStart(SoloistLink& l, uint64_t t) { l.coreStartMs_ = t; }
  static void timingLog(SoloistLink& l, const char* event, uint64_t at) { l.timingLog(event, at); }
  static void setTimes(SoloistLink& l, uint64_t connectedAt, uint64_t lastTrackChange) {
    l.connectedAtMs_ = connectedAt;
    l.lastTrackChangeMs_ = lastTrackChange;
  }
  static uint64_t lastTrackChange(const SoloistLink& l) { return l.lastTrackChangeMs_; }
  static void detectHang(SoloistLink& l) { l.maybeDetectHang(); }
  static void afterFrameWatch(SoloistLink& l) { l.afterFrameWatch(); }
  static uint64_t lastPlayingTransition(const SoloistLink& l) { return l.lastPlayingTransitionMs_; }
  static uint64_t lastUnmute(const SoloistLink& l) { return l.lastUnmuteMs_; }
  static bool hangPublished(const SoloistLink& l) { return l.hangPublishedThisSession_; }
  static SourceLink linkState(const SoloistLink& l) { return l.link_; }
  // Epoch/hang/backoff regression seams (Slice 2).
  static uint64_t epochStart(const SoloistLink& l) { return l.epochStartMs_; }
  static uint64_t epochFirstConnect(const SoloistLink& l) { return l.epochFirstConnectMs_; }
  static void setEpoch(SoloistLink& l, uint64_t start, uint64_t firstConnect) {
    l.epochStartMs_ = start;
    l.epochFirstConnectMs_ = firstConnect;
  }
  static bool authReady(const SoloistLink& l) { return l.connAuthReady_; }
  static bool epochAuthReady(const SoloistLink& l) { return l.epochAuthReady_; }
  static bool lastAuthReady(const SoloistLink& l) { return l.lastAuthReady_; }
  static bool lastWasPlaying(const SoloistLink& l) { return l.lastWasPlaying_; }
  static void setAuthReady(SoloistLink& l, bool v) {
    l.connAuthReady_ = v;
    l.epochAuthReady_ = v;
  }
  static bool snapshotDisconnect(SoloistLink& l, ReadOutcome o) {
    l.lastAuthReady_ = l.epochAuthReady_;
    l.lastWasPlaying_ = (l.lastStatus_ == "playing");
    return l.recordDisconnect(o);
  }
  static void snapshotDisconnectState(SoloistLink& l) {
    l.lastAuthReady_ = l.epochAuthReady_;
    l.lastWasPlaying_ = (l.lastStatus_ == "playing");
    l.lastStatus_.clear();
  }
  static void syncTick(SoloistLink& l, uint64_t t) { l.lastMonotonicTickMs_ = t; }
  static void onReadTick(SoloistLink& l, uint64_t lag) { l.onReadTick(lag); }
  static uint64_t restResume(const SoloistLink& l) { return l.restResumeMs_; }
  static uint64_t lastMonotonicTick(const SoloistLink& l) { return l.lastMonotonicTickMs_; }
  static uint64_t hangSeq(const SoloistLink& l) { return l.hangSeq_; }
  static bool hadAnyFrame(const SoloistLink& l) { return l.hadAnyFrameEver_.load(); }
  static unsigned hangPublishCount(const SoloistLink& l) { return l.hangPublishCountThisSession_; }
  static uint64_t lastHangPublishMs(const SoloistLink& l) { return l.lastHangPublishMs_; }
  static const std::string& lastPublishedHangId(const SoloistLink& l) {
    return l.lastPublishedHangId_;
  }
  static void clearHangState(SoloistLink& l) { l.clearHangPublishedState(); }
  static int backoffMs(const SoloistLink& l) { return l.backoffMs_.load(); }
  static void setBackoffMs(SoloistLink& l, int v) { l.backoffMs_.store(v); }
  static void setBackoffLcg(SoloistLink& l, uint32_t seed) { l.backoffLcg_ = seed; }
  static int nextBackoffDelay(SoloistLink& l) { return l.nextBackoffDelayMs(); }
  static void noteHealthy(SoloistLink& l) { l.noteHealthy(); }
  static void setHangPublishTime(SoloistLink& l, uint64_t t) { l.lastHangPublishMs_ = t; }
  // Device activity (is_active) seams.
  static bool deviceActive(const SoloistLink& l) { return l.deviceActive_.load(); }
  static uint64_t lastDeviceActive(const SoloistLink& l) { return l.lastDeviceActiveMs_; }
  static bool hangPublishedSilent(const SoloistLink& l) { return l.hangPublishedSilentPlaying_; }
  static bool loggedAuthKeys(const SoloistLink& l) { return l.loggedAuthKeys_; }
  static bool loggedStateKeys(const SoloistLink& l) { return l.loggedStateKeys_; }
  // A socket pair stands in for the WebSocket: commands and get_state are written to fd_.
  static void attachFd(SoloistLink& l, int fd) {
    std::lock_guard<std::mutex> lk(l.wsMx_);
    l.fd_ = fd;
  }
  static void detachFd(SoloistLink& l) {
    std::lock_guard<std::mutex> lk(l.wsMx_);
    l.fd_ = -1;
  }
  static void command(SoloistLink& l, const char* name) { l.command(name); }
  // Stops the run() thread the way ~SoloistLink does (flag, wake the waits, shut the socket) and joins
  // it, so a test block drives the helpers with no live reader. Sends gate on running_ too
  // (sendAllBounded), so the flag is raised again once the thread is gone.
  static void stopWorker(SoloistLink& l) {
    {
      std::lock_guard<std::mutex> lk(l.stopMu_);
      l.running_ = false;
    }
    l.stopCv_.notify_all();
    {
      std::lock_guard<std::mutex> lk(l.wsMx_);
      if (l.fd_ >= 0) ::shutdown(l.fd_, SHUT_RDWR);  // the socket's owner closes it
    }
    if (l.thread_.joinable()) l.thread_.join();
    l.running_ = true;
  }
};

// Fake audio side: a settable last-PCM timestamp, bridge-accept timestamp and "received once" flag.
// It also stores the event-site timing hook SoloistLink installs (setAudioWatch) so a test can
// emit bridge-accept / pcm-first at chosen timestamps.
class FakeProbe final : public PcmArrivalProbe {
 public:
  uint64_t lastPcmArrivalMs() const override { return last.load(); }
  uint64_t lastBridgeAcceptMs() const override { return accept.load(); }
  bool hasEverReceivedPcm() const override { return ever.load(); }
  uint64_t lastNonSilencePcmMs() const override { return nonSilence.load(); }
  uint64_t lastActiveAudioMs() const override {
    const uint64_t a = active.load();
    return a != 0 ? a : nonSilence.load();
  }
  void setTimingHook(TimingHook fn) const override {
    std::lock_guard<std::mutex> lk(hookMx);
    hook = std::move(fn);
  }
  void emit(const char* event, uint64_t atMs) {
    TimingHook fn;
    {
      std::lock_guard<std::mutex> lk(hookMx);
      fn = hook;
    }
    if (fn) fn(event, atMs);
  }
  bool hasHook() const {
    std::lock_guard<std::mutex> lk(hookMx);
    return bool(hook);
  }
  std::atomic<uint64_t> last{0};
  std::atomic<uint64_t> accept{0};
  std::atomic<bool> ever{false};
  std::atomic<uint64_t> nonSilence{0};  // last audible frame; 0 = none (silence detection off)
  std::atomic<uint64_t> active{0};      // AUDIO_SIGNAL/peak-active override; 0 falls back to nonSilence
  mutable std::mutex hookMx;
  mutable TimingHook hook;
};

}  // namespace sr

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
  ~TempDirGuard() {
    if (!root.empty()) removeTree(root);
  }
};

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

std::string readAll(const std::string& path) {
  std::string out;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return out;
  char buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
  std::fclose(f);
  return out;
}

void writeFile(const std::string& path, const std::string& data) {
  FILE* f = std::fopen(path.c_str(), "wb");
  assert(f != nullptr);
  assert(std::fwrite(data.data(), 1, data.size(), f) == data.size());
  std::fclose(f);
}

bool fileExists(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0;
}

size_t countOf(const std::string& hay, const std::string& needle) {
  size_t count = 0;
  for (size_t p = hay.find(needle); p != std::string::npos; p = hay.find(needle, p + needle.size()))
    ++count;
  return count;
}

// A 70-byte 1x1 RGBA PNG: decodeCover uses stb_image compiled with STBI_ONLY_PNG /
// STBI_ONLY_JPEG. Generated via `python3 -c 'import zlib,struct; ...'` so the IHDR
// width/height/colorType, IDAT zlib-deflated scanline + chunk CRCs and IEND are all
// valid. Content is one opaque red pixel.
std::string tinyPng() {
  static const unsigned char kPng[] = {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
      0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4,
      0x89, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0xF8, 0xCF, 0xC0, 0xF0,
      0x1F, 0x00, 0x05, 0x00, 0x01, 0xFF, 0x89, 0x99, 0x3D, 0x1D, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
      0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
  };
  return std::string(reinterpret_cast<const char*>(kPng), sizeof kPng);
}

// Stands in for net::httpGet in the cover tests: records each URL asked for, and blocks the
// download until release() (a closed gate keeps the worker inside its download).
class Gate {
 public:
  void enter(const std::string& url) {
    std::unique_lock<std::mutex> lk(mu_);
    seen_.push_back(url);
    cv_.notify_all();
    cv_.wait(lk, [this] { return open_; });
  }
  void release() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      open_ = true;
    }
    cv_.notify_all();
  }
  bool waitSeen(size_t n, int ms) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, std::chrono::milliseconds(ms), [this, n] { return seen_.size() >= n; });
  }
  std::vector<std::string> seen() {
    std::lock_guard<std::mutex> lk(mu_);
    return seen_;
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool open_ = false;
  std::vector<std::string> seen_;
};

// Counts the covers delivered to it (the decoded image, once per successful delivery).
class CoverSink final : public MetadataSink {
 public:
  void onNowPlaying(const NowPlaying&) override {}
  void onCoverArt(const std::vector<uint8_t>&) override { ++delivered; }
  std::atomic<int> delivered{0};
};

bool waitFor(const std::function<bool()>& pred, int ms) {
  for (int waited = 0; waited < ms; waited += 5) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return pred();
}

bool inflightNow(sr::SoloistCovers& c) {
  std::lock_guard<std::mutex> lk(c.mu);
  return c.inflight;
}

const char* const kCoverUrl = "https://img.example/c.jpg";

// A playing frame with one track ("Song" by "Band", cover kCoverUrl). `top` is top-level members
// ending in a comma (or empty); `stateExtra` is members ending in a comma, placed inside "state".
std::string playFrame(const std::string& top = "", const std::string& stateExtra = "") {
  return "{" + top + R"("state":{)" + stateExtra +
         R"("status":"playing","item":{"name":"Song","uri":"spotify:track:9","decorations":{)"
         R"("creators":[{"name":"Band"}],"visual_identity":{"cover":[{"size":"default","url":"https://img.example/c.jpg"}]}}}})" +
         "}";
}

// Every WebSocket text frame written to fd so far. Client frames are masked; these payloads are short.
std::vector<std::string> drainFrames(int fd) {
  std::string buf;
  for (;;) {
    pollfd pf{fd, POLLIN, 0};
    if (::poll(&pf, 1, 5) <= 0) break;
    char tmp[1024];
    const ssize_t r = ::recv(fd, tmp, sizeof tmp, MSG_DONTWAIT);
    if (r <= 0) break;
    buf.append(tmp, size_t(r));
  }
  std::vector<std::string> out;
  size_t p = 0;
  while (p + 2 <= buf.size()) {
    size_t len = size_t(uint8_t(buf[p + 1]) & 0x7f);
    size_t hdr = 2;
    if (len == 126) {
      if (p + 4 > buf.size()) break;
      len = (size_t(uint8_t(buf[p + 2])) << 8) | size_t(uint8_t(buf[p + 3]));
      hdr = 4;
    }
    if (p + hdr + 4 + len > buf.size()) break;
    const size_t mask = p + hdr;
    std::string payload(len, '\0');
    for (size_t i = 0; i < len; ++i)
      payload[i] = char(uint8_t(buf[p + hdr + 4 + i]) ^ uint8_t(buf[mask + i % 4]));
    out.push_back(payload);
    p += hdr + 4 + len;
  }
  return out;
}

// Counts what a link tells its metadata sinks.
class RecordingSink final : public MetadataSink {
 public:
  void onNowPlaying(const NowPlaying& np) override {
    if (np.title.empty()) ++cleared;
    else ++nowPlaying;
  }
  void onPlaybackState(bool playing) override {
    if (playing) ++playingOn;
    else ++playingOff;
  }
  void onCoverArt(const std::vector<uint8_t>&) override { ++covers; }
  std::atomic<int> nowPlaying{0}, cleared{0}, playingOn{0}, playingOff{0}, covers{0};
};

// Records each cover URL asked for and answers at once with the tiny PNG.
class FetchLog {
 public:
  FetchLog() {
    const std::string png = tinyPng();
    bytes_.assign(png.begin(), png.end());
  }
  std::vector<uint8_t> fetch(const std::string& url) {
    std::lock_guard<std::mutex> lk(mu_);
    urls_.push_back(url);
    return bytes_;
  }
  size_t count() {
    std::lock_guard<std::mutex> lk(mu_);
    return urls_.size();
  }

 private:
  std::mutex mu_;
  std::vector<std::string> urls_;
  std::vector<uint8_t> bytes_;
};

}  // namespace

int main() {
  sr::gLogLevelAtomic.store(int(sr::LogLevel::Debug));  // tests assert timing/diag/per-cmd debug lines
  const std::string dir = makeTempDir("soloist_link_test");
  assert(!dir.empty());
  TempDirGuard guard{dir};
  assert(::chdir(dir.c_str()) == 0);
  // The host log is ./.radio305/radio305.log, resolved on the first log call (after the chdir).
  assert(::mkdir((dir + "/.radio305").c_str(), 0700) == 0);
  const std::string logPath = dir + "/.radio305/radio305.log";
  const std::string slxPath = dir + "/slx.id";  // a temp stand-in for /data/soloist/slx.id
  const std::string hangPath = dir + "/hang";   // a temp stand-in for /data/soloist/hang

  {
    // Port 1 is closed, so run() only loops on reconnect backoff; nothing reaches the network.
    SoloistLink link("127.0.0.1:1", "", "", {});

    // L5-4: a literal address logs no IPv4 warning.
    assert(readAll(logPath).find("must be an IPv4 literal") == std::string::npos);

    // L5-4: a hostname warns once, at construction.
    SoloistLink named("localhost:9090", "", "", {});
    const std::string warnLog = readAll(logPath);
    assert(warnLog.find("soloist_ws: host 'localhost' must be an IPv4 literal") != std::string::npos);
    assert(countOf(warnLog, "must be an IPv4 literal") == 1);

    // L5-15: an absent slx.id leaves the identity invalid, every field reset.
    SoloistLinkTest::readSlxId(link, slxPath.c_str());
    {
      const auto& id = SoloistLinkTest::slxId(link);
      assert(!id.valid);
      assert(id.pid == 0 && id.comm.empty() && id.start_sec == 0 && id.start_usec == 0);
    }

    // L5-15: a well-formed file (CRLF, reordered, extra and malformed-looking lines) is read.
    writeFile(slxPath, "pid=4242\ncomm=payload.elf\nstart_sec=1700000000\nstart_usec=123456\n");
    SoloistLinkTest::readSlxId(link, slxPath.c_str());
    {
      const auto& id = SoloistLinkTest::slxId(link);
      assert(id.valid);
      assert(id.pid == 4242);
      assert(id.comm == "payload.elf");
      assert(id.start_sec == 1700000000LL);
      assert(id.start_usec == 123456LL);
    }
    writeFile(slxPath, "start_usec=5\r\nfoo=bar\r\ncomm=x y\r\nnot a pair\r\npid=7\r\nstart_sec=0\r\n");
    SoloistLinkTest::readSlxId(link, slxPath.c_str());
    {
      const auto& id = SoloistLinkTest::slxId(link);
      assert(id.valid);
      assert(id.pid == 7);
      assert(id.comm == "x y");
      assert(id.start_sec == 0 && id.start_usec == 5);
    }

    // L5-15: junk, a missing key, bad or out-of-range values and control bytes are all invalid.
    const char* const bad[] = {
        "this is junk\n\x01\x02 nothing useful\n",
        "pid=12\ncomm=ok\nstart_sec=1\n",                  // start_usec missing
        "pid=abc\ncomm=ok\nstart_sec=1\nstart_usec=2\n",   // pid not a number
        "pid=0\ncomm=ok\nstart_sec=1\nstart_usec=2\n",     // pid must be positive
        "pid=3\ncomm=\nstart_sec=1\nstart_usec=2\n",       // empty comm
        "pid=3\ncomm=bad\x07\nstart_sec=1\nstart_usec=2\n",  // control byte in comm
        "pid=3\ncomm=ok\nstart_sec=-1\nstart_usec=2\n",    // negative start time
    };
    for (const char* text : bad) {
      writeFile(slxPath, text);
      SoloistLinkTest::readSlxId(link, slxPath.c_str());
      assert(!SoloistLinkTest::slxId(link).valid);
    }

    // L5-15: the read is bounded at 256 bytes. Exactly 256 is accepted, 257 is refused.
    const std::string base = "pid=9\ncomm=c\nstart_sec=1\nstart_usec=2\n";  // 38 bytes
    const std::string exact = base + "x=" + std::string(256 - base.size() - 3, 'y') + "\n";
    const std::string over = base + "x=" + std::string(257 - base.size() - 3, 'y') + "\n";
    assert(exact.size() == 256 && over.size() == 257);
    writeFile(slxPath, exact);
    SoloistLinkTest::readSlxId(link, slxPath.c_str());
    assert(SoloistLinkTest::slxId(link).valid);
    writeFile(slxPath, over);
    SoloistLinkTest::readSlxId(link, slxPath.c_str());
    assert(!SoloistLinkTest::slxId(link).valid);

    // L5-15: a file that disappears makes the identity invalid again (a fresh read, no stale data).
    writeFile(slxPath, "pid=4242\ncomm=payload.elf\nstart_sec=1\nstart_usec=2\n");
    SoloistLinkTest::readSlxId(link, slxPath.c_str());
    assert(SoloistLinkTest::slxId(link).valid);
    assert(::unlink(slxPath.c_str()) == 0);
    SoloistLinkTest::readSlxId(link, slxPath.c_str());
    assert(!SoloistLinkTest::slxId(link).valid);

    // L5-2: no stall has been counted before any connection.
    assert(SoloistLinkTest::stalls(link) == 0);

    // L5-2 hang file: refuses without a valid slx.id (and writes nothing).
    assert(!SoloistLinkTest::publishHangFile(link, hangPath.c_str()));
    assert(!fileExists(hangPath));

    // L5-2 hang file: with a valid slx.id it writes the identity and the reason, within 256 bytes.
    writeFile(slxPath, "pid=4242\ncomm=payload.elf\nstart_sec=1700000000\nstart_usec=123456\n");
    SoloistLinkTest::readSlxId(link, slxPath.c_str());
    assert(SoloistLinkTest::publishHangFile(link, hangPath.c_str()));
    const std::string hang = readAll(hangPath);
    assert(!hang.empty() && hang.size() <= 256);
    assert(hang.find("writer=radio305-core pid=" + std::to_string(::getpid()) + "\n") != std::string::npos);
    assert(hang.find("slx_pid=4242 slx_comm=payload.elf\n") != std::string::npos);
    assert(hang.find("slx_start_sec=1700000000 slx_start_usec=123456\n") != std::string::npos);
    assert(hang.find("reason=ws-stall\n") != std::string::npos);
    assert(hang.find("hang_id=" + std::to_string(::getpid()) + "-") != std::string::npos);
    // A successful direct publish marks the session and records the id/sequence.
    assert(SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::hangPublishCount(link) == 1);
    assert(!SoloistLinkTest::lastPublishedHangId(link).empty());

    // L5-2 escalation, scripted across reconnects. Each pass is one connection: startConnection()
    // as run() does on upgrade, then recordDisconnect() as run() does when it ends, and the
    // publish when that asks for it (publishHangFile with a temp path). A new slx pid re-arms the
    // per-process state first.
    {
      writeFile(slxPath, "pid=4343\ncomm=payload.elf\nstart_sec=1700000200\nstart_usec=1\n");
      SoloistLinkTest::readSlxId(link, slxPath.c_str());
      assert(!SoloistLinkTest::hangPublished(link));
      assert(!SoloistLinkTest::authReady(link));
      const std::string scripted = dir + "/hang-scripted";
      int publishCalls = 0;
      auto connectionsStall = [&](int count) {
        for (int conn = 0; conn < count; ++conn) {
          SoloistLinkTest::startConnection(link);
          SoloistLinkTest::setAuthReady(link, true);  // authenticated earlier in the session
          if (SoloistLinkTest::snapshotDisconnect(link, ReadOutcome::WsStallTimeout)) {
            ++publishCalls;
            SoloistLinkTest::publishHangFile(link, scripted.c_str());
          }
        }
      };
      // Soloist never answered: three stalls must not publish.
      SoloistLinkTest::setHadFrame(link, false);
      connectionsStall(3);
      assert(publishCalls == 0);
      assert(!fileExists(scripted));
      assert(SoloistLinkTest::stalls(link) == 3);

      // Soloist answers once (in run() a complete frame sets the flag and ends the streak; here a
      // non-stall end stands in for the reset), then three silent reconnects.
      SoloistLinkTest::recordDisconnect(link, ReadOutcome::PeerClosed);
      assert(SoloistLinkTest::stalls(link) == 0);
      SoloistLinkTest::setHadFrame(link, true);
      connectionsStall(3);
      assert(publishCalls == 1);  // exactly once, on the 3rd stall
      assert(SoloistLinkTest::stalls(link) == 3);
      assert(fileExists(scripted));
      assert(SoloistLinkTest::hangPublished(link));
      assert(SoloistLinkTest::hangPublishCount(link) == 1);

      // Lifetime-scoped within the cooldown: startConnection() does not clear the flag, and a 4th
      // silent reconnect does NOT publish again immediately (sr-launch owns the evidence).
      connectionsStall(1);
      assert(publishCalls == 1);
      assert(SoloistLinkTest::stalls(link) == 4);  // the streak still counts
    }

    // L5-11 / redaction: the server's error text (secrets, URLs) never reaches the log; only the
    // fixed error class does.
    SoloistLinkTest::handle(
        link, R"({"type":"error","message":"token=SECRET-XYZ at https://evil.example/x"})");
    const std::string errLog = readAll(logPath);
    const std::string errName = soloistErrName(SoloistErr::Server);
    assert(errLog.find("soloist: error [" + errName + "]") != std::string::npos);
    assert(errLog.find("SECRET-XYZ") == std::string::npos);
    assert(errLog.find("evil.example") == std::string::npos);

    // Redaction: a long title is cut for the log (redactTitle, 40); the raw title is not logged.
    const std::string longTitle(60, 'T');
    const std::string np = std::string(R"({"state":{"item":{"name":")") + longTitle +
                           R"(","decorations":{"creators":[{"name":"Band"}]}}}})";
    SoloistLinkTest::handle(link, np);
    const std::string npLog = readAll(logPath);
    assert(npLog.find("soloist: now playing: Band - " + redactTitle(longTitle, 40)) != std::string::npos);
    assert(npLog.find(longTitle) == std::string::npos);
  }

  // Issue #1 silent-but-alive hang detection: status=playing + no PCM publishes the hang file once
  // (Stalled on the wheel); cold-start processes that never produce PCM are covered by the process
  // epoch, and a new slx.id re-arms detection for the new process.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    // Let run() reach its reconnect backoff (it only writes link_ at start, then not until 45 s).
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-hang.id";
    const std::string hang = dir + "/hang-silent";
    uint64_t now = 880000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=4242\ncomm=payload.elf\nstart_sec=1700000000\nstart_usec=123456\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    assert(SoloistLinkTest::slxId(link).valid);
    assert(SoloistLinkTest::epochStart(link) == now);
    SoloistLinkTest::setStatus(link, "playing");
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);

    // Never received PCM: still inside this epoch's startup grace, never trips.
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link));
    assert(!fileExists(hang));
    now += 30000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // PCM has arrived once (in this epoch); 61 s of silence while playing trips.
    now = 1000000;
    SoloistLinkTest::syncTick(link, now);
    probe.last.store(now - 61000);
    probe.ever.store(true);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::linkState(link) == SourceLink::Stalled);
    assert(fileExists(hang));
    const std::string text = readAll(hang);
    assert(text.find("reason=silent-playing\n") != std::string::npos);
    assert(text.find("slx_pid=4242 slx_comm=payload.elf\n") != std::string::npos);
    assert(text.find("hang_id=") != std::string::npos);
    const std::string tripLog = readAll(logPath);
    assert(tripLog.find("soloist: status=playing but no PCM for 61000 ms; publishing hang report") !=
           std::string::npos);
    assert(tripLog.find("soloist: link stalled") != std::string::npos);

    // Bounded re-publish: inside the 75 s cooldown a second pass does not rewrite the file.
    assert(::unlink(hang.c_str()) == 0);
    now += 60000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(!fileExists(hang));

    // The same slx.id again names the same process: still published, still no new file.
    SoloistLinkTest::readSlxId(link, slx.c_str());
    assert(SoloistLinkTest::hangPublished(link));
    SoloistLinkTest::detectHang(link);
    assert(!fileExists(hang));

    // A restarted slx (new pid in slx.id) starts a new epoch and re-arms detection; the startup
    // grace holds the trip for kStartupGraceMs after the change even though the dead process's PCM
    // clock is stale.
    writeFile(slx, "pid=5252\ncomm=payload.elf\nstart_sec=1700000100\nstart_usec=1\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    assert(SoloistLinkTest::slxId(link).valid);
    assert(!SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::epochStart(link) == now);
    SoloistLinkTest::setStatus(link, "playing");
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    probe.last.store(now - 61000);  // stale PCM from the previous epoch
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));  // inside new epoch grace
    now += 61000;  // past the 60 s epoch grace, still no PCM in the new epoch
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link));
    assert(fileExists(hang));
    assert(readAll(hang).find("slx_pid=5252") != std::string::npos);
  }

  // Issue #1 gates: threshold, startup grace, track-change grace, status and input (muted) each
  // suppress the trip on their own; the diagnostic line logs the no-PCM duration before the trip.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // run() past its initial link_ write
    const std::string slx = dir + "/slx-gates.id";
    const std::string hang = dir + "/hang-gates";
    uint64_t now = 4800000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=77\ncomm=payload.elf\nstart_sec=1\nstart_usec=2\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    assert(SoloistLinkTest::epochStart(link) == 4800000);
    now = 5000000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setStatus(link, "playing");
    probe.ever.store(true);

    // Threshold not met: last PCM 10 s ago, epoch/connection and track long ago.
    probe.last.store(now - 10000);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // Startup grace: first connect of this slx epoch 5 s ago (anchored to epochFirstConnectMs_,
    // not connectedAtMs_).
    now -= 5000;
    SoloistLinkTest::startConnection(link);
    assert(SoloistLinkTest::epochFirstConnect(link) == now);
    now += 5000;
    probe.last.store(now - 61000);
    SoloistLinkTest::setTimes(link, now - 5000, now - 60000);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // Past the epoch's startup grace now; track-change grace: a new track 2 s ago.
    now += 60000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setTimes(link, now - 120000, now - 2000);
    probe.last.store(now - 61000);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // track_changed events restart the grace window.
    now = 6000000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::handle(link, R"({"type":"track_changed"})");
    assert(SoloistLinkTest::lastTrackChange(link) == now);
    probe.last.store(now - 61000);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // Status not playing: a paused Soloist claims no audio.
    SoloistLinkTest::handle(link, R"({"state":{"status":"paused"}})");
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    probe.last.store(now - 61000);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // Spotify is not the active input (another input tuned): NetSource muted. The status
    // transition to playing stamped the resume grace; let it expire (10 s) before testing mute.
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    now += 10000;
    muted.store(true);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // Unmuted and still playing with no PCM -> now it trips.
    muted.store(false);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
    assert(readAll(hang).find("reason=silent-playing\n") != std::string::npos);

    // Diagnostic line: the no-PCM duration and the threshold, before any trip.
    const std::string diag = readAll(logPath);
    assert(diag.find("soloist: diag: status=playing, no PCM for 71000 ms") != std::string::npos);
    assert(diag.find("hang detect threshold 35000 ms") != std::string::npos);
  }

  // Fix 2a: resume-after-pause. A long legitimate pause leaves lastPcm stale; the transition back
  // to playing stamps a 10 s resume grace during which silence must not trip.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-resume.id";
    const std::string hang = dir + "/hang-resume";
    uint64_t now = 7800000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=101\ncomm=payload.elf\nstart_sec=10\nstart_usec=20\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    now = 8000000;
    SoloistLinkTest::syncTick(link, now);
    probe.ever.store(true);

    // Paused for a long time: stale PCM, old connection and track. The frame-tail watch samples
    // the unmuted input once (no trip: paused).
    SoloistLinkTest::handle(link, R"({"state":{"status":"paused"}})");
    probe.last.store(now - 120000);
    SoloistLinkTest::setTimes(link, now - 60000, now - 60000);
    SoloistLinkTest::afterFrameWatch(link);  // wasMuted_ true -> false: unmute grace starts
    assert(SoloistLinkTest::lastUnmute(link) == now);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // 20 s later the unmute grace is long over; resume playing with the stale PCM still old.
    now += 20000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    probe.last.store(now - 120000);
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    assert(SoloistLinkTest::lastPlayingTransition(link) == now);

    SoloistLinkTest::detectHang(link);  // just resumed: grace holds
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    now += 9000;  // still inside the 10 s resume grace
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    now += 2000;  // 11 s since resume, PCM still stale: now it trips
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
    assert(readAll(hang).find("reason=silent-playing\n") != std::string::npos);
  }

  // Fix 2b: return to Spotify (muted true -> false) even while already "playing" gives a 10 s
  // unmute grace; before it, a long silence must not trip.
  {
    FakeProbe probe;
    std::atomic<bool> muted{true};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-unmute.id";
    const std::string hang = dir + "/hang-unmute";
    uint64_t now = 8800000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=102\ncomm=payload.elf\nstart_sec=30\nstart_usec=40\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    now = 9000000;
    SoloistLinkTest::syncTick(link, now);
    probe.ever.store(true);
    probe.last.store(now - 120000);
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    SoloistLinkTest::setTimes(link, now - 60000, now - 60000);
    SoloistLinkTest::afterFrameWatch(link);  // muted: no unmute edge, no trip
    assert(SoloistLinkTest::lastUnmute(link) == 0);
    now += 60000;  // a long time on another input; the resume grace is long over
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    muted.store(false);
    SoloistLinkTest::afterFrameWatch(link);  // true -> false: unmute grace starts now
    assert(SoloistLinkTest::lastUnmute(link) == now);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    now += 9000;  // inside the unmute grace
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    now += 2000;  // 11 s since the unmute, PCM still stale: trips
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
  }

  // Fix 1: hang detection runs only AFTER the frame's state is applied. A track_changed frame
  // arriving when the 35 s silence is already due grants its track-change grace instead of
  // tripping on the stale pre-frame state.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-order.id";
    const std::string hang = dir + "/hang-order";
    uint64_t now = 9800000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=103\ncomm=payload.elf\nstart_sec=50\nstart_usec=60\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    now = 10000000;
    SoloistLinkTest::syncTick(link, now);
    probe.ever.store(true);
    SoloistLinkTest::setTimes(link, now - 60000, now - 60000);

    // Sample the unmuted input once while paused so the unmute grace is in the past.
    SoloistLinkTest::handle(link, R"({"state":{"status":"paused"}})");
    SoloistLinkTest::afterFrameWatch(link);  // no trip: paused
    now += 20000;
    SoloistLinkTest::syncTick(link, now);
    // Resume playing, then let resume and unmute graces expire with no frames arriving and PCM
    // stale: the pre-frame state is now trip-worthy.
    probe.last.store(now - 61000);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    now += 20000;  // resume grace (10 s) over; unmute was 40 s ago
    SoloistLinkTest::syncTick(link, now);

    // The frame that arrives is a track change: handle() refreshes lastTrackChangeMs_, and the
    // post-frame watch therefore sees the grace rather than tripping on the old state.
    SoloistLinkTest::handle(link, R"({"type":"track_changed"})");
    assert(SoloistLinkTest::lastTrackChange(link) == now);
    SoloistLinkTest::afterFrameWatch(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    now += 4000;  // inside the 5 s track-change grace
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    now += 2000;  // 6 s after the track change, PCM still stale: now it trips
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
  }

  // Bug A: a published Stalled must not stick when audio recovers (Soloist healed on its own or
  // sr-launch restarted it without the WebSocket dropping). Fresh PCM clears the link to Ready and
  // the recovered hang file is unlinked if it still names our hang_id (Astra B3).
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-stalled-clear.id";
    const std::string hang = dir + "/hang-stalled-clear";
    uint64_t now = 11800000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=201\ncomm=payload.elf\nstart_sec=70\nstart_usec=80\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    now = 12000000;
    SoloistLinkTest::syncTick(link, now);
    probe.ever.store(true);
    SoloistLinkTest::setStatus(link, "playing");
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    probe.last.store(now - 61000);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::linkState(link) == SourceLink::Stalled);
    assert(fileExists(hang));

    // Still-stale PCM (61 s old) does not clear it: the frame-tail watch leaves Stalled alone.
    SoloistLinkTest::afterFrameWatch(link);
    assert(SoloistLinkTest::linkState(link) == SourceLink::Stalled);

    // PCM arrived 1 s ago: audio recovered, the link goes back to Ready and the hang file is
    // unlinked (matching hang_id) / session state is reset for a later wedge.
    probe.last.store(now - 1000);
    SoloistLinkTest::afterFrameWatch(link);
    assert(SoloistLinkTest::linkState(link) == SourceLink::Ready);
    assert(!SoloistLinkTest::hangPublished(link));
    assert(!fileExists(hang));
    assert(readAll(logPath).find("soloist: audio resumed; link back to Ready") != std::string::npos);
  }

  // Bug A follow-up: fresh PCM clears Stalled only while the status is playing. If a pause
  // transition is in flight when the PCM arrives, the link must stay Stalled (not mis-show
  // Ready over a paused stream); the next PCM with playing clears it.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-stalled-paused.id";
    const std::string hang = dir + "/hang-stalled-paused";
    uint64_t now = 12800000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=211\ncomm=payload.elf\nstart_sec=71\nstart_usec=81\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    now = 13000000;
    SoloistLinkTest::syncTick(link, now);
    probe.ever.store(true);
    SoloistLinkTest::setStatus(link, "playing");
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    probe.last.store(now - 61000);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::linkState(link) == SourceLink::Stalled);

    // Fresh PCM while paused: Stalled stays, no "audio resumed" clear.
    const size_t before = countOf(readAll(logPath), "audio resumed; link back to Ready");
    SoloistLinkTest::setStatus(link, "paused");
    probe.last.store(now - 1000);
    SoloistLinkTest::afterFrameWatch(link);
    assert(SoloistLinkTest::linkState(link) == SourceLink::Stalled);
    assert(countOf(readAll(logPath), "audio resumed; link back to Ready") == before);

    // Playing again with fresh PCM: now it clears to Ready.
    SoloistLinkTest::setStatus(link, "playing");
    probe.last.store(now - 1000);
    SoloistLinkTest::afterFrameWatch(link);
    assert(SoloistLinkTest::linkState(link) == SourceLink::Ready);
  }

  // Bug B: a restarted slx that keeps the WebSocket up (no reconnect, so readSlxId() never ran
  // again) is caught by the periodic slx.id re-read in afterFrameWatch: the new pid re-arms the
  // per-process hang flag and starts a new epoch.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-rearm.id";
    const std::string hang = dir + "/hang-rearm";
    uint64_t now = 13800000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=301\ncomm=payload.elf\nstart_sec=90\nstart_usec=100\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    now = 14000000;
    SoloistLinkTest::syncTick(link, now);
    probe.ever.store(true);
    SoloistLinkTest::setStatus(link, "playing");
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    probe.last.store(now - 61000);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link));

    // A frame anchors the periodic check (same pid: no re-arm); PCM stays stale, no Stalled clear.
    SoloistLinkTest::afterFrameWatch(link);
    assert(SoloistLinkTest::hangPublished(link));

    // sr-launch restarts slx under a new pid; the WebSocket never dropped.
    writeFile(slx, "pid=302\ncomm=payload.elf\nstart_sec=91\nstart_usec=101\n");
    now += 11000;  // past the 10 s periodic re-read
    SoloistLinkTest::afterFrameWatch(link);
    assert(!SoloistLinkTest::hangPublished(link));  // re-armed for the new process
    assert(SoloistLinkTest::slxId(link).pid == 302);
    assert(SoloistLinkTest::epochStart(link) == now);
  }

  // Fix B (slx-restart-grace): the periodic readSlxId in afterFrameWatch runs BEFORE the hang
  // evaluation, and a new slx pid/start starts a fresh epoch. The dead process's PCM clock is
  // 300 s stale, yet the new process is not judged on it: no trip for kStartupGraceMs after the
  // change, then a trip once the grace elapses with still no PCM.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-restart-grace.id";
    const std::string hang = dir + "/hang-restart-grace";
    uint64_t now = 15000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=401\ncomm=payload.elf\nstart_sec=110\nstart_usec=120\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    probe.ever.store(true);
    probe.last.store(now - 300000);  // the dead slx's stale PCM clock
    SoloistLinkTest::setTimes(link, now - 60000, now - 60000);

    // sr-launch restarts slx under a new pid; the WebSocket never dropped. The playing frame and
    // the frame-tail watch are processed immediately: the pid change must be seen first.
    writeFile(slx, "pid=402\ncomm=payload.elf\nstart_sec=111\nstart_usec=121\n");
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    SoloistLinkTest::afterFrameWatch(link);
    assert(SoloistLinkTest::slxId(link).pid == 402);
    assert(SoloistLinkTest::epochStart(link) == now);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // Inside kStartupGraceMs (60 s) after the pid change: silence must not trip.
    now += 59000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // Past the 60 s grace with still no PCM in this epoch: now it trips for the new process.
    now += 2000;
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
    assert(readAll(hang).find("slx_pid=402") != std::string::npos);
    // Fix D: the restart timing line was emitted.
    assert(readAll(logPath).find("soloist: timing: slx-pid t=") != std::string::npos);
    assert(readAll(logPath).find("soloist: timing: status-playing t=") != std::string::npos);
  }

  // Fix B (diag-respects-grace): the periodic "no PCM for N ms" diagnostic line also waits for
  // the restart grace, so a restarted slx never logs the dead process's stale silence.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-diag-grace.id";
    const std::string hang = dir + "/hang-diag-grace";
    uint64_t now = 16000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=501\ncomm=payload.elf\nstart_sec=130\nstart_usec=140\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    probe.ever.store(true);
    probe.last.store(now - 300000);
    SoloistLinkTest::setTimes(link, now - 60000, now - 60000);

    writeFile(slx, "pid=502\ncomm=payload.elf\nstart_sec=131\nstart_usec=141\n");
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    SoloistLinkTest::afterFrameWatch(link);
    assert(!SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::epochStart(link) == now);

    const size_t diagBefore = countOf(readAll(logPath), "soloist: diag: status=playing");
    now += 15000;  // past kDiagAfterMs (15 s) but inside the 60 s restart grace
    SoloistLinkTest::detectHang(link);
    now += 10000;
    SoloistLinkTest::detectHang(link);
    assert(countOf(readAll(logPath), "soloist: diag: status=playing") == diagBefore);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    now += 36000;  // 61 s after the pid change: grace over, diag and trip fire
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(countOf(readAll(logPath), "soloist: diag: status=playing") == diagBefore + 1);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
  }

  // Fix B (cold-start-stale-pcm): a cold start with a stale PCM clock and no bridge accept holds
  // the full 60 s startup grace; the first new PCM then has its own 35 s arrival threshold.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-cold-start.id";
    const std::string hang = dir + "/hang-cold-start";
    uint64_t now = 17000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=601\ncomm=payload.elf\nstart_sec=150\nstart_usec=160\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    assert(SoloistLinkTest::epochStart(link) == now);
    SoloistLinkTest::setStatus(link, "playing");
    probe.ever.store(true);
    probe.last.store(now - 300000);  // stale PCM from before this connection
    probe.accept.store(0);           // no bridge accept yet
    SoloistLinkTest::setTimes(link, now, now);

    // 59 s after epoch start (no accept, no PCM): inside the 60 s grace, no trip.
    now += 59000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // At 61 s the first PCM of this epoch arrives before the next evaluation.
    now += 2000;
    probe.last.store(now);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // Past the original grace, fresh PCM holds the trip off for its 35 s arrival threshold.
    now += 30000;  // 30 s since the first PCM
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    now += 31000;  // 61 s since the first PCM: PCM stale -> trip
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
  }

  // Fix B (cold-start-no-pcm): the control for the case above: no PCM at all for 61 s after a
  // cold start with no bridge accept trips once the 60 s grace has elapsed.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-cold-start-nopcm.id";
    const std::string hang = dir + "/hang-cold-start-nopcm";
    uint64_t now = 18000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=602\ncomm=payload.elf\nstart_sec=151\nstart_usec=161\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    SoloistLinkTest::setStatus(link, "playing");
    probe.ever.store(true);
    probe.last.store(now - 300000);
    probe.accept.store(0);
    SoloistLinkTest::setTimes(link, now, now);

    now += 59000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    now += 2000;  // 61 s: grace over, still no PCM -> trip
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
  }

  // Issue #1 peak/audio-active secondary hang trigger (slx-silence-hang-fires): Soloist wedged
  // writing valid zero-filled PCM. lastPcmArrivalMs is fresh (arrival detector quiet), but no
  // active frame for 65 s while playing -> the silence trigger trips the same hang, once.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-silence-hang.id";
    const std::string hang = dir + "/hang-silence-hang";
    uint64_t now = 19800000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=701\ncomm=payload.elf\nstart_sec=170\nstart_usec=180\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    now = 20000000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setStatus(link, "playing");
    probe.ever.store(true);
    probe.last.store(now);                // zero-filled frames keep the arrival clock fresh
    probe.nonSilence.store(now - 65000);  // last active frame 65 s ago
    probe.accept.store(now - 120000);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);

    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::linkState(link) == SourceLink::Stalled);
    assert(fileExists(hang));
    const std::string text = readAll(hang);
    assert(text.find("reason=silent-playing\n") != std::string::npos);
    assert(text.find("slx_pid=701") != std::string::npos);
    const std::string log = readAll(logPath);
    assert(log.find("soloist: status=playing but silent PCM for 65000 ms; publishing hang report") !=
           std::string::npos);
    assert(log.find(
               "soloist: diag: status=playing, silence for 65000 ms (silence hang threshold 60000 ms)") !=
           std::string::npos);

    // Bounded re-publish: inside the cooldown a second pass does not rewrite the file.
    assert(::unlink(hang.c_str()) == 0);
    now += 1000;
    probe.last.store(now);
    SoloistLinkTest::detectHang(link);
    assert(!fileExists(hang));

    // Recovery guard: fresh zero-filled PCM must NOT clear the silence trip (it is what caused
    // it); only fresh peak/audio-active audio clears Stalled back to Ready.
    SoloistLinkTest::afterFrameWatch(link);
    assert(SoloistLinkTest::linkState(link) == SourceLink::Stalled);
    probe.nonSilence.store(now - 1000);
    SoloistLinkTest::afterFrameWatch(link);
    assert(SoloistLinkTest::linkState(link) == SourceLink::Ready);
  }

  // Issue #1 silence grace at boot (slx-silence-grace-at-boot): a bridge accepted 59 s ago may
  // still be legitimately silent at cold start, so 59 s of zero-filled PCM must not trip; the
  // 61st second does (separate grace from the arrival clock, based on the bridge accept).
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-silence-grace.id";
    const std::string hang = dir + "/hang-silence-grace";
    uint64_t now = 20000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=702\ncomm=payload.elf\nstart_sec=171\nstart_usec=181\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    now = 21000000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setStatus(link, "playing");
    probe.ever.store(true);
    probe.last.store(now);            // zero-filled PCM arriving from the start
    probe.nonSilence.store(0);        // no active frame yet on this connection
    probe.accept.store(now - 59000);  // bridge accepted 59 s ago
    SoloistLinkTest::setTimes(link, now - 59000, now - 59000);

    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));  // inside the 60 s grace

    now += 2000;  // 61 s after the accept: the cold-start silence grace is over
    probe.last.store(now);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
  }

  // Fix D (timing-order): bridge-accept can precede the WebSocket handshake; the event-site hook
  // logs each event at its own time relative to coreStartMs_.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    SoloistLinkTest::setCoreStart(link, 1000000);
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    const size_t mark = readAll(logPath).size();
    probe.emit("bridge-accept", 1000500);  // bridge accepted before the WS handshake
    SoloistLinkTest::timingLog(link, "ws-connect", 1001200);
    const std::string fresh = readAll(logPath).substr(mark);
    const size_t a = fresh.find("soloist: timing: bridge-accept t=500");
    const size_t w = fresh.find("soloist: timing: ws-connect t=1200");
    assert(a != std::string::npos && w != std::string::npos);
    assert(a < w);  // bridge-accept logged before ws-connect
  }

  // Slice 2 regression (a): a new slx pid after >60 s of silence where status=playing arrives
  // before the bridge accept must NOT trip the silence detector on the previous process's clocks.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-restart-no-silence.id";
    const std::string hang = dir + "/hang-restart-no-silence";
    uint64_t now = 29900000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=801\ncomm=payload.elf\nstart_sec=180\nstart_usec=190\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    assert(SoloistLinkTest::epochStart(link) == 29900000);
    now = 30120000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setStatus(link, "playing");
    probe.last.store(now);
    probe.nonSilence.store(now - 120000);  // old process established audible audio >60 s ago
    // sr-launch restarts Soloist; status=playing arrives BEFORE any bridge accept.
    writeFile(slx, "pid=802\ncomm=payload.elf\nstart_sec=181\nstart_usec=191\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    assert(SoloistLinkTest::epochStart(link) == now);
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    now += 20000;  // past the 10 s resume grace; old code would trip silence here
    SoloistLinkTest::syncTick(link, now);
    probe.last.store(now);  // zero-filled PCM, but no audio established in this epoch
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    assert(SoloistLinkTest::linkState(link) != SourceLink::Stalled);
  }

  // Slice 2 regression (b): a brand-new slx pid that NEVER produces PCM still triggers the
  // arrival hang once its epoch's startup grace has elapsed.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-newpid-nopcm.id";
    const std::string hang = dir + "/hang-newpid-nopcm";
    uint64_t now = 31000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=811\ncomm=payload.elf\nstart_sec=200\nstart_usec=210\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    SoloistLinkTest::setStatus(link, "playing");
    probe.last.store(now);
    probe.nonSilence.store(now);
    probe.accept.store(now);
    now = 32000000;
    writeFile(slx, "pid=812\ncomm=payload.elf\nstart_sec=201\nstart_usec=211\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    assert(SoloistLinkTest::epochStart(link) == now);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    SoloistLinkTest::setStatus(link, "playing");
    now += 59000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));  // inside startup grace
    now += 2000;  // startup grace over, still never any PCM in this epoch
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
    assert(readAll(hang).find("slx_pid=812") != std::string::npos);
  }

  // Slice 2 regression (c): phone volume 0 / low volume (AUDIO_SIGNAL active clock) must prevent a
  // false silence kill even while lastNonSilence is >60 s old.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-phone-volume.id";
    const std::string hang = dir + "/hang-phone-volume";
    uint64_t now = 33000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=821\ncomm=payload.elf\nstart_sec=220\nstart_usec=230\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    SoloistLinkTest::setStatus(link, "playing");
    probe.accept.store(now + 1000);
    probe.nonSilence.store(now + 1000);  // old audible clock
    now = 33000000 + 1000 + 65000;
    SoloistLinkTest::syncTick(link, now);
    for (int i = 0; i < 8; ++i) {  // 80 s of fresh AUDIO_SIGNAL active evidence
      probe.last.store(now);       // post-gain PCM is silent, arrival fresh
      probe.active.store(now);     // AUDIO_SIGNAL pre-peak/gain=0 keeps active fresh
      SoloistLinkTest::detectHang(link);
      assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
      now += 10000;
    }
    // Stop updating active evidence: 61 s later the silence detector trips.
    probe.last.store(now);
    now += 61000;
    SoloistLinkTest::syncTick(link, now);
    probe.last.store(now);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
  }

  // Slice 2 regression (d1): a failed publish does not set/lock the session; the next evaluation
  // retries, and recovery clears state and only unlinks a hang file that still matches our id.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-publish-retry.id";
    const std::string hang = dir + "/hang-publish-retry";
    const std::string missing = dir + "/no-such-dir/hang";
    uint64_t now = 34000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=831\ncomm=payload.elf\nstart_sec=240\nstart_usec=250\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    SoloistLinkTest::setStatus(link, "playing");
    SoloistLinkTest::setHangPath(link, missing);
    now = 34100000;  // past epoch startup grace; no PCM ever
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link));  // failed write must not lock out retries
    assert(SoloistLinkTest::hangPublishCount(link) == 0);
    assert(SoloistLinkTest::lastPublishedHangId(link).empty());
    assert(!fileExists(hang));
    // Astra M7: a failed publish retries only after a 15 s cooldown; repeated frames inside the
    // cooldown do not bump hangSeq_ or warn again.
    const uint64_t seqAfterFailure = SoloistLinkTest::hangSeq(link);
    SoloistLinkTest::setHangPath(link, hang);
    for (int i = 0; i < 3; ++i) SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::hangPublishCount(link) == 0);
    assert(SoloistLinkTest::hangSeq(link) == seqAfterFailure);
    assert(!fileExists(hang));
    now += 14999;  // still inside the retry cooldown
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && SoloistLinkTest::hangSeq(link) == seqAfterFailure);
    now += 1;  // 15 s after the failed attempt: the next evaluation publishes
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::hangPublishCount(link) == 1);
    assert(fileExists(hang));
    const std::string ourId = SoloistLinkTest::lastPublishedHangId(link);
    assert(!ourId.empty());
    // A file rewritten by another report (different hang_id) must survive recovery.
    writeFile(hang, "writer=radio305-core pid=1\nslx_pid=1\nreason=ws-stall\nhang_id=999999-9\n");
    probe.last.store(now);  // fresh valid PCM -> recovery
    SoloistLinkTest::afterFrameWatch(link);
    assert(SoloistLinkTest::linkState(link) == SourceLink::Ready);
    assert(!SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::hangPublishCount(link) == 0);
    assert(SoloistLinkTest::lastPublishedHangId(link).empty());
    assert(fileExists(hang));  // mismatched hang_id: not ours to unlink
    assert(::unlink(hang.c_str()) == 0);
  }

  // Slice 2 regression (d2): same-PID bounded re-publish requires the 75 s cooldown, caps at 3,
  // and recovery unlinks the matching hang file.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-republish.id";
    const std::string hang = dir + "/hang-republish";
    uint64_t now = 35000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=841\ncomm=payload.elf\nstart_sec=260\nstart_usec=270\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    SoloistLinkTest::setStatus(link, "playing");
    now = 35100000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::hangPublishCount(link) == 1);
    assert(fileExists(hang));
    const std::string id1 = SoloistLinkTest::lastPublishedHangId(link);

    now += 74999;  // still inside the 75 s cooldown
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublishCount(link) == 1);
    assert(SoloistLinkTest::lastPublishedHangId(link) == id1);

    now += 1;  // exactly 75 s later: bounded re-publish
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublishCount(link) == 2);
    const std::string id2 = SoloistLinkTest::lastPublishedHangId(link);
    assert(id2 != id1);

    now += 75000;  // third publish allowed
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublishCount(link) == 3);
    const std::string id3 = SoloistLinkTest::lastPublishedHangId(link);
    assert(id3 != id2);

    now += 75000;  // cap reached: no fourth publish
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublishCount(link) == 3);
    assert(SoloistLinkTest::lastPublishedHangId(link) == id3);
    assert(SoloistLinkTest::hangPublished(link));

    // Recovery clears the session and unlinks only the matching report.
    probe.last.store(now);
    SoloistLinkTest::afterFrameWatch(link);
    assert(SoloistLinkTest::linkState(link) == SourceLink::Ready);
    assert(!SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::hangPublishCount(link) == 0);
    assert(!fileExists(hang));
  }

  // Slice 2 regression (e): WS-stall escalation snapshots connAuthReady_/lastWasPlaying_ before the
  // disconnect cleanup clears lastStatus_, and slx.id changes reset all per-process state.
  {
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-ws-snapshot.id";
    uint64_t now = 36000000;
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=851\ncomm=payload.elf\nstart_sec=280\nstart_usec=290\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    assert(SoloistLinkTest::authReady(link));
    SoloistLinkTest::setHadFrame(link, true);
    // run() snapshots then clears lastStatus_ BEFORE recordDisconnect.
    SoloistLinkTest::snapshotDisconnectState(link);
    assert(SoloistLinkTest::lastAuthReady(link));
    assert(SoloistLinkTest::lastWasPlaying(link));
    assert(!SoloistLinkTest::recordDisconnect(link, ReadOutcome::WsStallTimeout));
    assert(!SoloistLinkTest::recordDisconnect(link, ReadOutcome::WsStallTimeout));
    assert(SoloistLinkTest::recordDisconnect(link, ReadOutcome::WsStallTimeout));
    assert(SoloistLinkTest::lastWasPlaying(link));

    // New slx pid resets auth/lastWasPlaying/frames/stalls/hang publication state.
    writeFile(slx, "pid=852\ncomm=payload.elf\nstart_sec=281\nstart_usec=291\n");
    now += 1000;
    SoloistLinkTest::readSlxId(link, slx.c_str());
    assert(!SoloistLinkTest::authReady(link));
    assert(!SoloistLinkTest::lastAuthReady(link));
    assert(!SoloistLinkTest::lastWasPlaying(link));
    assert(!SoloistLinkTest::hadAnyFrame(link));
    assert(SoloistLinkTest::stalls(link) == 0);
    assert(!SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::hangPublishCount(link) == 0);

    // Unauthenticated stalls after a fresh epoch must not escalate.
    SoloistLinkTest::setHadFrame(link, true);
    SoloistLinkTest::setAuthReady(link, false);
    SoloistLinkTest::snapshotDisconnectState(link);
    for (int i = 0; i < 3; ++i)
      assert(!SoloistLinkTest::recordDisconnect(link, ReadOutcome::WsStallTimeout));
    assert(SoloistLinkTest::stalls(link) == 3);
    SoloistLinkTest::recordDisconnect(link, ReadOutcome::PeerClosed);
    assert(SoloistLinkTest::stalls(link) == 0);
  }

  // Slice 2: backoff jitter is deterministic per instance and stays within +/-20%; a bare
  // startConnection upgrade does not reset backoff, only healthy evidence does.
  {
    SoloistLink link("127.0.0.1:1", "", "", {});
    SoloistLinkTest::setBackoffMs(link, 10000);
    SoloistLinkTest::setBackoffLcg(link, 12345);
    std::vector<int> a, b;
    for (int i = 0; i < 16; ++i) {
      a.push_back(SoloistLinkTest::nextBackoffDelay(link));
      assert(a.back() >= 8000 && a.back() <= 12000);
    }
    SoloistLinkTest::setBackoffLcg(link, 12345);
    for (int i = 0; i < 16; ++i) b.push_back(SoloistLinkTest::nextBackoffDelay(link));
    assert(a == b);
    SoloistLinkTest::startConnection(link);
    assert(SoloistLinkTest::backoffMs(link) == 10000);  // 101 upgrade is not healthy evidence
    SoloistLinkTest::noteHealthy(link);
    assert(SoloistLinkTest::backoffMs(link) == 2000);
  }

  // Slice 2 (Astra m1): the timing hook captures a shared alive flag and the base clock by value;
  // ~SoloistLink clears the hook and a late emit is a harmless no-op.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    auto link = std::make_unique<SoloistLink>("127.0.0.1:1", "", "", std::vector<MetadataSink*>{});
    SoloistLinkTest::setCoreStart(*link, 5000000);
    SoloistLinkTest::setAudioWatch(*link, &probe, &muted);
    assert(probe.hasHook());
    link.reset();
    assert(!probe.hasHook());
    const std::string before = readAll(logPath);
    probe.emit("bridge-accept", 5000500);
    assert(readAll(logPath) == before);
  }

  // L5-2 escalation decision (pure): shouldEscalate(stalls, hadAnyFrameEver, alreadyPublished).
  assert(!SoloistLinkTest::shouldEscalate(0, false, false));
  assert(!SoloistLinkTest::shouldEscalate(3, false, false));  // never heard from Soloist: do not escalate
  assert(!SoloistLinkTest::shouldEscalate(1, true, false));   // one blip is normal
  assert(!SoloistLinkTest::shouldEscalate(2, true, false));   // still debouncing
  assert(SoloistLinkTest::shouldEscalate(3, true, false));    // the real Issue #1 escalation
  assert(!SoloistLinkTest::shouldEscalate(3, true, true));    // idempotent per session
  assert(SoloistLinkTest::shouldEscalate(5, true, false));    // keeps firing while not yet published
  assert(!SoloistLinkTest::shouldEscalate(5, true, true));

  // L5-12 cover worker: one download in flight, one pending slot (the newest request wins).
  {
    const std::string img = tinyPng();
    const std::string u1 = "https://img.example/1.jpg", u2 = "https://img.example/2.jpg",
                      u3 = "https://img.example/3.jpg";
    CoverSink sink;
    Gate gate;
    SoloistLink link("127.0.0.1:1", "127.0.0.1", "", {&sink});
    SoloistCovers& cov = SoloistLinkTest::covers(link);
    cov.fetch = [&gate, &img](const std::string& url) {
      gate.enter(url);
      return std::vector<uint8_t>(img.begin(), img.end());
    };
    const std::weak_ptr<SoloistCovers> weak = SoloistLinkTest::coversWeak(link);

    // Single-slot gate: the first request starts the worker, which blocks in the download; the
    // next two queue, and the third replaces the second (drop-oldest). Wait for the worker to be
    // inside the u1 fetch BEFORE queueing u2/u3; otherwise the worker may be scheduled only after
    // all three fetchCover calls and see pending=u3 directly (also valid behaviour but not what
    // this test exercises).
    SoloistLinkTest::fetchCover(link, u1);
    assert(gate.waitSeen(1, 5000));  // the worker is inside the u1 download
    SoloistLinkTest::fetchCover(link, u2);
    SoloistLinkTest::fetchCover(link, u3);
    {
      std::lock_guard<std::mutex> lk(cov.mu);
      assert(cov.inflight);
      assert(cov.pending.has_value());
      assert(cov.pending->url == u3);
      assert(cov.pending->gen == 3 && cov.gen == 3);
    }
    // The same URL as the newest request is a no-op at the source: no new generation.
    SoloistLinkTest::fetchCover(link, u3);
    {
      std::lock_guard<std::mutex> lk(cov.mu);
      assert(cov.gen == 3);
    }

    gate.release();  // open the gate: worker exits u1 fetch, pulls u3, u3 fetch returns at once
    assert(waitFor([&cov] { return !inflightNow(cov); }, 5000));
    const std::vector<std::string> seen = gate.seen();
    assert(seen.size() == 2 && seen[0] == u1 && seen[1] == u3);  // u2 was dropped, never fetched
    // Only the newest is current: u1 arrived late and was dropped; u3 was delivered (positive control).
    assert(sink.delivered == 1);
    (void)weak;  // `link` is still alive on the stack, so its shared state is not yet expired;
                 // the destructor-scoped test below covers worker-outlives-link weak expiry.
  }

  // L5-12 thread-spawn failure: the gate is rolled back, and the same URL may be requested again.
  {
    const std::string img = tinyPng();
    const std::string url = "https://img.example/s.jpg";
    CoverSink sink;
    Gate gate;
    gate.release();  // no blocking here: the download returns at once
    SoloistLink link("127.0.0.1:1", "127.0.0.1", "", {&sink});
    SoloistCovers& cov = SoloistLinkTest::covers(link);
    cov.fetch = [&gate, &img](const std::string& u) {
      gate.enter(u);
      return std::vector<uint8_t>(img.begin(), img.end());
    };
    const std::weak_ptr<SoloistCovers> weak = SoloistLinkTest::coversWeak(link);

    cov.failSpawn = true;
    SoloistLinkTest::fetchCover(link, url);
    {
      std::lock_guard<std::mutex> lk(cov.mu);
      assert(!cov.inflight);
      assert(!cov.pending.has_value());
    }
    assert(SoloistLinkTest::lastCover(link).empty());  // rolled back: not remembered as requested
    assert(gate.seen().empty());                         // and nothing was downloaded

    cov.failSpawn = false;
    SoloistLinkTest::fetchCover(link, url);  // the next request spawns and downloads
    assert(waitFor([&gate] { return gate.seen().size() == 1; }, 5000));
    assert(waitFor([&cov] { return !inflightNow(cov); }, 5000));
    assert(gate.seen().size() == 1);
    assert(sink.delivered == 1);
    (void)weak;  // `link` is still on the stack; weak expiry is covered by the destructor case.
  }

  // L5-12 destructor during an in-flight download: ~SoloistLink does not wait for the download, it
  // clears `alive` and returns; the worker (which keeps the shared state alive) exits when unblocked
  // and delivers nothing.
  {
    const std::string img = tinyPng();
    CoverSink sink;
    Gate gate;  // closed: the download stays in flight across the destructor
    auto link = std::make_unique<SoloistLink>("127.0.0.1:1", "127.0.0.1", "", std::vector<MetadataSink*>{&sink});
    SoloistCovers& cov = SoloistLinkTest::covers(*link);
    cov.fetch = [&gate, &img](const std::string& url) {
      gate.enter(url);
      return std::vector<uint8_t>(img.begin(), img.end());
    };
    const std::weak_ptr<SoloistCovers> weak = SoloistLinkTest::coversWeak(*link);
    SoloistLinkTest::fetchCover(*link, "https://img.example/slow.jpg");
    assert(gate.waitSeen(1, 5000));  // the worker is blocked inside the download

    const auto t0 = std::chrono::steady_clock::now();
    link.reset();  // ~SoloistLink
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    assert(ms < 5000);  // prompt: the 30 s download is not waited for
    {
      // The worker still holds the state; the destructor's only effect on it is alive == false.
      const auto st = weak.lock();
      assert(st);
      std::lock_guard<std::mutex> lk(st->mu);
      assert(!st->alive);
      assert(st->inflight);
    }
    assert(!weak.expired());  // still in flight

    gate.release();  // the download finishes; the worker sees alive == false and exits
    assert(waitFor([&weak] { return weak.expired(); }, 5000));
    assert(sink.delivered == 0);  // nothing reached the sink after the link went away
  }

  // Astra B1: an authenticated process that later reconnects silently still escalates after
  // three consecutive WsStallTimeout disconnects and publishes the hang file, without the
  // reconnects re-authenticating on the new socket.
  {
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-epoch-auth.id";
    const std::string hang = dir + "/hang-epoch-auth";
    uint64_t now = 37000000;
    SoloistLinkTest::setClock(link, [&now] { return now; });
    SoloistLinkTest::setHangPath(link, hang);
    writeFile(slx, "pid=861\ncomm=payload.elf\nstart_sec=300\nstart_usec=310\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    assert(SoloistLinkTest::slxId(link).valid);

    // First connection: a valid status frame authenticates this slx process and a complete
    // frame was seen.
    SoloistLinkTest::startConnection(link);
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    assert(SoloistLinkTest::authReady(link));
    assert(SoloistLinkTest::epochAuthReady(link));
    SoloistLinkTest::setHadFrame(link, true);

    // It disconnects (a non-stall end resets the stall streak).
    SoloistLinkTest::snapshotDisconnectState(link);
    assert(!SoloistLinkTest::recordDisconnect(link, ReadOutcome::PeerClosed));
    assert(SoloistLinkTest::stalls(link) == 0);

    // Three reconnects that each stay completely silent: startConnection() clears the
    // per-connection auth, and no setAuthReady() call is made on these reconnects.
    int published = 0;
    for (int conn = 1; conn <= 3; ++conn) {
      SoloistLinkTest::startConnection(link);
      assert(!SoloistLinkTest::authReady(link));
      assert(SoloistLinkTest::epochAuthReady(link));
      SoloistLinkTest::snapshotDisconnectState(link);
      assert(SoloistLinkTest::lastAuthReady(link));
      if (SoloistLinkTest::recordDisconnect(link, ReadOutcome::WsStallTimeout)) {
        ++published;
        assert(SoloistLinkTest::publishHangFile(link, hang.c_str()));
      }
      if (conn < 3) assert(published == 0);
    }
    assert(published == 1);
    assert(SoloistLinkTest::hangPublished(link));
    assert(fileExists(hang));

    // An explicit SignedOut clears the process-scoped epoch auth again.
    SoloistLinkTest::handle(link, R"({"type":"auth_state","logged_in":false})");
    assert(!SoloistLinkTest::authReady(link));
    assert(!SoloistLinkTest::epochAuthReady(link));
  }

  // Astra M3 + Opus Major #2: a 60 s monotonic jump (Rest Mode / suspend resume) while
  // status=playing re-baselines the graces instead of killing a healthy Soloist on the
  // pre-suspend PCM clocks.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string slx = dir + "/slx-rest-mode.id";
    const std::string hang = dir + "/hang-rest-mode";
    uint64_t now = 38000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=871\ncomm=payload.elf\nstart_sec=320\nstart_usec=330\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    SoloistLinkTest::setStatus(link, "playing");
    probe.ever.store(true);
    probe.last.store(now - 1000);
    probe.nonSilence.store(now - 1000);
    probe.accept.store(now - 60000);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // Healthy playback for 61 s with the tick cadence flowing (not a suspend).
    now += 61000;
    SoloistLinkTest::syncTick(link, now);
    probe.last.store(now - 1000);
    probe.nonSilence.store(now - 1000);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));

    // The console suspends for 60 s while playing: no ticks reach the link meanwhile. On
    // resume the jump re-baselines the anchors instead of tripping on stale PCM.
    const uint64_t beforeSuspendPcm = probe.last.load();
    now += 60000;
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    assert(probe.last.load() == beforeSuspendPcm);  // no fresh PCM has arrived on resume yet
    assert(SoloistLinkTest::epochFirstConnect(link) == now);
    assert(SoloistLinkTest::lastPlayingTransition(link) == now);
    assert(SoloistLinkTest::restResume(link) == now);
    assert(SoloistLinkTest::lastMonotonicTick(link) == now);
    assert(readAll(logPath).find("soloist: monotonic jump 60000 ms (suspend resume)") !=
           std::string::npos);

    // Normal ticking resumes; the full 60 s startup/silence grace still holds.
    now += 59000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    now += 2000;  // past the re-armed 60 s grace, still no new PCM: now it trips
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
    assert(readAll(hang).find("slx_pid=871") != std::string::npos);
  }

  // ---- Device activity (Soloist is_active): an inactive device publishes nothing ----

  // A. Inactive device: playing frames with a track and a cover, far past both hang thresholds.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    RecordingSink sink;
    FetchLog fetches;
    SoloistLink link("127.0.0.1:1", "127.0.0.1", "", {&sink});
    SoloistLinkTest::stopWorker(link);
    SoloistCovers& cov = SoloistLinkTest::covers(link);
    cov.fetch = [&fetches](const std::string& url) { return fetches.fetch(url); };
    const std::string slx = dir + "/slx-inactive.id";
    const std::string hang = dir + "/hang-inactive";
    uint64_t now = 40000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=901\ncomm=payload.elf\nstart_sec=400\nstart_usec=410\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    probe.ever.store(true);
    SoloistLinkTest::setBackoffMs(link, 10000);
    const size_t inactiveLogs = countOf(readAll(logPath), "soloist: device inactive");

    SoloistLinkTest::handle(link, R"({"type":"playback_state","is_active":false})");
    assert(!SoloistLinkTest::deviceActive(link));
    SoloistLinkTest::handle(link, playFrame());  // no is_active: a partial frame keeps false
    SoloistLinkTest::handle(link, playFrame());
    assert(!SoloistLinkTest::deviceActive(link));
    // Two minutes on with no PCM while the frames claim to play: both hang triggers are far past due.
    now += 120000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::afterFrameWatch(link);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    assert(SoloistLinkTest::linkState(link) != SourceLink::Stalled);
    assert(sink.nowPlaying == 0 && sink.playingOn == 0 && sink.covers == 0);
    assert(fetches.count() == 0 && SoloistLinkTest::lastCover(link).empty());
    // Auth and health are still noted from the inactive frames.
    assert(SoloistLinkTest::authReady(link) && SoloistLinkTest::epochAuthReady(link));
    assert(SoloistLinkTest::backoffMs(link) == SoloistLink::kBaseBackoffMs);
    assert(countOf(readAll(logPath), "soloist: device inactive") == inactiveLogs + 1);
  }

  // B. is_active parsing: a partial frame keeps the state, a nested boolean overrides the top-level
  // one, and malformed values change nothing.
  {
    SoloistLink link("127.0.0.1:1", "", "", {});
    SoloistLinkTest::stopWorker(link);
    const size_t inactiveLogs = countOf(readAll(logPath), "soloist: device inactive");
    const size_t activeLogs = countOf(readAll(logPath), "soloist: device active");
    assert(SoloistLinkTest::deviceActive(link));  // the default: active
    SoloistLinkTest::handle(link, R"({"is_active":true,"state":{"is_active":false,"status":"paused"}})");
    assert(!SoloistLinkTest::deviceActive(link));  // nested false overrides top-level true
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    assert(!SoloistLinkTest::deviceActive(link));  // partial frame: stays inactive
    SoloistLinkTest::handle(link, R"({"is_active":true,"state":{"is_active":"yes"}})");
    assert(SoloistLinkTest::deviceActive(link));   // a non-boolean nested value is ignored
    SoloistLinkTest::handle(link, R"({"is_active":1})");
    SoloistLinkTest::handle(link, R"({"is_active":null,"state":{"is_active":null}})");
    SoloistLinkTest::handle(link, R"({"is_active":"false"})");
    SoloistLinkTest::handle(link, R"({"state":{"is_active":2}})");
    assert(SoloistLinkTest::deviceActive(link));   // none of the malformed values moved it
    SoloistLinkTest::handle(link, R"({"is_active":false,"state":{"is_active":null}})");
    assert(!SoloistLinkTest::deviceActive(link));  // a valid top-level false still applies
    SoloistLinkTest::handle(link, R"({"is_active":"true"})");
    assert(!SoloistLinkTest::deviceActive(link));
    assert(countOf(readAll(logPath), "soloist: device inactive") == inactiveLogs + 2);
    assert(countOf(readAll(logPath), "soloist: device active") == activeLogs + 1);
  }

  // C. Reactivation with the same track and cover publishes the metadata and the cover again.
  {
    RecordingSink sink;
    FetchLog fetches;
    SoloistLink link("127.0.0.1:1", "127.0.0.1", "", {&sink});
    SoloistLinkTest::stopWorker(link);
    SoloistCovers& cov = SoloistLinkTest::covers(link);
    cov.fetch = [&fetches](const std::string& url) { return fetches.fetch(url); };
    SoloistLinkTest::handle(link, playFrame());
    assert(sink.nowPlaying == 1 && sink.playingOn == 1);
    assert(waitFor([&fetches] { return fetches.count() >= 1; }, 500));  // the download runs on its worker
    assert(waitFor([&sink] { return sink.covers == 1; }, 5000));
    assert(waitFor([&cov] { return !inflightNow(cov); }, 5000));

    SoloistLinkTest::handle(link, R"({"is_active":false})");
    assert(sink.cleared == 1 && sink.playingOff == 1);
    SoloistLinkTest::handle(link, playFrame(R"("is_active":true,)"));
    assert(SoloistLinkTest::deviceActive(link));
    assert(sink.nowPlaying == 2 && sink.playingOn == 2);
    assert(waitFor([&fetches] { return fetches.count() >= 2; }, 500));
    assert(waitFor([&sink] { return sink.covers == 2; }, 5000));
    assert(SoloistLinkTest::lastCover(link) == kCoverUrl);
  }

  // C2. Reactivation sends one get_state however many triggers the frame carries; a reactivation
  // frame with playback state needs none; inactive transitions send nothing.
  {
    SoloistLink link("127.0.0.1:1", "", "", {});
    SoloistLinkTest::stopWorker(link);
    int sv[2] = {-1, -1};
    assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    SoloistLinkTest::attachFd(link, sv[0]);
    SoloistLinkTest::handle(link, R"({"is_active":false})");
    assert(drainFrames(sv[1]).empty());
    SoloistLinkTest::handle(link, R"({"is_active":true})");  // active again, no playback state
    std::vector<std::string> frames = drainFrames(sv[1]);
    assert(frames.size() == 1 && frames[0].find("get_state") != std::string::npos);

    SoloistLinkTest::handle(link, R"({"is_active":false})");
    assert(drainFrames(sv[1]).empty());
    SoloistLinkTest::handle(link, R"({"type":"track_changed","is_active":true})");  // several triggers
    frames = drainFrames(sv[1]);
    assert(frames.size() == 1 && frames[0].find("get_state") != std::string::npos);

    SoloistLinkTest::handle(link, R"({"is_active":false})");
    assert(drainFrames(sv[1]).empty());
    SoloistLinkTest::handle(link, playFrame(R"("is_active":true,)"));  // carries playback state
    assert(drainFrames(sv[1]).empty());

    SoloistLinkTest::detachFd(link);
    ::close(sv[0]);
    ::close(sv[1]);
  }

  // C3. Reactivation restarts the PCM clock: a device back after a long absence is not judged on
  // the PCM it produced before it went inactive.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    SoloistLinkTest::stopWorker(link);
    const std::string slx = dir + "/slx-react-pcm.id";
    const std::string hang = dir + "/hang-react-pcm";
    uint64_t now = 41000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=911\ncomm=payload.elf\nstart_sec=410\nstart_usec=411\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    probe.ever.store(true);
    probe.last.store(now);
    SoloistLinkTest::setTimes(link, now, now);
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    now += 100000;  // inactive for 100 s; the PCM never comes back during it
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::handle(link, R"({"is_active":false})");
    now += 100000;  // reactivated 200 s after the last PCM
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::handle(link, R"({"is_active":true,"state":{"status":"playing"}})");
    now += 20000;  // 20 s after reactivation: the clock restarted there, so no trip yet
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    now += 16000;  // 36 s after reactivation, past the 35 s arrival threshold: it trips
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
    assert(readAll(hang).find("reason=silent-playing\n") != std::string::npos);
  }

  // C3b. The same for the silence clock: zero-filled PCM keeps arriving, and the peak/audio-active
  // clock restarts at reactivation.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    SoloistLinkTest::stopWorker(link);
    const std::string slx = dir + "/slx-react-silence.id";
    const std::string hang = dir + "/hang-react-silence";
    uint64_t now = 42000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=921\ncomm=payload.elf\nstart_sec=420\nstart_usec=421\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    probe.ever.store(true);
    now += 10000;  // audible PCM early in this epoch enables silence detection
    probe.accept.store(now);
    probe.nonSilence.store(now);
    probe.last.store(now);
    SoloistLinkTest::setTimes(link, now, now);
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    now += 100000;
    SoloistLinkTest::syncTick(link, now);
    probe.last.store(now);
    SoloistLinkTest::handle(link, R"({"is_active":false})");
    now += 100000;
    SoloistLinkTest::syncTick(link, now);
    probe.last.store(now);
    SoloistLinkTest::handle(link, R"({"is_active":true,"state":{"status":"playing"}})");
    now += 20000;  // 20 s after reactivation: the silence clock restarted there
    SoloistLinkTest::syncTick(link, now);
    probe.last.store(now);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link) && !fileExists(hang));
    now += 41000;  // 61 s after reactivation: the silence threshold is due
    SoloistLinkTest::syncTick(link, now);
    probe.last.store(now);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
    assert(readAll(hang).find("reason=silent-playing\n") != std::string::npos);
  }

  // D. A cover download still running when the device goes inactive (or signs out) is discarded when
  // it finishes, and the track queued behind it is never fetched.
  for (const bool signOut : {false, true}) {
    Gate gate;
    RecordingSink sink;
    const std::string img = tinyPng();
    SoloistLink link("127.0.0.1:1", "127.0.0.1", "", {&sink});
    SoloistLinkTest::stopWorker(link);
    SoloistCovers& cov = SoloistLinkTest::covers(link);
    cov.fetch = [&gate, &img](const std::string& url) {
      gate.enter(url);
      return std::vector<uint8_t>(img.begin(), img.end());
    };
    uint64_t now = 45000000;
    SoloistLinkTest::setClock(link, [&now] { return now; });
    SoloistLinkTest::handle(link, playFrame());  // starts the download of kCoverUrl, which blocks
    assert(gate.waitSeen(1, 5000));
    // A second track queues behind it.
    SoloistLinkTest::handle(link,
                            R"({"state":{"status":"playing","item":{"name":"Next","uri":"spotify:track:10","decorations":{"visual_identity":{"cover":[{"size":"default","url":"https://img.example/n.jpg"}]}}}}})");
    if (signOut) SoloistLinkTest::handle(link, R"({"type":"auth_state","logged_in":false})");
    else SoloistLinkTest::handle(link, R"({"is_active":false})");
    const size_t lateBefore = countOf(readAll(logPath), "cover for an earlier track arrived late");
    gate.release();
    assert(waitFor([&cov] { return !inflightNow(cov); }, 5000));
    assert(gate.seen().size() == 1);  // the queued track was dropped, never fetched
    assert(sink.covers == 0);         // the late cover reached nobody
    assert(countOf(readAll(logPath), "cover for an earlier track arrived late") == lateBefore + 1);
  }

  // E. A silent-playing hang we published is taken back once the device goes inactive. A foreign
  // hang file is not ours to remove, a ws-stall report is left for sr-launch, and a Stalled link
  // whose report never reached disk is still cleared to Ready.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    SoloistLinkTest::stopWorker(link);
    const std::string slx = dir + "/slx-silent-unlink.id";
    const std::string hang = dir + "/hang-silent-unlink";
    uint64_t now = 43000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=931\ncomm=payload.elf\nstart_sec=430\nstart_usec=431\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    probe.ever.store(true);  // no PCM ever arrives in this epoch
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    now += 61000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && SoloistLinkTest::hangPublishedSilent(link));
    assert(SoloistLinkTest::linkState(link) == SourceLink::Stalled && fileExists(hang));

    SoloistLinkTest::handle(link, R"({"is_active":false})");
    assert(!fileExists(hang));  // our silent-playing report is taken back
    assert(!SoloistLinkTest::hangPublished(link) && !SoloistLinkTest::hangPublishedSilent(link));
    assert(SoloistLinkTest::linkState(link) == SourceLink::Ready);
  }
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    SoloistLinkTest::stopWorker(link);
    const std::string slx = dir + "/slx-foreign.id";
    const std::string hang = dir + "/hang-foreign";
    uint64_t now = 43500000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=932\ncomm=payload.elf\nstart_sec=432\nstart_usec=432\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    probe.ever.store(true);
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    now += 61000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublishedSilent(link) && fileExists(hang));
    writeFile(hang, "writer=other pid=1\nhang_id=999999-9\n");  // another writer replaced our report
    SoloistLinkTest::handle(link, R"({"is_active":false})");
    assert(fileExists(hang) && readAll(hang).find("999999-9") != std::string::npos);
    assert(!SoloistLinkTest::hangPublishedSilent(link) && !SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::linkState(link) == SourceLink::Ready);
  }
  {
    SoloistLink link("127.0.0.1:1", "", "", {});
    SoloistLinkTest::stopWorker(link);
    const std::string slx = dir + "/slx-wsstall-keep.id";
    const std::string hang = dir + "/hang-wsstall-keep";
    uint64_t now = 44500000;
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=941\ncomm=payload.elf\nstart_sec=441\nstart_usec=441\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    assert(SoloistLinkTest::publishHangFile(link, hang.c_str()));  // a ws-stall style report
    assert(fileExists(hang) && !SoloistLinkTest::hangPublishedSilent(link));
    SoloistLinkTest::handle(link, R"({"is_active":false})");
    assert(fileExists(hang));  // not ours to take back: sr-launch consumes it
  }
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    SoloistLink link("127.0.0.1:1", "", "", {});
    SoloistLinkTest::stopWorker(link);
    const std::string slx = dir + "/slx-publish-fail.id";
    uint64_t now = 44800000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, dir + "/no-such-dir/hang");  // the write fails
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=942\ncomm=payload.elf\nstart_sec=442\nstart_usec=442\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    probe.ever.store(true);
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    now += 61000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::linkState(link) == SourceLink::Stalled);
    assert(!SoloistLinkTest::hangPublished(link) && !SoloistLinkTest::hangPublishedSilent(link));
    SoloistLinkTest::handle(link, R"({"is_active":false})");
    assert(SoloistLinkTest::linkState(link) == SourceLink::Ready);  // Stalled cleared, nothing published
  }

  // F. Sign-out holds the activity flag, and a trailing track or status cannot re-authenticate. A
  // legacy sign-in without is_active keeps the link active and hang detection working.
  {
    FakeProbe probe;
    std::atomic<bool> muted{false};
    RecordingSink sink;
    SoloistLink link("127.0.0.1:1", "", "", {&sink});
    SoloistLinkTest::stopWorker(link);
    const std::string slx = dir + "/slx-signout.id";
    const std::string hang = dir + "/hang-signout";
    uint64_t now = 46000000;
    SoloistLinkTest::setAudioWatch(link, &probe, &muted);
    SoloistLinkTest::setHangPath(link, hang);
    SoloistLinkTest::setClock(link, [&now] { return now; });
    writeFile(slx, "pid=951\ncomm=payload.elf\nstart_sec=450\nstart_usec=451\n");
    SoloistLinkTest::readSlxId(link, slx.c_str());
    probe.ever.store(true);

    SoloistLinkTest::handle(link, R"({"type":"auth_state","logged_in":true})");
    assert(SoloistLinkTest::deviceActive(link) && SoloistLinkTest::authReady(link));
    assert(SoloistLinkTest::linkState(link) == SourceLink::Ready);
    SoloistLinkTest::handle(link, playFrame());
    assert(sink.nowPlaying == 1 && sink.playingOn == 1);

    SoloistLinkTest::handle(link, playFrame(R"("type":"auth_state","logged_in":false,)"));
    assert(!SoloistLinkTest::authReady(link) && !SoloistLinkTest::epochAuthReady(link));
    assert(SoloistLinkTest::linkState(link) == SourceLink::SignedOut);
    assert(sink.nowPlaying == 1);  // the trailing track was not published
    assert(sink.cleared == 1 && sink.playingOff == 1);
    assert(SoloistLinkTest::deviceActive(link));  // sign-out never touches the activity flag

    SoloistLinkTest::handle(link, R"({"type":"auth_state","logged_in":true})");  // legacy sign-in
    assert(SoloistLinkTest::deviceActive(link) && SoloistLinkTest::authReady(link));
    assert(SoloistLinkTest::linkState(link) == SourceLink::Ready);
    SoloistLinkTest::handle(link, R"({"state":{"status":"playing"}})");
    now += 61000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::setTimes(link, now - 120000, now - 120000);
    SoloistLinkTest::detectHang(link);
    assert(SoloistLinkTest::hangPublished(link) && fileExists(hang));
    assert(SoloistLinkTest::linkState(link) == SourceLink::Stalled);

    // Sign-out takes back our silent-playing report (the file goes). A ws-stall report is left alone.
    // publishHangFile is rate-limited to one attempt per 15 s, so move the clock past that first.
    SoloistLinkTest::handle(link, R"({"type":"auth_state","logged_in":false})");
    assert(!fileExists(hang) && !SoloistLinkTest::hangPublishedSilent(link));
    now += 20000;
    SoloistLinkTest::syncTick(link, now);
    assert(SoloistLinkTest::publishHangFile(link, hang.c_str()));  // reason ws-stall
    assert(!SoloistLinkTest::hangPublishedSilent(link));
    SoloistLinkTest::handle(link, R"({"type":"auth_state","logged_in":true})");
    SoloistLinkTest::handle(link, R"({"type":"auth_state","logged_in":false})");
    assert(fileExists(hang) && readAll(hang).find("reason=ws-stall\n") != std::string::npos);

    // Reconnect while inactive anchors the PCM/silence clocks at the reconnect; an active reconnect
    // (a flap) preserves that anchor: it neither erases nor extends the reactivation grace.
    SoloistLinkTest::handle(link, R"({"type":"auth_state","logged_in":true})");
    SoloistLinkTest::handle(link, R"({"is_active":false})");
    now += 5000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::startConnection(link);
    assert(SoloistLinkTest::deviceActive(link) && SoloistLinkTest::lastDeviceActive(link) == now);
    const uint64_t anchor = now;
    now += 5000;
    SoloistLinkTest::syncTick(link, now);
    SoloistLinkTest::startConnection(link);
    assert(SoloistLinkTest::lastDeviceActive(link) == anchor);
    assert(SoloistLinkTest::lastDeviceActive(link) != 0 && SoloistLinkTest::lastDeviceActive(link) != now);
    // Stale pre-inactivity PCM must not trip hang detection inside the 35 s window after the flap:
    // with the anchor preserved the PCM clock runs from it (5 s), not from the stale timestamp
    // (36 s in this setup, which would trip if the active reconnect had erased the anchor).
    SoloistLinkTest::clearHangState(link);
    SoloistLinkTest::setEpoch(link, SoloistLinkTest::epochStart(link), SoloistLinkTest::epochStart(link));
    probe.last.store(anchor - 31000);
    SoloistLinkTest::setStatus(link, "playing");
    SoloistLinkTest::detectHang(link);
    assert(!SoloistLinkTest::hangPublished(link));
    assert(SoloistLinkTest::linkState(link) == SourceLink::Ready);
  }
  {
    SoloistLink link("127.0.0.1:1", "", "", {});
    SoloistLinkTest::stopWorker(link);
    SoloistLinkTest::handle(link, R"({"is_active":false})");
    SoloistLinkTest::handle(link, R"({"is_active":true})");
    assert(SoloistLinkTest::lastDeviceActive(link) != 0);
    SoloistLinkTest::handle(link, R"({"is_active":false})");
    SoloistLinkTest::handle(link, R"({"type":"auth_state","logged_in":false})");
    assert(SoloistLinkTest::linkState(link) == SourceLink::SignedOut);
    SoloistLinkTest::handle(link, R"({"is_active":true})");
    SoloistLinkTest::handle(link, R"({"is_active":false})");
    assert(!SoloistLinkTest::deviceActive(link));
    assert(SoloistLinkTest::linkState(link) == SourceLink::SignedOut);  // a sign-out state is left alone
    // A reconnect starts active again. Reconnecting while inactive anchors the PCM/silence clocks at the
    // reconnect; schema logging stays once per link lifetime (the flags are never reset).
    SoloistLinkTest::startConnection(link);
    assert(SoloistLinkTest::deviceActive(link));
    assert(SoloistLinkTest::lastDeviceActive(link) != 0);
    assert(SoloistLinkTest::loggedAuthKeys(link) && !SoloistLinkTest::loggedStateKeys(link));
  }

  // G. Schema probe: KEY NAMES from the allowlist are logged once per link lifetime, never a value. Any other
  // name is only counted (other=N); is_active shows as has_is_active=0|1, never its value.
  {
    SoloistLink link("127.0.0.1:1", "", "", {});
    SoloistLinkTest::stopWorker(link);
    const size_t auth0 = countOf(readAll(logPath), "soloist: schema auth_state");
    const size_t state0 = countOf(readAll(logPath), "soloist: schema playback_state");
    const size_t mark = readAll(logPath).size();
    // user_alice_123 is an identifier-shaped key: never printed, counted as other=1 (top level).
    SoloistLinkTest::handle(link, R"({"type":"auth_state","logged_in":true,"is_active":true,"user_alice_123":"SECRET-KEYVAL","state":{"status":"idle","has space":1}})");
    SoloistLinkTest::handle(link, R"({"type":"auth_state","logged_in":true})");  // same process: no new line
    SoloistLinkTest::handle(link, playFrame());                                   // nor a playback line
    assert(countOf(readAll(logPath), "soloist: schema auth_state") == auth0 + 1);
    assert(countOf(readAll(logPath), "soloist: schema playback_state") == state0 + 1);
    const std::string schema = readAll(logPath).substr(mark);
    assert(schema.find("keys=5 [is_active,logged_in,state,type] other=1") != std::string::npos);
    assert(schema.find("state_keys=2 [status] other=1") != std::string::npos);
    assert(schema.find("user_alice_123") == std::string::npos);  // an identifier-shaped name is never shown
    assert(schema.find("has space") == std::string::npos);        // an odd name is never shown either
    assert(schema.find("SECRET-KEYVAL") == std::string::npos);    // a value never is
    assert(schema.find("has_is_active=1") != std::string::npos);
    assert(schema.find(" is_active=") == std::string::npos);      // no boolean value of is_active, 0 or 1
    assert(SoloistLinkTest::loggedAuthKeys(link) && SoloistLinkTest::loggedStateKeys(link));

    // A link whose first auth_state has no is_active says has_is_active=0.
    SoloistLink bare("127.0.0.1:1", "", "", {});
    SoloistLinkTest::stopWorker(bare);
    const size_t bareMark = readAll(logPath).size();
    SoloistLinkTest::handle(bare, R"({"type":"auth_state","logged_in":true})");
    assert(readAll(logPath).substr(bareMark).find("has_is_active=0") != std::string::npos);

    // A reconnect does not log again: the flags are per process, so reconnect flaps stay quiet.
    SoloistLinkTest::startConnection(link);
    SoloistLinkTest::handle(link, R"({"type":"auth_state","logged_in":true})");
    SoloistLinkTest::handle(link, playFrame());
    assert(countOf(readAll(logPath), "soloist: schema auth_state") == auth0 + 2);  // link's, plus bare's
    assert(countOf(readAll(logPath), "soloist: schema playback_state") == state0 + 1);
  }

  // H. Transport commands are dropped while the device is inactive; get_state is still sent. Once
  // active again the commands go out.
  {
    SoloistLink link("127.0.0.1:1", "", "", {});
    SoloistLinkTest::stopWorker(link);
    int sv[2] = {-1, -1};
    assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    SoloistLinkTest::attachFd(link, sv[0]);
    const size_t dropped = countOf(readAll(logPath), "soloist: dropping command");
    SoloistLinkTest::handle(link, R"({"is_active":false})");
    assert(drainFrames(sv[1]).empty());
    link.next();
    link.previous();
    link.setPaused(true);
    link.setPaused(false);
    assert(drainFrames(sv[1]).empty());
    assert(countOf(readAll(logPath), "soloist: dropping command") == dropped + 4);
    assert(readAll(logPath).find("soloist: dropping command 'skip_next' while device inactive") !=
           std::string::npos);
    SoloistLinkTest::command(link, "get_state");  // a read: allowed while inactive
    std::vector<std::string> frames = drainFrames(sv[1]);
    assert(frames.size() == 1 && frames[0].find("get_state") != std::string::npos);

    SoloistLinkTest::handle(link, R"({"is_active":true})");  // back: one get_state of its own
    frames = drainFrames(sv[1]);
    assert(frames.size() == 1 && frames[0].find("get_state") != std::string::npos);
    link.next();
    frames = drainFrames(sv[1]);
    assert(frames.size() == 1 && frames[0].find("skip_next") != std::string::npos);

    SoloistLinkTest::detachFd(link);
    ::close(sv[0]);
    ::close(sv[1]);
  }

  std::printf("soloist_link_test: ok\n");
  return 0;
}
