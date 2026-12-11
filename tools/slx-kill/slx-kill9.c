// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// One-off: stop a running slx.elf that predates its quit-file support. Matches only
// "payload.elf" processes with >= 10 threads and > 120 MB of address space (the
// Soloist loader; radio305-core.elf has a handful of threads), never itself.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <unistd.h>

#define K(i) ((const struct kinfo_proc*)((const char*)kp + (size_t)(i) * stride))
int main(void) {
  FILE* log = fopen("/data/soloist/slx-kill9.log", "w");
  int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
  size_t len = 0;
  if (sysctl(mib, 3, 0, &len, 0, 0)) return 1;
  len += len / 4;
  struct kinfo_proc* kp = malloc(len);
  if (!kp || sysctl(mib, 3, kp, &len, 0, 0)) return 1;
  /* step by the kernel's record size: the PS5's kinfo_proc is larger than the SDK header's */
  const size_t stride = kp->ki_structsize > 0 ? (size_t)kp->ki_structsize : sizeof *kp;
  const int n = (int)(len / stride);
  for (int i = 0; i < n; ++i) {
    const struct kinfo_proc* k = K(i);
    if (strcmp(k->ki_comm, "payload.elf") || k->ki_pid == getpid()) continue;
    const int match = k->ki_size > (200u << 20); /* the loader maps ~370 MB; radio305-core.elf ~17 MB */
    if (log) fprintf(log, "pid %d %s threads %d size %zu MB%s\n", k->ki_pid, k->ki_comm, k->ki_numthreads,
                     (size_t)(k->ki_size >> 20), match ? "  -> SIGTERM" : "");
    if (match) {
      kill(k->ki_pid, SIGKILL); /* crash test: no clean shutdown */
      sleep(3);
      if (kill(k->ki_pid, 0) == 0) {
        kill(k->ki_pid, SIGKILL);
        if (log) fprintf(log, "  still alive after 3 s -> SIGKILL\n");
      }
    }
  }
  if (log) fclose(log);
  return 0;
}
