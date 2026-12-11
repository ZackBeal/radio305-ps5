// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// ps5probe target: makes the same raw Linux system call Soloist makes at startup
// (mmap = Linux syscall 9) every 200 ms and logs what comes back. Without a
// supervisor, FreeBSD reads 9 as link(NULL, ...) and fails harmlessly with EFAULT.
// With the probe attached, it should see the supervisor's answer 0x7e57.
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

static uint64_t raw_linux_mmap(int* carry) {
  uint64_t rax = 9;  // Linux __NR_mmap
  uint8_t cf;
  register uint64_t r10 __asm__("r10") = 0x22;  // MAP_PRIVATE|MAP_ANONYMOUS (Linux)
  register uint64_t r8 __asm__("r8") = (uint64_t)-1;
  register uint64_t r9 __asm__("r9") = 0;
  __asm__ volatile("syscall; setc %1"
                   : "+a"(rax), "=r"(cf)
                   : "D"(0), "S"(24576), "d"(0), "r"(r10), "r"(r8), "r"(r9)
                   : "rcx", "r11", "memory");
  *carry = cf;
  return rax;
}

static FILE* g_tlog;
static void on_sys(int sig, siginfo_t* si, void* uc) {
  (void)uc;
  if (g_tlog) {
    fprintf(g_tlog, "SIGNAL %d code %d (caught, continuing)\n", sig, si ? si->si_code : -1);
    fflush(g_tlog);
  }
}

int main(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = on_sys;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSYS, &sa, 0);
  FILE* f = fopen("/data/ps5probe/target.pid", "w");
  if (f) {
    fprintf(f, "%d\n", getpid());
    fclose(f);
  }
  FILE* log = fopen("/data/ps5probe/target.log", "w");
  g_tlog = log;
  for (int i = 0; i < 150; ++i) {  // ~30 s
    int cf = 0;
    uint64_t r = raw_linux_mmap(&cf);
    if (log) {
      fprintf(log, "%d rax=0x%llx carry=%d%s\n", i, (unsigned long long)r, cf,
              r == 0x7e57 && !cf ? "  <- emulated by supervisor" : "");
      fflush(log);
    }
    usleep(200000);
  }
  if (log) fclose(log);
  return 0;
}
