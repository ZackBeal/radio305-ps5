// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// kill-pid.elf: SIGKILL the pid in /data/radio305/launcher/kill-pid.txt, but only if it is one of our
// payloads ("payload.elf"); logs to /data/radio305/launcher/kill-pid.log.
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
int main(void) {
  FILE* log = fopen("/data/radio305/launcher/kill-pid.log", "w");
  FILE* f = fopen("/data/radio305/launcher/kill-pid.txt", "r");
  int pid = -1;
  if (f) { if (fscanf(f, "%d", &pid) != 1) pid = -1; fclose(f); }
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
  struct kinfo_proc kp[2];
  size_t len = sizeof kp;
  memset(kp, 0, sizeof kp);
  const int ok = pid > 0 && !sysctl(mib, 4, kp, &len, 0, 0) && len && kp[0].ki_pid == pid && !strcmp(kp[0].ki_comm, "payload.elf");
  const int r = ok ? kill(pid, SIGKILL) : -1;
  if (log) fprintf(log, "pid %d (%s): %s\n", pid, ok ? kp[0].ki_comm : "not ours", r == 0 ? "killed" : "not killed"), fclose(log);
  return 0;
}
