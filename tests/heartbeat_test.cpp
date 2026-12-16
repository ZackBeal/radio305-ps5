// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Progress heartbeat: the writer touches the file only when the bumped counter
// advanced; an idle counter leaves the mtime alone, errors are rate-limited,
// and shutdown unlinks the file.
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

#include "heartbeat.hpp"

using namespace sr;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

namespace {

struct Timespec {
  time_t sec = 0;
  long nsec = 0;
  bool operator==(const Timespec& o) const { return sec == o.sec && nsec == o.nsec; }
  bool operator<(const Timespec& o) const { return sec < o.sec || (sec == o.sec && nsec < o.nsec); }
};

bool mtimeOf(const std::string& path, Timespec& out) {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return false;
  out = {st.st_mtim.tv_sec, st.st_mtim.tv_nsec};
  return true;
}

bool waitForMtimeChange(const std::string& path, const Timespec& before, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    Timespec now;
    if (mtimeOf(path, now) && before < now) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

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
  char buf[16];
  const size_t n = std::fread(buf, 1, sizeof buf, f);
  out.assign(buf, n);
  std::fclose(f);
  return out;
}

}  // namespace

int main() {
  const std::string dir = makeTempDir("heartbeat_test");
  CHECK(!dir.empty());
  if (dir.empty()) return 1;
  TempDirGuard guard{dir};
  const std::string path = dir + "/heartbeat";
  using namespace std::chrono_literals;

  // SinkTickScope RAII: destructor pulses the counter exactly once per scope.
  {
    const uint64_t before = heartbeatValue();
    { SinkTickScope beat; }
    CHECK(heartbeatValue() == before + 1);
    { SinkTickScope beat; (void)beat; }
    CHECK(heartbeatValue() == before + 2);
  }

  // Synchronous beats: write only on advance, idle beats leave the file alone.
  {
    uint64_t last = 0;
    auto lastErr = std::chrono::steady_clock::time_point{};
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(writeHeartbeatIfAdvanced(path, 0, last, lastErr, t0) == HeartbeatWriteResult::kSkipped);
    CHECK(::access(path.c_str(), F_OK) != 0);
    CHECK(writeHeartbeatIfAdvanced(path, 1, last, lastErr, t0) == HeartbeatWriteResult::kWritten);
    CHECK(readAll(path) == "ok\n");
    Timespec m1;
    CHECK(mtimeOf(path, m1));
    std::this_thread::sleep_for(30ms);
    CHECK(writeHeartbeatIfAdvanced(path, 1, last, lastErr, t0 + 1s) == HeartbeatWriteResult::kSkipped);
    Timespec m2;
    CHECK(mtimeOf(path, m2) && m1 == m2);
    CHECK(writeHeartbeatIfAdvanced(path, 2, last, lastErr, t0 + 2s) == HeartbeatWriteResult::kWritten);
    Timespec m3;
    CHECK(mtimeOf(path, m3) && m1 < m3);
  }

  // A pre-existing symlink at the old predictable path + ".tmp" must not
  // break the beat: the unique O_EXCL temp ignores it, the link target is
  // left untouched, and the symlink itself stays in place.
  {
    const std::string beatPath = dir + "/heartbeat-symlink";
    const std::string victim = dir + "/heartbeat-victim";
    FILE* f = std::fopen(victim.c_str(), "wb");
    CHECK(f != nullptr);
    if (f) {
      std::fputs("victim\n", f);
      std::fclose(f);
    }
    CHECK(::symlink(victim.c_str(), (beatPath + ".tmp").c_str()) == 0);
    std::vector<std::string> logs;
    const auto mock = [&logs](const std::string& m) { logs.push_back(m); };
    uint64_t last = 0;
    auto lastErr = std::chrono::steady_clock::time_point{};
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(writeHeartbeatIfAdvanced(beatPath, 1, last, lastErr, t0, mock) == HeartbeatWriteResult::kWritten);
    CHECK(writeHeartbeatIfAdvanced(beatPath, 2, last, lastErr, t0 + 1s, mock) == HeartbeatWriteResult::kWritten);
    CHECK(readAll(beatPath) == "ok\n");
    CHECK(readAll(victim) == "victim\n");  // never followed or truncated
    CHECK(logs.empty());
    struct stat st {};
    CHECK(::lstat((beatPath + ".tmp").c_str(), &st) == 0 && S_ISLNK(st.st_mode));
    CHECK(::unlink(beatPath.c_str()) == 0);
    CHECK(::unlink((beatPath + ".tmp").c_str()) == 0);
    CHECK(::unlink(victim.c_str()) == 0);
  }

  // ENOENT directory: error, no crash, logged once per 60 s (mock logger).
  {
    const std::string bad = dir + "/missing/heartbeat";
    std::vector<std::string> logs;
    const auto mock = [&logs](const std::string& m) { logs.push_back(m); };
    uint64_t last = 0;
    auto lastErr = std::chrono::steady_clock::time_point{};
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(writeHeartbeatIfAdvanced(bad, 1, last, lastErr, t0, mock) == HeartbeatWriteResult::kError);
    CHECK(logs.size() == 1 && last == 0);
    CHECK(writeHeartbeatIfAdvanced(bad, 2, last, lastErr, t0 + 1s, mock) == HeartbeatWriteResult::kError);
    CHECK(logs.size() == 1);  // rate-limited
    CHECK(writeHeartbeatIfAdvanced(bad, 3, last, lastErr, t0 + 61s, mock) == HeartbeatWriteResult::kError);
    CHECK(logs.size() == 2);
    CHECK(::access((bad + ".tmp").c_str(), F_OK) != 0);  // no litter left behind
  }

  // Threaded writer: a bumper thread drives it; idle counter -> frozen mtime;
  // dropping the running flag (or stop()) unlinks the file.
  {
    std::atomic<bool> running{true};
    std::atomic<int> errLogs{0};
    std::mutex mu;
    HeartbeatWriter writer;
    CHECK(writer.start(path, 20ms, &running,
                       [&errLogs, &mu](const std::string&) {
                         std::lock_guard<std::mutex> l(mu);
                         ++errLogs;
                       }));
    std::atomic<bool> bump{true};
    std::thread bumper([&bump] {
      while (bump.load()) {
        pulseSinkTick();
        std::this_thread::sleep_for(10ms);
      }
    });
    Timespec m1;
    bool appeared = false;
    for (int i = 0; i < 200 && !appeared; ++i) {  // up to ~2 s
      appeared = mtimeOf(path, m1);
      if (!appeared) std::this_thread::sleep_for(10ms);
    }
    CHECK(appeared);
    CHECK(waitForMtimeChange(path, m1, 2s));  // keeps advancing while bumped
    bump.store(false);
    bumper.join();
    std::this_thread::sleep_for(80ms);  // let the writer consume the last bump before snapshotting
    Timespec mIdle;
    CHECK(mtimeOf(path, mIdle));
    std::this_thread::sleep_for(150ms);  // several beats, no bumps
    Timespec mStill;
    CHECK(mtimeOf(path, mStill) && mIdle == mStill);
    running.store(false);  // like g_running dropping in main
    writer.stop();
    CHECK(::access(path.c_str(), F_OK) != 0);  // shutdown unlinks
    CHECK(errLogs.load() == 0);
  }

  // Threaded writer into a missing directory: survives, one rate-limited log.
  {
    std::atomic<int> errLogs{0};
    std::mutex mu;
    HeartbeatWriter writer;
    CHECK(writer.start(dir + "/missing/heartbeat", 20ms, nullptr,
                       [&errLogs, &mu](const std::string&) {
                         std::lock_guard<std::mutex> l(mu);
                         ++errLogs;
                       }));
    pulseSinkTick();
    std::this_thread::sleep_for(150ms);
    writer.stop();
    CHECK(errLogs.load() == 1);
  }

  std::fprintf(stderr, "heartbeat (%d failure(s))\n", g_fail);
  std::printf("heartbeat (%d failure(s))\n", g_fail);
  return g_fail ? 1 : 0;
}
