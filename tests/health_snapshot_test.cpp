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
#include <cstring>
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
    CHECK(c.find("soloist-vitals ", p6) != std::string::npos);
    CHECK(c.size() < 1024);
    // noteOnline: source "musicbrainz" formats as mb; paused is reflected.
    w.noteOnline("musicbrainz", true);
    CHECK(waitForContent(path, "input=spotify covers=mb online=paused", 2000));
    // noteSoloist("stalled", ...) renders the stalled state, not connecting.
    w.noteSoloist("stalled", 3);
    CHECK(waitForContent(path, "soloist=stalled stalls=3", 2000));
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
    CHECK(lines.size() == 7);
    if (lines.size() == 7) {
      CHECK(lines[0].rfind(std::string("radio305 ") + SR_VERSION + " up ", 0) == 0);
      CHECK(lines[1] == "sink=native station=fd094486/52 mixer=installed");
      CHECK(lines[2].rfind("block=0xe880000 ticks_5s=", 0) == 0);
      CHECK(lines[2].find(" players_per_tick=1.00 underruns_5s=") != std::string::npos);
      CHECK(lines[3].rfind("soloist=", 0) == 0 && lines[3].find(" stalls=") != std::string::npos);
      CHECK(lines[4] == "input=local covers=none online=ok" ||
            lines[4] == "input=spotify covers=none online=ok");
      CHECK(lines[5] == "track=no");
      CHECK(lines[6].rfind("soloist-vitals ", 0) == 0);
      CHECK(lines[6].find(" pcm_age_ms=") != std::string::npos);
      CHECK(lines[6].find(" rss_kb=") != std::string::npos);
      CHECK(lines[6].find(" open_fds=") != std::string::npos);
    }
  }

  // 9. SoloistVitalsFormatting: ages, counters, unseen -> -1, reset.
  {
    SoloistVitals& v = soloistVitals();
    v.reset();
    const std::string unseen = formatSoloistVitalsLine(5000, -1, -1);
    CHECK(unseen.rfind("soloist-vitals ", 0) == 0);
    CHECK(unseen.find("pcm_age_ms=-1") != std::string::npos);
    CHECK(unseen.find("audio_age_ms=-1") != std::string::npos);
    CHECK(unseen.find("ws_age_ms=-1") != std::string::npos);
    CHECK(unseen.find("cmd_age_ms=-1") != std::string::npos);
    CHECK(unseen.find("flush_to_pcm_ms=0") != std::string::npos);
    CHECK(unseen.find("flush_age_ms=") == std::string::npos);
    CHECK(unseen.find("ws_reconnects=0") != std::string::npos);
    CHECK(unseen.find("pcm_drops_total=0") != std::string::npos);
    CHECK(unseen.find("rss_kb=-1") != std::string::npos);
    CHECK(unseen.find("open_fds=-1") != std::string::npos);
    CHECK(!unseen.empty() && unseen.back() == '\n');
    CHECK(unseen.find('\n') == unseen.size() - 1);

    v.lastPcmMs.store(4000, std::memory_order_relaxed);
    v.lastActiveAudioMs.store(2500, std::memory_order_relaxed);
    v.lastWsRxMs.store(5000, std::memory_order_relaxed);
    v.wsPollLagMaxMs.store(37, std::memory_order_relaxed);
    v.wsReconnects.store(3, std::memory_order_relaxed);
    v.wsStallsTotal.store(2, std::memory_order_relaxed);
    v.connectFails.store(4, std::memory_order_relaxed);
    v.backoffMs.store(500, std::memory_order_relaxed);
    v.pcmQDepth.store(6, std::memory_order_relaxed);
    v.pcmQMax.store(16, std::memory_order_relaxed);
    v.pcmDropsTotal.store(9, std::memory_order_relaxed);
    v.cmdSent.store(11, std::memory_order_relaxed);
    v.cmdFail.store(5, std::memory_order_relaxed);
    v.lastCmdMs.store(4500, std::memory_order_relaxed);
    v.flushEpoch.store(7, std::memory_order_relaxed);
    v.lastFlushToPcmMs.store(4900, std::memory_order_relaxed);
    v.lastHangSeq.store(8, std::memory_order_relaxed);
    const std::string seen = formatSoloistVitalsLine(5000, 12345, 9);
    CHECK(seen.find("pcm_age_ms=1000") != std::string::npos);
    CHECK(seen.find("audio_age_ms=2500") != std::string::npos);
    CHECK(seen.find("ws_age_ms=0") != std::string::npos);
    CHECK(seen.find("cmd_age_ms=500") != std::string::npos);
    CHECK(seen.find("flush_to_pcm_ms=4900") != std::string::npos);  // a duration, not nowMs - ts
    CHECK(seen.find("ws_poll_lag_max_ms=37") != std::string::npos);
    CHECK(seen.find("ws_reconnects=3") != std::string::npos);
    CHECK(seen.find("ws_stalls_total=2") != std::string::npos);
    CHECK(seen.find("connect_fails=4") != std::string::npos);
    CHECK(seen.find("backoff_ms=500") != std::string::npos);
    CHECK(seen.find("pcm_q_depth=6") != std::string::npos);
    CHECK(seen.find("pcm_q_max=16") != std::string::npos);
    CHECK(seen.find("pcm_drops_total=9") != std::string::npos);
    CHECK(seen.find("cmd_sent=11") != std::string::npos);
    CHECK(seen.find("cmd_fail=5") != std::string::npos);
    CHECK(seen.find("flush_epoch=7") != std::string::npos);
    CHECK(seen.find("last_hang_seq=8") != std::string::npos);
    CHECK(seen.find("rss_kb=12345") != std::string::npos);
    CHECK(seen.find("open_fds=9") != std::string::npos);

    // A timestamp ahead of now clamps to 0 instead of underflowing.
    v.lastPcmMs.store(6000, std::memory_order_relaxed);
    CHECK(formatSoloistVitalsLine(5000, 0, 0).find("pcm_age_ms=0") != std::string::npos);

    v.reset();
    const std::string after = formatSoloistVitalsLine(5000, 0, 0);
    CHECK(after.find("pcm_age_ms=-1") != std::string::npos);
    CHECK(after.find("ws_reconnects=0") != std::string::npos);
    CHECK(after.find("flush_epoch=0") != std::string::npos);
    CHECK(after.find("last_hang_seq=0") != std::string::npos);
  }

  // 10. Seqlock stress: a writer updates every SinkNote field with correlated
  // values while the snapshot thread renders; every rendered snapshot must be
  // internally coherent (zero torn reads).
  {
    const std::string path = dir + "/health_seqlock_stress.txt";
    HealthSnapshotWriter w;
    CHECK(w.start(path, 2ms));
    std::atomic<bool> go{true};
    std::atomic<uint64_t> updates{0};
    std::thread writer([&] {
      uint32_t k = 1;
      while (go.load(std::memory_order_relaxed)) {
        SinkNote n;
        n.stationHash = k;
        n.soundId = int(k);
        n.mixer = (k & 1u) ? MixerHealth::Installed : MixerHealth::Standby;
        n.block = uint64_t(k) * 0x1000u;
        n.ticks5s = k * 7u;
        n.playersPerTick = double(k);
        n.underruns5s = k * 3u;
        w.noteSink(n);
        updates.fetch_add(1, std::memory_order_relaxed);
        if (++k > 1000) k = 1;
        if ((k & 63u) == 0) std::this_thread::yield();
      }
    });
    size_t checked = 0;
    size_t seenChanges = 0;
    uint32_t lastHash = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
    while (std::chrono::steady_clock::now() < deadline) {
      const std::string c = readAll(path);
      if (c.empty()) {
        std::this_thread::yield();
        continue;
      }
      const std::vector<std::string> lines = linesOf(c);
      if (lines.size() < 3) {
        std::this_thread::yield();
        continue;
      }
      uint32_t hash = 0;
      int soundId = 0;
      char mixer[16] = {};
      unsigned long long block = 0;
      unsigned ticks = 0;
      double ppt = 0.0;
      unsigned under = 0;
      const int a = std::sscanf(lines[1].c_str(), "sink=native station=%x/%d mixer=%15s", &hash, &soundId,
                                mixer);
      const int b = std::sscanf(lines[2].c_str(),
                                "block=0x%llx ticks_5s=%u players_per_tick=%lf underruns_5s=%u", &block,
                                &ticks, &ppt, &under);
      if (a != 3 || b != 4) {
        CHECK(a == 3 && b == 4);
        break;
      }
      if (hash == 0 && soundId == -1 && std::strcmp(mixer, "off") == 0 && block == 0 && ticks == 0 &&
          ppt == 0.0 && under == 0) {
        continue;  // the default pre-writer snapshot
      }
      const uint32_t k = hash;
      CHECK(k >= 1u && k <= 1000u);
      CHECK(soundId == int(k));
      CHECK(std::strcmp(mixer, (k & 1u) ? "installed" : "standby") == 0);
      CHECK(block == uint64_t(k) * 0x1000u);
      CHECK(ticks == k * 7u);
      CHECK(under == k * 3u);
      CHECK(ppt > double(k) - 0.006 && ppt < double(k) + 0.006);
      ++checked;
      if (hash != lastHash) {
        ++seenChanges;
        lastHash = hash;
      }
      if ((checked & 7u) == 0) std::this_thread::yield();
    }
    go.store(false);
    writer.join();
    CHECK(checked > 0);
    CHECK(seenChanges > 1);
    CHECK(updates.load() > 1000);
    w.stop();
  }

  std::fprintf(stderr, "health_snapshot (%d failure(s))\n", g_fail);
  std::printf("health_snapshot (%d failure(s))\n", g_fail);
  return g_fail ? 1 : 0;
}
