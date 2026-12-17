// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// On-console diagnostic snapshot (L5-10): fixed-order bounded schema, track
// redaction by default, optional last-warn line, non-fatal atomic-write
// failures, non-blocking destructor, thread-safe scalar producers.
#undef NDEBUG
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "health_snapshot.hpp"

using namespace sr;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

#ifndef SR_VERSION
#define SR_VERSION "unknown"
#endif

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

std::string readAll(const std::string& path) {
  std::string out;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return out;
  char buf[4096];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
  std::fclose(f);
  return out;
}

bool waitForContent(const std::string& path, const std::string& needle, int timeoutMs) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (std::chrono::steady_clock::now() < deadline) {
    if (readAll(path).find(needle) != std::string::npos) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return readAll(path).find(needle) != std::string::npos;
}

std::vector<std::string> linesOf(const std::string& s) {
  std::vector<std::string> v;
  size_t p = 0;
  while (p < s.size()) {
    const size_t e = s.find('\n', p);
    if (e == std::string::npos) {
      v.push_back(s.substr(p));
      break;
    }
    v.push_back(s.substr(p, e - p));
    p = e + 1;
  }
  return v;
}

}  // namespace

int main() {
  const std::string dir = makeTempDir("health_snapshot_test");
  CHECK(!dir.empty());
  if (dir.empty()) return 1;
  TempDirGuard guard{dir};
  using namespace std::chrono_literals;

  // 1. SchemaDefaultNoTracks + 8. SR_VERSION present.
  {
    const std::string path = dir + "/health.txt";
    HealthSnapshotWriter w;
    CHECK(w.start(path, 50ms));
    SinkNote n;
    n.stationHash = 0xFD094486u;
    n.soundId = 52;
    n.mixer = MixerHealth::Installed;
    n.block = 0xE880000;
    n.ticks5s = 1000;
    n.playersPerTick = 1.0;
    n.underruns5s = 3;
    w.noteSink(n);
    w.noteSoloist("ready", 2);
    w.noteInput("spotify");
    CHECK(waitForContent(path, "soloist=ready stalls=2", 2000));
    const std::string c = readAll(path);
    CHECK(std::string(SR_VERSION).size() > 0);
    CHECK(c.rfind(std::string("radio305 ") + SR_VERSION + " up ", 0) == 0);
    const std::string l2 = "sink=native station=fd094486/52 mixer=installed\n";
    const std::string l3 = "block=0xe880000 ticks_5s=1000 players_per_tick=1.00 underruns_5s=3\n";
    const std::string l4 = "soloist=ready stalls=2\n";
    const std::string l5 = "input=spotify covers=none online=ok\n";
    const size_t p2 = c.find(l2), p3 = c.find(l3), p4 = c.find(l4), p5 = c.find(l5);
    const size_t p6 = p5 == std::string::npos ? std::string::npos : c.find("track=", p5);
    CHECK(p2 != std::string::npos && p3 != std::string::npos && p4 != std::string::npos &&
          p5 != std::string::npos && p6 != std::string::npos);
    CHECK(p2 < p3 && p3 < p4 && p4 < p5 && p5 < p6);
    CHECK(c.find("track=no\n", p6) == p6);
    CHECK(c.find("track=yes") == std::string::npos);
    CHECK(c.size() < 1024);
    // noteOnline: source "musicbrainz" formats as mb; paused is reflected.
    w.noteOnline("musicbrainz", true);
    CHECK(waitForContent(path, "input=spotify covers=mb online=paused", 2000));
  }

  // 2. SchemaWithTracks: redactTitle applied (CRLF and control bytes stripped).
  {
    const std::string path = dir + "/health_tracks.txt";
    HealthSnapshotWriter w;
    CHECK(w.start(path, 50ms, true));
    w.noteTrack("Bad\r\nTitle\t\x01x", "Artist\r\nName");
    CHECK(waitForContent(path, "track=BadTitle\tx by ArtistName\n", 2000));
    const std::string c = readAll(path);
    CHECK(c.find("track=BadTitle\tx by ArtistName\n") != std::string::npos);
    CHECK(c.find('\r') == std::string::npos);
    CHECK(c.find('\x01') == std::string::npos);
    // Long title is redacted/truncated with the ellipsis, never raw.
    w.noteTrack(std::string(60, 'A'), "B");
    const std::string cut = "track=" + std::string(40, 'A') + "\xE2\x80\xA6" + " by B\n";
    CHECK(waitForContent(path, cut, 2000));
    CHECK(readAll(path).size() < 1024);
  }

  // 3. LastWarnOmittedByDefault.
  {
    const std::string path = dir + "/health_nowarn.txt";
    HealthSnapshotWriter w;
    CHECK(w.start(path, 50ms));
    SinkNote n;
    n.stationHash = 0xFD094486u;
    w.noteSink(n);
    CHECK(waitForContent(path, "sink=native station=", 2000));
    CHECK(readAll(path).find("last-warn=") == std::string::npos);
  }

  // 4. LastWarnFixedCategory: fixed component name and monotonic seconds.
  {
    CHECK(std::string(componentName(Component::Soloist)) == "soloist");
    CHECK(std::string(componentName(Component::Http)) == "http");
    CHECK(std::string(componentName(Component::Dlna)) == "dlna");
    CHECK(std::string(componentName(Component::AirPlay)) == "airplay");
    CHECK(std::string(componentName(Component::Mixer)) == "mixer");
    CHECK(std::string(componentName(Component::Covers)) == "covers");
    CHECK(std::string(componentName(Component::Config)) == "config");
    CHECK(std::string(componentName(Component::Fs)) == "fs");
    const std::string path = dir + "/health_warn.txt";
    HealthSnapshotWriter w;
    CHECK(w.start(path, 50ms));
    w.noteWarn(Component::Soloist);
    CHECK(waitForContent(path, "last-warn=soloist at=", 2000));
    const std::string c = readAll(path);
    const size_t at = c.find("last-warn=soloist at=");
    CHECK(at != std::string::npos);
    if (at != std::string::npos) {
      const size_t start = at + std::string("last-warn=soloist at=").size();
      const size_t end = c.find('\n', start);
      CHECK(end != std::string::npos && end > start);
      bool digits = end != std::string::npos && end > start;
      for (size_t i = start; digits && i < end; ++i) digits = c[i] >= '0' && c[i] <= '9';
      CHECK(digits);  // monotonic seconds, not a wall-clock date
    }
  }

  // 5. AtomicWriteFailureNotFatal: missing parent dir, one throttled warn, keeps running.
  {
    const std::string bad = dir + "/missing-dir/health.txt";
    std::atomic<int> warns{0};
    std::mutex mu;
    std::string msg;
    HealthSnapshotWriter w;
    CHECK(w.start(bad, 20ms, false, [&](const std::string& m) {
      std::lock_guard<std::mutex> l(mu);
      ++warns;
      msg = m;
    }));
    std::this_thread::sleep_for(150ms);
    CHECK(warns.load() == 1);
    {
      std::lock_guard<std::mutex> l(mu);
      CHECK(msg.find("health: cannot write") != std::string::npos);
    }
    CHECK(::access(bad.c_str(), F_OK) != 0);
    w.stop();
  }

  // 6. DestructorNonBlocking: destructor signals and returns without joining.
  {
    const std::string path = dir + "/health_dtor.txt";
    std::chrono::steady_clock::time_point t0;
    {
      HealthSnapshotWriter w;
      CHECK(w.start(path, 10ms));
      std::this_thread::sleep_for(25ms);
      t0 = std::chrono::steady_clock::now();
    }
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    CHECK(elapsed < 100ms);
    std::this_thread::sleep_for(50ms);  // let the detached worker observe stop
  }

  // 7. ProducerThreadSafe: concurrent scalar producers, final file well-formed.
  {
    const std::string path = dir + "/health_threads.txt";
    HealthSnapshotWriter w;
    CHECK(w.start(path, 20ms));
    std::atomic<bool> go{true};
    std::thread t1([&] {
      uint32_t i = 0;
      while (go.load()) {
        SinkNote n;
        n.stationHash = 0xFD094486u;
        n.soundId = 52;
        n.mixer = MixerHealth::Installed;
        n.block = 0xE880000;
        n.ticks5s = ++i;
        n.playersPerTick = 1.0;
        n.underruns5s = 0;
        w.noteSink(n);
        std::this_thread::yield();
      }
    });
    std::thread t2([&] {
      unsigned i = 0;
      while (go.load()) {
        const unsigned n = i++;
        w.noteSoloist((n & 1) ? "ready" : "offline", n);
        std::this_thread::yield();
      }
    });
    std::thread t3([&] {
      unsigned i = 0;
      while (go.load()) {
        const unsigned n = i++;
        w.noteInput((n & 1) ? "spotify" : "local");
        std::this_thread::yield();
      }
    });
    std::this_thread::sleep_for(100ms);
    go.store(false);
    t1.join();
    t2.join();
    t3.join();
    std::this_thread::sleep_for(80ms);  // one more snapshot after the producers stopped
    const std::string c = readAll(path);
    const std::vector<std::string> lines = linesOf(c);
    CHECK(c.size() < 1024);
    CHECK(!c.empty() && c.back() == '\n');
    CHECK(lines.size() == 6);
    if (lines.size() == 6) {
      CHECK(lines[0].rfind(std::string("radio305 ") + SR_VERSION + " up ", 0) == 0);
      CHECK(lines[1] == "sink=native station=fd094486/52 mixer=installed");
      CHECK(lines[2].rfind("block=0xe880000 ticks_5s=", 0) == 0);
      CHECK(lines[2].find(" players_per_tick=1.00 underruns_5s=") != std::string::npos);
      CHECK(lines[3].rfind("soloist=", 0) == 0 && lines[3].find(" stalls=") != std::string::npos);
      CHECK(lines[4] == "input=local covers=none online=ok" ||
            lines[4] == "input=spotify covers=none online=ok");
      CHECK(lines[5] == "track=no");
    }
  }

  std::fprintf(stderr, "health_snapshot (%d failure(s))\n", g_fail);
  std::printf("health_snapshot (%d failure(s))\n", g_fail);
  return g_fail ? 1 : 0;
}
