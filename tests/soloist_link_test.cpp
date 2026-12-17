// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// SoloistLink hardening: slx.id parsing (L5-15), the hang file and the stall escalation
// decision (L5-2), the IPv4-literal warning (L5-4), and redaction of Soloist text in the log
// (L5-11). The network loop is not exercised here: the link points at a closed local port.
#undef NDEBUG
#include <cassert>

#include <dirent.h>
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
#include <vector>

#include "platform/platform.hpp"
#include "platform/redact.hpp"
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

}  // namespace

int main() {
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

    // L5-2 escalation, scripted across reconnects. Each pass is one connection: startConnection()
    // as run() does on upgrade, then recordDisconnect() as run() does when it ends, and the
    // publish when that asks for it (publishHangFile with a temp path).
    {
      const std::string scripted = dir + "/hang-scripted";
      int publishCalls = 0;
      auto connectionsStall = [&](int count) {
        for (int conn = 0; conn < count; ++conn) {
          SoloistLinkTest::startConnection(link);
          if (SoloistLinkTest::recordDisconnect(link, ReadOutcome::WsStallTimeout)) {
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

      // Lifetime-scoped: startConnection() no longer clears the "already published" flag, so a
      // 4th silent reconnect does NOT publish again (sr-launch owns the evidence; we must not
      // overwrite it while it is being consumed).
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
    // inside the u1 fetch BEFORE queueing u2/u3 — otherwise the worker may be scheduled only after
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

  std::printf("soloist_link_test: ok\n");
  return 0;
}
