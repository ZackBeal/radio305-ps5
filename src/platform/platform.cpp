// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "platform.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <ctime>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>

#ifdef SR_PS5
// Commonly used shape in PS5 homebrew; verify against your SDK version.
extern "C" {
typedef struct {
  char unused[45];
  char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t*, size_t, int);
}
#endif

namespace sr {

std::atomic<int> gLogLevelAtomic{int(LogLevel::Info)};
thread_local uint32_t gThrottleSuppressed = 0;
thread_local uint32_t gThrottleWindowMs = 0;

namespace {

uint64_t monotonicMs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000u + uint64_t(ts.tv_nsec) / 1000000u;
}

// Opens the log file 0600, refusing to follow a symlink. Returns nullptr on
// failure (the caller then logs to stderr only).
FILE* openLogFile(const std::string& path) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
  if (fd < 0) return nullptr;
  (void)::fchmod(fd, 0600);  // best effort: legacy log files may predate the 0600 mode
  FILE* f = ::fdopen(fd, "w");
  if (!f) ::close(fd);
  return f;
}

}  // namespace

bool throttleOpen(ThrottleSlot& slot, uint32_t cooldownMs) {
  const uint64_t now = monotonicMs();
  uint64_t last = slot.lastEmitMs.load(std::memory_order_relaxed);
  for (;;) {
    if (last != 0 && now - last < cooldownMs) {
      slot.suppressed.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    if (slot.lastEmitMs.compare_exchange_weak(last, now, std::memory_order_relaxed)) break;
  }
  gThrottleSuppressed = slot.suppressed.exchange(0, std::memory_order_relaxed);
  gThrottleWindowMs = cooldownMs;
  return true;
}

void logf(const char* fmt, ...) {
  // Legacy logf is intentionally not level-filtered: existing call sites emit
  // warnings/errors through it, so it must always reach the log.
  va_list ap;
  va_start(ap, fmt);
  logfBodyV(LogLevel::Info, fmt, ap);
  va_end(ap);
}

void logfBody(LogLevel level, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  logfBodyV(level, fmt, ap);
  va_end(ap);
}

void logfBodyV(LogLevel level, const char* fmt, va_list ap) {
  (void)level;  // the line format is unchanged; the gate is the level's only job
  // stderr (klog under elfldr, if it redirects) and <kDataDir>/radio305.log, which can be
  // fetched over FTP. At each start the previous run's log moves to radio305.log.1 (so a
  // restart never destroys the evidence of what happened before it); past kMaxLog the current one
  // moves there too (one old copy kept), so a session of days can't fill the disk.
  static constexpr long kMaxLog = 4L << 20;
  static std::mutex mu;
  static const std::string path = std::string(kDataDir) + "/radio305.log";
  static FILE* file = [] {
    ensureDir(kDataDir);
    std::rename(path.c_str(), (path + ".1").c_str());  // (no previous log: nothing happens)
    (void)::chmod((path + ".1").c_str(), 0600);
    return openLogFile(path);
  }();
  static long size = 0;

  const uint32_t suppressed = gThrottleSuppressed;
  const uint32_t windowMs = gThrottleWindowMs;
  gThrottleSuppressed = 0;

  // Format the suppression tail first so the content budget can reserve room
  // for it: the "[+N suppressed in Ts]" suffix must always survive the cap.
  char tail[48] = {};
  size_t tailLen = 0;
  if (suppressed > 0) {
    const int sn = std::snprintf(tail, sizeof tail, " [+%u suppressed in %us]", suppressed,
                                 (windowMs + 999u) / 1000u);
    if (sn > 0 && size_t(sn) < sizeof tail)
      tailLen = size_t(sn);
    else
      tail[0] = '\0';
  }

  char msg[1024];
  // 1023 bytes of line (1024 minus NUL) split into content + optional "..." +
  // tail; with no tail contentCap is 1020 and the marker sits at 1020..1022.
  const size_t budget = sizeof(msg) - 1 - tailLen;
  const size_t contentCap = budget > 3 ? budget - 3 : 0;
  const int n = std::vsnprintf(msg, contentCap + 1, fmt, ap);
  size_t len = 0;
  if (n < 0) {
    msg[0] = '\0';
  } else if (size_t(n) > contentCap) {
    msg[contentCap] = '.';
    msg[contentCap + 1] = '.';
    msg[contentCap + 2] = '.';
    len = contentCap + 3;
  } else {
    len = size_t(n);
  }
  if (tailLen > 0) {
    std::memcpy(msg + len, tail, tailLen);
    len += tailLen;
  }
  msg[len] = '\0';
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  std::lock_guard<std::mutex> l(mu);
  std::fprintf(stderr, "[radio305] %s\n", msg);
  if (file && size > kMaxLog) {
    std::fclose(file);
    std::rename(path.c_str(), (path + ".1").c_str());
    (void)::chmod((path + ".1").c_str(), 0600);
    file = openLogFile(path);
    size = 0;
  }
  if (file) {
    const int written = std::fprintf(file, "[%ld.%03ld] %s\n", long(ts.tv_sec), ts.tv_nsec / 1000000, msg);
    if (written > 0) size += written;
    std::fflush(file);
  }
}

void notify(const std::string& msg) {
#ifdef SR_PS5
  notify_request_t req{};
  std::snprintf(req.message, sizeof(req.message), "%s", msg.c_str());
  sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
#endif
  logf("notify: %s", msg.c_str());
}

bool ensureDir(const char* path) {
  return mkdir(path, 0700) == 0 || errno == EEXIST;
}

bool readFile(const std::string& path, std::string& out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  return true;
}

bool writeFilePrivate(const std::string& path, const std::string& data) {
  const std::string tmp = path + ".tmp";
  const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) return false;
  bool ok = true;
  size_t off = 0;
  while (off < data.size()) {
    const ssize_t w = write(fd, data.data() + off, data.size() - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
    if (w == 0) {
      ok = false;
      break;
    }
    off += size_t(w);
  }
  if (ok) {
    while (fsync(fd) != 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
  }
  if (close(fd) != 0) ok = false;
  if (!ok) {
    unlink(tmp.c_str());
    return false;
  }
  if (rename(tmp.c_str(), path.c_str()) != 0) {
    unlink(tmp.c_str());
    return false;
  }
  return true;
}

}  // namespace sr
