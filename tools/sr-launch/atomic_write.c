// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "atomic_write.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

/* The temp path is path + ".tmp." + pid + "." + seq; a full path longer than
 * this fails early (ENAMETOOLONG) rather than truncating the name. */
#define SR_ATOMIC_PATH_MAX 256

/* Per-process temp-name sequence. Never reset: every attempt takes a fresh
 * value, so two writers always pick distinct names. */
static _Atomic uint64_t g_seq;

/* Best-effort fsync of the parent directory so the rename itself is durable.
 * PS5 refuses directory fsync (EINVAL/EROFS/EBADF); every failure is ignored,
 * since the rename has already succeeded. */
static void sr_atomic_fsync_parent(const char* path) {
  char dir[SR_ATOMIC_PATH_MAX];
  const size_t n = strlen(path);
  if (n >= sizeof dir) return;
  memcpy(dir, path, n + 1);
  char* slash = strrchr(dir, '/');
  if (!slash) {
    dir[0] = '.';
    dir[1] = '\0';
  } else if (slash == dir) {
    slash[1] = '\0';
  } else {
    *slash = '\0';
  }
  const int dfd = open(dir, O_RDONLY | O_CLOEXEC);
  if (dfd < 0) return;
  while (fsync(dfd) != 0 && errno == EINTR) {
  }
  close(dfd);
}

int sr_launch_atomic_write(const char* path, const void* data, size_t len) {
  if (!path || (len > 0 && !data)) {
    errno = EINVAL;
    return -1;
  }
  char tmp[SR_ATOMIC_PATH_MAX];
  int saved = 0;
  int fd = -1;
  for (int attempt = 0; attempt < 100; ++attempt) {
    const uint64_t seq = atomic_fetch_add_explicit(&g_seq, 1, memory_order_relaxed);
    const int n = snprintf(tmp, sizeof tmp, "%s.tmp.%ld.%llu", path, (long)getpid(),
                           (unsigned long long)seq);
    if (n < 0 || (size_t)n >= sizeof tmp) {
      errno = ENAMETOOLONG;
      return -1;
    }
    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
      saved = 0;  /* clear a stale EEXIST from a prior retry */
      break;
    }
    saved = errno;
    if (saved != EEXIST) break;
  }
  if (fd < 0) {
    errno = saved;
    return -1;
  }

  const char* p = (const char*)data;
  size_t off = 0;
  while (off < len) {
    const ssize_t w = write(fd, p + off, len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      saved = errno;
      break;
    }
    if (w == 0) {
      saved = EIO;
      break;
    }
    off += (size_t)w;
  }
  if (!saved) {
    while (fsync(fd) != 0) {
      if (errno == EINTR) continue;
      saved = errno;
      break;
    }
  }
  if (close(fd) != 0 && !saved) saved = errno;
  if (saved) {
    unlink(tmp);
    errno = saved;
    return -1;
  }
  if (rename(tmp, path) != 0) {
    const int e = errno;
    unlink(tmp);
    errno = e;
    return -1;
  }
  sr_atomic_fsync_parent(path);
  return 0;
}
