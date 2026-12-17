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

void logf(const char* fmt, ...) {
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
    return std::fopen(path.c_str(), "w");
  }();
  static long size = 0;
  char msg[1024];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  std::lock_guard<std::mutex> l(mu);
  std::fprintf(stderr, "[radio305] %s\n", msg);
  if (file && size > kMaxLog) {
    std::fclose(file);
    std::rename(path.c_str(), (path + ".1").c_str());
    file = std::fopen(path.c_str(), "w");
    size = 0;
  }
  if (file) {
    const int n = std::fprintf(file, "[%ld.%03ld] %s\n", long(ts.tv_sec), ts.tv_nsec / 1000000, msg);
    if (n > 0) size += n;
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
