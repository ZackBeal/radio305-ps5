// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// kill-payloads.elf: SIGKILL every process named KILL_NAME (default "payload.elf": our payloads: radio305,
// slx, sr-launch, radio-probe) except itself and the sr-launch watchdog named in
// /data/radio305/launcher/pid (plus its ancestors). Build with -DKILL_NAME=\"vi-patch.elf\" for
// kill-vipatch.elf. The only file access is that one pidfile read, so it fails closed (exit 2, nothing
// killed) when the pidfile is missing/invalid, unless -f/--force is given. Result: klog lines only.
#include <ctype.h>
#include <limits.h>
#include <stddef.h>
#include <sys/types.h>

#ifndef KILL_PAYLOADS_HOST_TEST
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <unistd.h>
#endif

#ifndef KILL_NAME
#define KILL_NAME "payload.elf"
#endif

#define LAUNCHER_PIDFILE "/data/radio305/launcher/pid"
#define SKIP_MAX 32

static int pid_in_set(const pid_t* set, int n, pid_t pid) {
  for (int i = 0; i < n; ++i) {
    if (set[i] == pid) return 1;
  }
  return 0;
}

static const struct kinfo_proc* kp_at(const struct kinfo_proc* kp, size_t i, size_t stride) {
  return (const struct kinfo_proc*)((const char*)kp + i * stride);
}

/* Skip set for the launcher: itself plus its ppid chain up to pid 1. The kinfo array is the
 * pid -> ppid map (entries are stride bytes apart, the PS5 record is larger than the SDK's).
 * Stops at pid 1, pid 0/missing parent, a repeated pid (cycle) or out_cap entries. Returns the
 * number of entries written to out (0 when there is no launcher pid to protect). */
static int build_skip_set(const struct kinfo_proc* kp, size_t n, size_t stride, pid_t launcher, pid_t* out,
                          size_t out_cap) {
  if (launcher <= 0 || !out || !out_cap) return 0;
  if (stride == 0) stride = sizeof(struct kinfo_proc);
  int count = 0;
  pid_t cur = launcher;
  while (cur > 0 && (size_t)count < out_cap) {
    if (pid_in_set(out, count, cur)) break; /* cycle */
    out[count++] = cur;
    if (cur == 1) break;
    pid_t ppid = 0;
    int found = 0;
    if (kp) {
      for (size_t i = 0; i < n; ++i) {
        const struct kinfo_proc* e = kp_at(kp, i, stride);
        if (e->ki_pid == cur) {
          ppid = e->ki_ppid;
          found = 1;
          break;
        }
      }
    }
    if (!found || ppid <= 0) break;
    cur = ppid;
  }
  return count;
}

/* Decimal pid text: surrounding whitespace ok, otherwise digits only and > 0 (no sign, no junk,
 * no overflow). Returns 0 on success, -1 when invalid. */
static int parse_launcher_pid_text(const char* buf, size_t len, pid_t* out) {
  if (!buf || !out || !len) return -1;
  size_t b = 0;
  size_t e = len;
  while (b < e && isspace((unsigned char)buf[b])) ++b;
  while (e > b && isspace((unsigned char)buf[e - 1])) --e;
  if (b >= e) return -1;
  long value = 0;
  for (size_t i = b; i < e; ++i) {
    const unsigned char c = (unsigned char)buf[i];
    if (c < '0' || c > '9') return -1;
    const int digit = c - '0';
    if (value > (INT_MAX - digit) / 10) return -1;
    value = value * 10 + digit;
  }
  if (value <= 0) return -1;
  *out = (pid_t)value;
  return 0;
}

#ifndef KILL_PAYLOADS_HOST_TEST
/* The one file access: a single open/read of the launcher pidfile. */
static int read_launcher_pid(pid_t* out) {
  const int fd = open(LAUNCHER_PIDFILE, O_RDONLY);
  if (fd < 0) return -1;
  char buf[64];
  const ssize_t r = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (r <= 0) return -1;
  return parse_launcher_pid_text(buf, (size_t)r, out);
}

int main(int argc, char** argv) {
  int force = 0;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--force")) force = 1;
  }
  pid_t launcher = 0;
  if (read_launcher_pid(&launcher) != 0) {
    if (!force) {
      printf("kill-payloads: launcher pidfile missing/invalid at %s: refusing to kill (fail-closed)\n",
             LAUNCHER_PIDFILE);
      return 2;
    }
    launcher = 0; /* forced: no launcher pid known, protect nobody but ourselves */
  }
  int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
  size_t len = 0;
  if (sysctl(mib, 3, NULL, &len, NULL, 0) || !len) return 1;
  len += len / 4;
  char* buf = malloc(len);
  if (!buf || sysctl(mib, 3, buf, &len, NULL, 0)) return 1;
  /* step by the kernel's record size: the PS5's kinfo_proc is larger than the SDK header's */
  const struct kinfo_proc* first = (const struct kinfo_proc*)buf;
  const size_t stride = first->ki_structsize > 0 ? (size_t)first->ki_structsize : sizeof *first;
  const size_t n = stride ? len / stride : 0;
  /* Validate launcher identity: ki_comm must be "payload.elf" (every elfldr'd payload has that comm).
   * If the launcher pidfile is stale (PID reused by something else), fail closed. */
  if (launcher > 0 && !force) {
    const struct kinfo_proc* found = NULL;
    for (size_t i = 0; i < n; ++i) {
      const struct kinfo_proc* e = kp_at(first, i, stride);
      if (e->ki_pid == launcher) { found = e; break; }
    }
    if (!found || strcmp(found->ki_comm, "payload.elf") != 0) {
      printf("kill-payloads: launcher pid %d %s: refusing to kill (fail-closed; use -f to override)\n",
             (int)launcher, found ? "has unexpected comm" : "not found");
      free(buf);
      return 2;
    }
  }
  pid_t skip[SKIP_MAX];
  int skip_n = 0;
  if (launcher > 0) {
    // NOTE: PID reuse risk — a process whose PID equals an old launcher PID would be spared, but
    // we require ki_comm=="payload.elf" above, so a reused PID attached to another binary is caught.
    skip_n = build_skip_set(first, n, stride, launcher, skip, SKIP_MAX);
    printf("kill-payloads: protecting launcher pid %d (ancestors:", (int)launcher);
    if (skip_n > 1) {
      for (int i = 1; i < skip_n; ++i) printf(" %d", (int)skip[i]);
    } else {
      printf(" none");
    }
    printf(")\n");
  }
  const pid_t me = getpid();
  int killed = 0;
  for (size_t o = 0; o + sizeof(struct kinfo_proc) <= len;) {
    const struct kinfo_proc* kp = (const struct kinfo_proc*)(buf + o);
    if (kp->ki_structsize <= 0) break;
    if (kp->ki_pid != me && !pid_in_set(skip, skip_n, kp->ki_pid) && !strcmp(kp->ki_comm, KILL_NAME) &&
        kill(kp->ki_pid, SIGKILL) == 0) {
      printf("kill-payloads: killed pid %d\n", (int)kp->ki_pid);
      ++killed;
    }
    o += (size_t)kp->ki_structsize;
  }
  printf("kill-payloads: %d killed\n", killed);
  free(buf);
  return 0;
}
#endif
