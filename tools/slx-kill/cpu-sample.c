// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// cpu-sample.elf: read-only CPU/memory sampler. Every 30 s for 20 minutes it logs
// each busy process's CPU use over the interval (percent of one hardware thread; 8 cores x 2 = 1600%)
// and resident memory, to /data/radio305/launcher/cpu.log. Our processes are labelled from their
// PID files. Touch /data/radio305/launcher/cpu-quit to stop early.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <time.h>
#include <unistd.h>

#define INTERVAL 30
#define ROUNDS 40
#define MAXP 512

typedef struct {
  pid_t pid;
  uint64_t rt; /* ki_runtime, microseconds */
  uint64_t rss_mb;
  int threads;
  char comm[24];
} snap;

static int take(snap* out) {
  int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
  size_t len = 0;
  if (sysctl(mib, 3, 0, &len, 0, 0)) return 0;
  len += len / 4;
  char* buf = malloc(len);
  if (!buf || sysctl(mib, 3, buf, &len, 0, 0)) { free(buf); return 0; }
  const struct kinfo_proc* first = (const struct kinfo_proc*)buf;
  /* step by the kernel's record size: the PS5's kinfo_proc is larger than the SDK's */
  const size_t stride = first->ki_structsize > 0 ? (size_t)first->ki_structsize : sizeof *first;
  int n = 0;
  for (size_t o = 0; o + stride <= len && n < MAXP; o += stride) {
    const struct kinfo_proc* k = (const struct kinfo_proc*)(buf + o);
    out[n].pid = k->ki_pid;
    out[n].rt = (uint64_t)k->ki_runtime;
    out[n].rss_mb = ((uint64_t)k->ki_rssize * (uint64_t)getpagesize()) >> 20;
    out[n].threads = k->ki_numthreads;
    snprintf(out[n].comm, sizeof out[n].comm, "%s", k->ki_comm);
    ++n;
  }
  free(buf);
  return n;
}

static pid_t read_pid(const char* path) {
  FILE* f = fopen(path, "r");
  if (!f) return -1;
  int p = -1;
  if (fscanf(f, "%d", &p) != 1) p = -1;
  fclose(f);
  return p;
}

typedef struct {
  int idx;
  double pct;
} row;
static int by_pct(const void* a, const void* b) {
  const double d = ((const row*)b)->pct - ((const row*)a)->pct;
  return d > 0 ? 1 : d < 0 ? -1 : 0;
}

static snap A[MAXP], B[MAXP];
int main(void) {
  mkdir("/data/radio305/launcher", 0777);
  unlink("/data/radio305/launcher/cpu-quit");
  FILE* log = fopen("/data/radio305/launcher/cpu.log", "w");
  if (!log) return 1;
  fprintf(log, "cpu-sample pid %d: %d s intervals, %% of one hardware thread (16 threads = 1600%%)\n", getpid(), INTERVAL);
  fflush(log);
  int na = take(A);
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  for (int round = 0; round < ROUNDS; ++round) {
    int quit = 0;
    for (int s = 0; s < INTERVAL && !quit; ++s) {
      sleep(1);
      quit = access("/data/radio305/launcher/cpu-quit", F_OK) == 0;
    }
    const int nb = take(B);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double us = (t1.tv_sec - t0.tv_sec) * 1e6 + (t1.tv_nsec - t0.tv_nsec) / 1e3;
    const pid_t soloist = read_pid("/data/soloist/slx.pid"), radio = read_pid("/data/radio305/pid");
    row rows[MAXP];
    int nr = 0;
    double total = 0;
    for (int i = 0; i < nb; ++i) {
      uint64_t prev = B[i].rt; /* new process: count from zero would overstate; skip it */
      for (int j = 0; j < na; ++j)
        if (A[j].pid == B[i].pid) prev = A[j].rt;
      const double pct = (double)(B[i].rt - prev) / us * 100.0;
      total += pct;
      rows[nr].idx = i;
      rows[nr].pct = pct;
      ++nr;
    }
    qsort(rows, (size_t)nr, sizeof rows[0], by_pct);
    const time_t now = time(0);
    char ts[16];
    strftime(ts, sizeof ts, "%H:%M:%S", localtime(&now));
    fprintf(log, "\n%s  interval %.1f s  all processes %.1f%%\n", ts, us / 1e6, total);
    for (int r = 0; r < nr; ++r) {
      const snap* p = &B[rows[r].idx];
      const char* tag = p->pid == soloist ? "  <- Soloist (slx)" : p->pid == radio ? "  <- radio305" : !strcmp(p->comm, "eboot.bin") ? "  <- game" : !strcmp(p->comm, "vi-patch.elf") ? "  <- VI-Patch" : "";
      /* top 10, plus ours and the game wherever they rank */
      if (r < 10 || *tag)
        fprintf(log, "  %6.2f%%  pid %5d %-20s thr %3d rss %5llu MB%s\n", rows[r].pct, p->pid, p->comm, p->threads,
                (unsigned long long)p->rss_mb, tag);
    }
    fflush(log);
    memcpy(A, B, sizeof(snap) * (size_t)nb);
    na = nb;
    t0 = t1;
    if (quit) {
      unlink("/data/radio305/launcher/cpu-quit");
      fprintf(log, "\nstopped by cpu-quit\n");
      break;
    }
  }
  fclose(log);
  return 0;
}
