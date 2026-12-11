// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// kill-payloads.elf: SIGKILL every process named KILL_NAME (default "payload.elf": our payloads: radio305,
// slx, sr-launch, radio-probe) except itself. Build with -DKILL_NAME=\"vi-patch.elf\" for kill-vipatch.elf. No file access and no notifications, so it still
// works while the console's storage or shell is stuck. Result: a klog line only.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <unistd.h>

#ifndef KILL_NAME
#define KILL_NAME "payload.elf"
#endif

int main(void) {
  int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
  size_t len = 0;
  if (sysctl(mib, 3, NULL, &len, NULL, 0) || !len) return 1;
  len += len / 4;
  char* buf = malloc(len);
  if (!buf || sysctl(mib, 3, buf, &len, NULL, 0)) return 1;
  const pid_t me = getpid();
  int killed = 0;
  for (size_t o = 0; o + sizeof(struct kinfo_proc) <= len;) {
    const struct kinfo_proc* kp = (const struct kinfo_proc*)(buf + o);
    if (kp->ki_structsize <= 0) break;
    if (kp->ki_pid != me && !strcmp(kp->ki_comm, KILL_NAME) && kill(kp->ki_pid, SIGKILL) == 0) {
      printf("kill-payloads: killed pid %d\n", (int)kp->ki_pid);
      ++killed;
    }
    o += (size_t)kp->ki_structsize;
  }
  printf("kill-payloads: %d killed\n", killed);
  free(buf);
  return 0;
}
