// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
/* Host tests for sr-launch's standalone atomic writer
 * (tools/sr-launch/atomic_write.c): content and mode, symlinks at the temp
 * and at the target, and the ENOENT failure path. */
#include <sys/stat.h>
#include <unistd.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "atomic_write.h"

static int failures;

#define CHECK(cond)                                                                 \
  do {                                                                              \
    if (!(cond)) {                                                                  \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
      ++failures;                                                                   \
    }                                                                               \
  } while (0)

static int make_temp_dir(const char* prefix, char* out, size_t cap) {
  const char* bases[3];
  size_t nb = 0;
  const char* env = getenv("TMPDIR");
  if (env && *env) bases[nb++] = env;
  bases[nb++] = "/tmp/opencode";
  bases[nb++] = "/tmp";
  for (size_t i = 0; i < nb; ++i) {
    const int n = snprintf(out, cap, "%s/%s_XXXXXX", bases[i], prefix);
    if (n < 0 || (size_t)n >= cap) continue;
    if (mkdtemp(out)) return 0;
  }
  return -1;
}

static int read_all(const char* path, char* out, size_t cap) {
  FILE* f = fopen(path, "rb");
  if (!f) return -1;
  const size_t n = fread(out, 1, cap, f);
  fclose(f);
  return (int)n;
}

int main(void) {
  char dir[512];
  if (make_temp_dir("sr_launch_atomic_test", dir, sizeof dir) != 0) {
    printf("FAIL: cannot create temp dir\n");
    return 1;
  }
  char path[768];
  char tmp0[1024];
  char tmp1[1024];
  char buf[64];
  struct stat st;

  /* A stale symlink at the first temp slot (seq 0: this is the process's
   * first write) must not be followed: the writer retries the next slot and
   * publishes, leaving the link untouched. Keep this case first. */
  {
    snprintf(path, sizeof path, "%s/symlink-tmp", dir);
    snprintf(tmp0, sizeof tmp0, "%s.tmp.%ld.0", path, (long)getpid());
    CHECK(symlink("/dev/null", tmp0) == 0);
    CHECK(sr_launch_atomic_write(path, "beat\n", 5) == 0);
    const int n = read_all(path, buf, sizeof buf);
    CHECK(n == 5 && memcmp(buf, "beat\n", 5) == 0);
    CHECK(lstat(tmp0, &st) == 0 && S_ISLNK(st.st_mode)); /* never followed */
    snprintf(tmp1, sizeof tmp1, "%s.tmp.%ld.1", path, (long)getpid());
    CHECK(access(tmp1, F_OK) != 0); /* renamed away, no litter */
    unlink(path);
    unlink(tmp0);
  }

  /* Happy path: content verified, mode fixed to 0600. */
  {
    snprintf(path, sizeof path, "%s/happy", dir);
    CHECK(sr_launch_atomic_write(path, "hello\n", 6) == 0);
    const int n = read_all(path, buf, sizeof buf);
    CHECK(n == 6 && memcmp(buf, "hello\n", 6) == 0);
    CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
    unlink(path);
  }

  /* A symlink at the final path is replaced by rename, not followed: the
   * published file is a regular file at path. */
  {
    snprintf(path, sizeof path, "%s/target-link", dir);
    CHECK(symlink("/dev/null", path) == 0);
    CHECK(sr_launch_atomic_write(path, "published\n", 10) == 0);
    CHECK(lstat(path, &st) == 0 && S_ISREG(st.st_mode));
    const int n = read_all(path, buf, sizeof buf);
    CHECK(n == 10 && memcmp(buf, "published\n", 10) == 0);
    unlink(path);
  }

  /* Open failure (missing directory): -1 and errno from the open. */
  {
    snprintf(path, sizeof path, "%s/missing-dir/file", dir);
    errno = 0;
    CHECK(sr_launch_atomic_write(path, "x", 1) == -1);
    CHECK(errno == ENOENT);
  }

  rmdir(dir);
  printf("sr_launch_atomic (%d failure(s))\n", failures);
  return failures == 0 ? 0 : 1;
}
