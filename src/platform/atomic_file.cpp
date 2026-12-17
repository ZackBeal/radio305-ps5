// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "platform/atomic_file.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>

namespace sr::atomic_file {
namespace {

// Per-process temp-name sequence. Never reset: every attempt takes a fresh
// value, so two writers (threads or a retry loop) always pick distinct names.
std::atomic<std::uint64_t> g_seq{0};

// Best-effort fsync of `path`'s parent directory so the rename itself is
// durable. Some platforms/filesystems (PS5) refuse directory fsync with
// EINVAL, EROFS or EBADF: every failure here is ignored, since the rename has
// already succeeded.
void fsyncParent(const std::string& path) {
  std::string dir = path;
  const auto slash = dir.find_last_of('/');
  if (slash == std::string::npos) dir = ".";
  else if (slash == 0) dir = "/";
  else dir.resize(slash);
  const int dfd = ::open(dir.c_str(), O_RDONLY);
  if (dfd < 0) return;
  while (::fsync(dfd) != 0 && errno == EINTR) {
  }
  ::close(dfd);
}

// Keep the first error: a later close() failure must not hide a write error.
void recordFirst(int& saved, int e) {
  if (!saved) saved = e;
}

}  // namespace

bool write(const std::string& path, const void* data, size_t len, std::string* err) {
  int savedErrno = 0;
  int fd = -1;
  std::string tmp;
  for (int attempt = 0; attempt < 100; ++attempt) {
    tmp = path + ".tmp." + std::to_string(::getpid()) + "." +
          std::to_string(g_seq.fetch_add(1, std::memory_order_relaxed));
    fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd >= 0) {
      savedErrno = 0;  // clear a stale EEXIST from a prior retry
      break;
    }
    savedErrno = errno;
    if (savedErrno != EEXIST) break;
  }
  if (fd < 0) {
    if (err) *err = std::strerror(savedErrno);
    return false;
  }

  const char* p = static_cast<const char*>(data);
  size_t off = 0;
  while (off < len) {
    const ssize_t w = ::write(fd, p + off, len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      savedErrno = errno;
      break;
    }
    if (w == 0) {
      savedErrno = EIO;
      break;
    }
    off += size_t(w);
  }
  if (!savedErrno) {
    while (::fsync(fd) != 0) {
      if (errno == EINTR) continue;
      savedErrno = errno;
      break;
    }
  }
  if (::close(fd) != 0) recordFirst(savedErrno, errno);
  if (savedErrno) {
    ::unlink(tmp.c_str());
    if (err) *err = std::strerror(savedErrno);
    return false;
  }
  if (::rename(tmp.c_str(), path.c_str()) != 0) {
    const int e = errno;
    ::unlink(tmp.c_str());
    if (err) *err = std::strerror(e);
    return false;
  }
  fsyncParent(path);
  if (err) err->clear();
  return true;
}

bool write(const std::string& path, const std::string& data, std::string* err) {
  return write(path, data.data(), data.size(), err);
}

}  // namespace sr::atomic_file
