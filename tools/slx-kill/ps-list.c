// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// List processes (pid, name, threads, VM size) to /data/soloist/ps.log. Read-only.
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <unistd.h>
#define K(i) ((const struct kinfo_proc*)((const char*)kp + (size_t)(i) * stride))
int main(void) {
  FILE* log = fopen("/data/soloist/ps.log", "w");
  int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
  size_t len = 0;
  if (sysctl(mib, 3, 0, &len, 0, 0)) { if (log) fprintf(log, "sysctl size failed\n"); return 1; }
  len += len / 4;
  struct kinfo_proc* kp = malloc(len);
  if (!kp || sysctl(mib, 3, kp, &len, 0, 0)) { if (log) fprintf(log, "sysctl failed\n"); return 1; }
  /* step by the kernel's record size: the PS5's kinfo_proc is larger than the SDK header's */
  const size_t stride = kp->ki_structsize > 0 ? (size_t)kp->ki_structsize : sizeof *kp;
  const int n = (int)(len / stride);
  if (log) fprintf(log, "%d processes (kinfo_proc %zu bytes, first ki_structsize %d), me %d\n", n, sizeof *kp, kp->ki_structsize, getpid());
  for (int i = 0; i < n && log; ++i)
    fprintf(log, "pid %5d %-20s threads %3d size %6zu MB\n", K(i)->ki_pid, K(i)->ki_comm, K(i)->ki_numthreads, (size_t)(K(i)->ki_size >> 20));
  if (log) fclose(log);
  return 0;
}
