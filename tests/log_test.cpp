// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Tiered logger (L5-1 / L5-14 / L5-16): level gate, per-call-site throttle,
// 1024-byte truncation marker, 0600 log files (also after rotation), and the
// gated-closed perf smoke check.
#undef NDEBUG
#include <cassert>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "platform/log.hpp"
#include "platform/platform.hpp"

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

off_t fileSize(const std::string& path) {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return -1;
  return st.st_size;
}

mode_t fileMode(const std::string& path) {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return 0777;
  return st.st_mode & 0777;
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

// The last message body in the log file (after the "[ts] " prefix).
std::string lastLogMsg(const std::string& path) {
  std::string contents = readAll(path);
  while (!contents.empty() && contents.back() == '\n') contents.pop_back();
  const size_t nl = contents.rfind('\n');
  std::string line = nl == std::string::npos ? contents : contents.substr(nl + 1);
  const size_t p = line.find("] ");
  return p == std::string::npos ? line : line.substr(p + 2);
}

}  // namespace

int main() {
  const std::string dir = makeTempDir("log_test");
  assert(!dir.empty());
  TempDirGuard guard{dir};
  assert(::chdir(dir.c_str()) == 0);

  // Host kDataDir is ./.radio305, resolved lazily on the first log call.
  const std::string logPath = dir + "/.radio305/radio305.log";
  const std::string oldLogPath = logPath + ".1";

  // Default level is Info.
  assert(gLogLevelAtomic.load() == int(LogLevel::Info));

  // shouldEmit per level.
  gLogLevelAtomic.store(int(LogLevel::Warn), std::memory_order_relaxed);
  assert(shouldEmit(LogLevel::Err));
  assert(shouldEmit(LogLevel::Warn));
  assert(!shouldEmit(LogLevel::Info));
  assert(!shouldEmit(LogLevel::Debug));
  gLogLevelAtomic.store(int(LogLevel::Info), std::memory_order_relaxed);
  assert(shouldEmit(LogLevel::Info));
  assert(!shouldEmit(LogLevel::Debug));

  // First log creates the file 0600. Pre-create a stale log with loose
  // permissions so the startup rename's chmod to 0600 is exercised too.
  assert(::mkdir((dir + "/.radio305").c_str(), 0700) == 0);
  {
    FILE* f = std::fopen(logPath.c_str(), "wb");
    assert(f != nullptr);
    std::fputs("stale\n", f);
    std::fclose(f);
    assert(::chmod(logPath.c_str(), 0644) == 0);
  }
  logInfo("hello log_test");
  assert(fileSize(logPath) > 0);
  assert(fileMode(logPath) == 0600);
  assert(fileMode(oldLogPath) == 0600);

  // Level filter: a gated-off line makes no file write.
  {
    const off_t before = fileSize(logPath);
    logDbg("this must not reach the file %d", 1);
    assert(fileSize(logPath) == before);
    logInfo("info does reach the file");
    assert(fileSize(logPath) > before);
    gLogLevelAtomic.store(int(LogLevel::Err), std::memory_order_relaxed);
    const off_t errBefore = fileSize(logPath);
    logInfo("suppressed at err level");
    assert(fileSize(logPath) == errBefore);
    logErr("error line at err level");
    assert(fileSize(logPath) > errBefore);
    // Legacy logf always emits, even when its Info level would be filtered out.
    const off_t legacyBefore = fileSize(logPath);
    logf("legacy logf still emits at err level");
    assert(fileSize(logPath) > legacyBefore);
    gLogLevelAtomic.store(int(LogLevel::Info), std::memory_order_relaxed);
  }

  // Truncation: a 2 KB format argument yields a line ending in "...".
  {
    const std::string big(2048, 'a');
    logInfo("%s", big.c_str());
    const std::string contents = readAll(logPath);
    assert(!contents.empty());
    std::string line = contents;
    while (!line.empty() && line.back() == '\n') line.pop_back();
    const size_t nl = line.rfind('\n');
    if (nl != std::string::npos) line = line.substr(nl + 1);
    assert(line.size() >= 3);
    assert(line.substr(line.size() - 3) == "...");
  }

  // Boundary: 1019 and 1020 bytes fit with no marker; 1021 truncates.
  {
    const std::string m1019(1019, 'b');
    logInfo("%s", m1019.c_str());
    assert(lastLogMsg(logPath) == m1019);
    const std::string m1020(1020, 'b');
    logInfo("%s", m1020.c_str());
    assert(lastLogMsg(logPath) == m1020);
    const std::string m1021(1021, 'b');
    logInfo("%s", m1021.c_str());
    assert(lastLogMsg(logPath) == std::string(1020, 'b') + "...");
  }

  // A pending throttle suffix survives the cap: the content is squeezed (with
  // a "..." marker) to make room, and the "[+N suppressed in Ts]" tail shows.
  {
    gThrottleSuppressed = 7;
    gThrottleWindowMs = 2000;  // rounds up to 2s
    const std::string big(2000, 'c');
    logInfo("%s", big.c_str());
    gThrottleSuppressed = 0;
    gThrottleWindowMs = 0;
    const std::string got = lastLogMsg(logPath);
    const std::string tail = " [+7 suppressed in 2s]";
    assert(got.size() == 1023);
    assert(got.size() > tail.size());
    assert(got.substr(got.size() - tail.size()) == tail);
    const std::string content = got.substr(0, got.size() - tail.size());
    assert(content.size() >= 3 && content.substr(content.size() - 3) == "...");
    assert(content.find_first_not_of('c') == content.size() - 3);
  }

  // Per-call-site throttle: opens once, then suppresses and counts; a reopen
  // snapshots and resets the count.
  {
    ThrottleSlot slot;
    gThrottleSuppressed = 0;
    gThrottleWindowMs = 0;
    assert(throttleOpen(slot, 60000));
    assert(slot.suppressed.load() == 0);
    assert(gThrottleSuppressed == 0);
    for (int i = 0; i < 3; ++i) assert(!throttleOpen(slot, 60000));
    assert(slot.suppressed.load() == 3);
    // cooldown 0 opens immediately; the snapshot moves to the emitter hand-off.
    assert(throttleOpen(slot, 0));
    assert(slot.suppressed.load() == 0);
    assert(gThrottleSuppressed == 3);
    // Clear the hand-off so the next direct log line has no suffix.
    gThrottleSuppressed = 0;
    gThrottleWindowMs = 0;
  }

  // Rotation keeps both the new log and .1 at 0600.
  {
    const std::string longLine(1000, 'r');
    for (int i = 0; i < 4300; ++i) logInfo("%s", longLine.c_str());
    assert(fileSize(oldLogPath) > 0);
    assert(fileMode(oldLogPath) == 0600);
    assert(fileMode(logPath) == 0600);
  }

  // Perf smoke check: gated-closed SR_LOGT takes no mutex / file work.
  // min-over-rounds resists scheduler preemption; the volatile sink prevents
  // the compiler from hoisting the atomic load out of the inner loop.
  {
    gLogLevelAtomic.store(int(LogLevel::Info), std::memory_order_relaxed);
    double minNs = 1e30;
    for (int round = 0; round < 100; ++round) {
      volatile int sink = 0;
      const auto t0 = std::chrono::steady_clock::now();
      for (int i = 0; i < 10000; ++i) {
        SR_LOGT(::sr::LogLevel::Debug, 1000u, "gated %d", i);
        sink += int(::sr::shouldEmit(LogLevel::Debug));
      }
      const auto t1 = std::chrono::steady_clock::now();
      const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / 10000.0;
      if (ns < minNs) minNs = ns;
      (void)sink;
    }
    std::printf("log_test: gated SR_LOGT min %.2f ns/call (100x10000)\n", minNs);
    assert(minNs < 200.0);
  }

  std::printf("log_test: ok\n");
  return 0;
}
