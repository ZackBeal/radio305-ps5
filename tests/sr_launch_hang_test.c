// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
/* Host tests for sr-launch's pure slx hang-report parser (tools/sr-launch/hang_file.h),
 * the identity equality it feeds (proc_supervise.h) and the real adopt/hang path of
 * launch.c (compiled here under SR_LAUNCH_TEST with the PS5 sysctl shimmed out, as
 * tests/kill_payloads_test.c does for kill-payloads.c). */
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "hang_file.h"

/* The host has no BSD kinfo_proc (or sysctl): define the slice launch.c's
 * proc_query uses, and redirect sysctl to a fake before including it. */
struct kinfo_proc {
  int ki_pid;
  char ki_comm[16];
  struct timeval ki_start;
};
#define CTL_KERN 1
#define KERN_PROC 2
#define KERN_PROC_PID 3
int sr_test_sysctl(int* name, unsigned namelen, void* oldp, size_t* oldlenp, const void* newp,
                   size_t newlen);
#define sysctl sr_test_sysctl
/* Fake SIGKILL so the hang path's explicit kill can be exercised end to end. */
int sr_test_kill(pid_t pid, int sig);
#define kill sr_test_kill
/* Temp stand-ins for the console's /data/soloist paths (launch.c guards these). */
#define HANG_PATH "sr_launch_hang_test.hang"
#define HANG_LAST "sr_launch_hang_test.hang.last"
#define HANG_CLAIM_PATH "sr_launch_hang_test.hang.claiming"
#define SHADOW_FULL_PATH "sr_launch_hang_test.shadow-full"
/* Controllable monotonic clock for launch.c's mono_now(). */
static int64_t g_mono_secs;
#define SR_MONO_NOW 1
static int64_t mono_now(void) { return g_mono_secs; }
#define SR_LAUNCH_TEST 1
#include "../tools/sr-launch/launch.c"
#undef sysctl
#undef kill
#undef DIR

/* Fake process table for sr_test_sysctl: one entry per pid, present or gone. */
struct fake_proc {
  int pid;
  const char* comm;
  long long sec, usec;
  int present;
};
static struct fake_proc g_procs[8];
static int g_nprocs;
static int g_kill_calls;
static int g_kill_fail;
static int g_unknown_pid;               /* query fails non-ESRCH: identity unknown */
static void (*g_query_hook)(int pid);   /* optional observer run on every probe */

static void fake_clear(void) {
  g_nprocs = 0;
  g_kill_calls = 0;
  g_kill_fail = 0;
  g_unknown_pid = 0;
  g_query_hook = NULL;
}

static void reset_policy_state(void) {
  memset(&g_hang_bo, 0, sizeof g_hang_bo);
  memset(&g_recycle_bo, 0, sizeof g_recycle_bo);
  g_hang_stale_slot = 0;
  g_resume_grace_until = 0;
  g_notify_count = 0;
  g_notify_last[0] = '\0';
}

static void fake_proc(int pid, const char* comm, long long sec, long long usec, int present) {
  for (int i = 0; i < g_nprocs; ++i) {
    if (g_procs[i].pid != pid) continue;
    g_procs[i] = (struct fake_proc){pid, comm, sec, usec, present};
    return;
  }
  if (g_nprocs < (int)(sizeof g_procs / sizeof g_procs[0]))
    g_procs[g_nprocs++] = (struct fake_proc){pid, comm, sec, usec, present};
}

int sr_test_sysctl(int* name, unsigned namelen, void* oldp, size_t* oldlenp, const void* newp,
                   size_t newlen) {
  (void)namelen;
  (void)newp;
  (void)newlen;
  struct kinfo_proc* kp = (struct kinfo_proc*)oldp;
  if (!oldlenp) return -1;
  *oldlenp = 0; /* no record: positively gone */
  if (!kp || namelen < 4) return 0;
  const int pid = name[3];
  if (g_query_hook) g_query_hook(pid);
  if (pid == g_unknown_pid) {
    errno = EIO;
    return -1;
  }
  for (int i = 0; i < g_nprocs; ++i) {
    if (g_procs[i].pid != pid || !g_procs[i].present) continue;
    kp[0].ki_pid = pid;
    snprintf(kp[0].ki_comm, sizeof kp[0].ki_comm, "%s", g_procs[i].comm);
    kp[0].ki_start.tv_sec = g_procs[i].sec;
    kp[0].ki_start.tv_usec = g_procs[i].usec;
    *oldlenp = sizeof kp[0];
    return 0;
  }
  return 0;
}

/* Fake SIGKILL: a liveness probe (sig 0) answers from the fake table; SIGKILL marks the
 * fake process gone so the launcher's exit wait succeeds on its first query. With
 * g_kill_fail set, SIGKILL fails (EPERM) while the process dies on its own just then, so
 * the hang path sees a failed kill followed by a confirmed exit. */
int sr_test_kill(pid_t pid, int sig) {
  if (sig == 0 && (int)pid == g_unknown_pid) {
    errno = EIO;
    return -1;
  }
  ++g_kill_calls;
  if (sig == 0) {
    for (int i = 0; i < g_nprocs; ++i)
      if (g_procs[i].pid == (int)pid && g_procs[i].present) return 0;
    errno = ESRCH;
    return -1;
  }
  if (g_kill_fail) {
    for (int i = 0; i < g_nprocs; ++i)
      if (g_procs[i].pid == (int)pid) g_procs[i].present = 0;
    errno = EPERM;
    return -1;
  }
  for (int i = 0; i < g_nprocs; ++i) {
    if (g_procs[i].pid == (int)pid) {
      g_procs[i].present = 0;
      return 0;
    }
  }
  errno = ESRCH;
  return -1;
}

/* publish_identity's target: never reached in these tests (idfile is NULL), but
 * launch.c references the symbol. */
int sr_launch_atomic_write(const char* path, const void* data, size_t len) {
  (void)path;
  (void)data;
  (void)len;
  return -1;
}

static int failures;

#define CHECK(cond)                                                                 \
  do {                                                                              \
    if (!(cond)) {                                                                  \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
      ++failures;                                                                   \
    }                                                                               \
  } while (0)

static const char kValid[] =
    "writer=radio305-core pid=4321\n"
    "slx_pid=4242 slx_comm=payload.elf\n"
    "slx_start_sec=1765000000 slx_start_usec=123456\n"
    "reason=ws-stall\n";

static void test_valid(void) {
  struct hang_fields f;
  CHECK(parse_hang_fields(kValid, &f) == 1);
  CHECK(f.writer_pid == 4321);
  CHECK(f.slx_pid == 4242);
  CHECK(strcmp(f.slx_comm, "payload.elf") == 0);
  CHECK(f.slx_start_sec == 1765000000LL);
  CHECK(f.slx_start_usec == 123456LL);
  CHECK(strcmp(f.reason, "ws-stall") == 0);
  CHECK(f.hang_id[0] == '\0'); /* backward compatible: optional keys absent */
}

static void test_hang_optional_fields(void) {
  static const char kWithId[] =
      "writer=radio305-core pid=4321 slx_pid=4242 slx_comm=payload.elf "
      "slx_start_sec=1765000000 slx_start_usec=123456 "
      "hang_id=hang-42 reason=ws-stall\n";
  struct hang_fields f;
  CHECK(parse_hang_fields(kWithId, &f) == 1);
  CHECK(strcmp(f.hang_id, "hang-42") == 0);
  CHECK(strcmp(f.reason, "ws-stall") == 0);

  /* Duplicate optional keys are rejected. */
  static const char kDupId[] =
      "writer=radio305-core pid=4321 slx_pid=4242 slx_comm=payload.elf "
      "slx_start_sec=1765000000 slx_start_usec=123456 hang_id=a hang_id=b\n";
  CHECK(parse_hang_fields(kDupId, &f) == 0);
  static const char kDupReason[] =
      "writer=radio305-core pid=4321 slx_pid=4242 slx_comm=payload.elf "
      "slx_start_sec=1765000000 slx_start_usec=123456 reason=a reason=b\n";
  CHECK(parse_hang_fields(kDupReason, &f) == 0);

  /* Overlong or empty optional values are rejected. */
  char id[80];
  char text[512];
  memset(id, 'x', 63);
  id[63] = '\0';
  snprintf(text, sizeof text,
           "writer=radio305-core pid=4321 slx_pid=4242 slx_comm=payload.elf "
           "slx_start_sec=1765000000 slx_start_usec=123456 hang_id=%s\n",
           id);
  CHECK(parse_hang_fields(text, &f) == 1);
  memset(id, 'x', 64);
  id[64] = '\0';
  snprintf(text, sizeof text,
           "writer=radio305-core pid=4321 slx_pid=4242 slx_comm=payload.elf "
           "slx_start_sec=1765000000 slx_start_usec=123456 hang_id=%s\n",
           id);
  CHECK(parse_hang_fields(text, &f) == 0);
  static const char kEmptyId[] =
      "writer=radio305-core pid=4321 slx_pid=4242 slx_comm=payload.elf "
      "slx_start_sec=1765000000 slx_start_usec=123456 hang_id= reason=r\n";
  CHECK(parse_hang_fields(kEmptyId, &f) == 0);
  static const char kEmptyReason[] =
      "writer=radio305-core pid=4321 slx_pid=4242 slx_comm=payload.elf "
      "slx_start_sec=1765000000 slx_start_usec=123456 reason=\n";
  CHECK(parse_hang_fields(kEmptyReason, &f) == 0);
}

static void test_recycle_parser(void) {
  struct recycle_fields r;
  /* Current slx marker format without the optional start keys. */
  static const char kNoStart[] =
      "reason=shadow-near-full table=mutex fill=7500/8192 pid=4242\n";
  CHECK(parse_recycle_fields(kNoStart, &r) == 1);
  CHECK(r.slx_pid == 4242);
  CHECK(strcmp(r.table, "mutex") == 0);
  CHECK(r.live == 7500u && r.slots == 8192u);
  CHECK(r.has_start == 0);
  CHECK(r.slx_start_sec == 0 && r.slx_start_usec == 0);

  /* With bound start identity, in any order. */
  static const char kWithStart[] =
      "slx_start_usec=123456 pid=4242 fill=10/100 table=rwlock "
      "slx_start_sec=1765000000 reason=shadow-near-full\n";
  CHECK(parse_recycle_fields(kWithStart, &r) == 1);
  CHECK(r.slx_pid == 4242);
  CHECK(strcmp(r.table, "rwlock") == 0);
  CHECK(r.live == 10u && r.slots == 100u);
  CHECK(r.has_start == 1);
  CHECK(r.slx_start_sec == 1765000000LL);
  CHECK(r.slx_start_usec == 123456LL);

  /* Reason is optional but when present must be shadow-near-full. */
  static const char kNoReason[] = "pid=1 table=cond fill=1/2\n";
  CHECK(parse_recycle_fields(kNoReason, &r) == 1);

  /* Only pid is required; table/live/slots are optional and may also be
   * given as separate live=<n> slots=<n> keys instead of fill=<n>/<n>. */
  static const char kMinimal[] = "pid=7\n";
  CHECK(parse_recycle_fields(kMinimal, &r) == 1);
  CHECK(r.slx_pid == 7 && r.table[0] == '\0' && r.live == 0u && r.slots == 0u && r.has_start == 0);
  static const char kSeparate[] =
      "pid=9 table=cond live=7500 slots=8192 slx_start_sec=10 slx_start_usec=20\n";
  CHECK(parse_recycle_fields(kSeparate, &r) == 1);
  CHECK(r.slx_pid == 9 && strcmp(r.table, "cond") == 0);
  CHECK(r.live == 7500u && r.slots == 8192u && r.has_start == 1);
  CHECK(r.slx_start_sec == 10LL && r.slx_start_usec == 20LL);

  static const char* const kBad[] = {
      "table=mutex fill=1/2\n",                         /* missing pid */
      "pid=0 table=mutex fill=1/2\n",                   /* pid must be positive */
      "pid=-1 table=mutex fill=1/2\n",                  /* negative pid */
      "pid=abc table=mutex fill=1/2\n",                 /* non-numeric pid */
      "pid=1 pid=2 table=mutex fill=1/2\n",             /* duplicate pid */
      "pid=1 table=mutex table=cond fill=1/2\n",        /* duplicate table */
      "pid=1 table=mutex fill=1/2 fill=1/2\n",          /* duplicate fill */
      "pid=1 fill=1/2 live=1\n",                        /* fill plus live */
      "pid=1 fill=1/2 slots=2\n",                       /* fill plus slots */
      "pid=1 live=1 live=2\n",                          /* duplicate live */
      "pid=1 slots=2 slots=3\n",                        /* duplicate slots */
      "pid=1 live=x\n",                                 /* non-numeric live */
      "pid=1 slots=-1\n",                               /* negative slots */
      "pid=1 slots=0\n",                                /* zero slots */
      "pid=1 live=3 slots=2\n",                         /* live > slots */
      "pid=1 table= fill=1/2\n",                        /* empty table */
      "pid=1 table=01234567890123456789012345678901 fill=1/2\n", /* table too long */
      "pid=1 table=mutex fill=1\n",                     /* fill without slash */
      "pid=1 table=mutex fill=1/2/3\n",                 /* extra slash */
      "pid=1 table=mutex fill=x/2\n",                   /* non-numeric live */
      "pid=1 table=mutex fill=1/x\n",                   /* non-numeric slots */
      "pid=1 table=mutex fill=1/0\n",                   /* slots zero */
      "pid=1 table=mutex fill=3/2\n",                   /* live > slots */
      "pid=1 table=mutex fill=1/2 reason=other\n",      /* wrong reason */
      "pid=1 table=mutex fill=1/2 reason=a reason=b\n", /* duplicate reason */
      "pid=1 table=mutex fill=1/2 slx_start_sec=5\n",   /* start pair incomplete */
      "pid=1 table=mutex fill=1/2 slx_start_usec=5\n",  /* start pair incomplete */
      "pid=1 table=mutex fill=1/2 slx_start_sec=5 slx_start_usec=1000000\n",
      "pid=1 table=mutex fill=1/2 slx_start_sec=5 slx_start_sec=6 slx_start_usec=7\n",
      "pid=1 table=mutex fill=1/2 junk\n",              /* bare word */
      "",
  };
  for (size_t i = 0; i < sizeof kBad / sizeof kBad[0]; ++i) {
    CHECK(parse_recycle_fields(kBad[i], &r) == 0);
  }
}

static void test_any_order(void) {
  static const char kShuffled[] =
      "reason=ws-stall slx_start_usec=5 slx_comm=payload.elf\n"
      "slx_pid=7 slx_start_sec=6 pid=8 writer=radio305-core\n";
  struct hang_fields f;
  CHECK(parse_hang_fields(kShuffled, &f) == 1);
  CHECK(f.writer_pid == 8);
  CHECK(f.slx_pid == 7);
  CHECK(f.slx_start_sec == 6LL);
  CHECK(f.slx_start_usec == 5LL);
}

static void test_missing_each_required(void) {
  static const char* const kMissing[] = {
      "pid=1 slx_pid=2 slx_comm=payload.elf slx_start_sec=3 slx_start_usec=4\n",   /* no writer */
      "writer=radio305-core slx_pid=2 slx_comm=payload.elf slx_start_sec=3 slx_start_usec=4\n", /* no pid */
      "writer=radio305-core pid=1 slx_comm=payload.elf slx_start_sec=3 slx_start_usec=4\n",      /* no slx_pid */
      "writer=radio305-core pid=1 slx_pid=2 slx_start_sec=3 slx_start_usec=4\n",                 /* no comm */
      "writer=radio305-core pid=1 slx_pid=2 slx_comm=payload.elf slx_start_usec=4\n",            /* no sec */
      "writer=radio305-core pid=1 slx_pid=2 slx_comm=payload.elf slx_start_sec=3\n",             /* no usec */
      "",                                                                                        /* empty */
  };
  struct hang_fields f;
  for (size_t i = 0; i < sizeof kMissing / sizeof kMissing[0]; ++i)
    CHECK(parse_hang_fields(kMissing[i], &f) == 0);
}

static void test_malformed_values(void) {
  static const char* const kBad[] = {
      "writer=other-core pid=1 slx_pid=2 slx_comm=payload.elf slx_start_sec=3 slx_start_usec=4\n",
      "writer=radio305-core pid=1 pid=9 slx_pid=2 slx_comm=payload.elf slx_start_sec=3 slx_start_usec=4\n",
      "writer=radio305-core pid=abc slx_pid=2 slx_comm=payload.elf slx_start_sec=3 slx_start_usec=4\n",
      "writer=radio305-core pid=0 slx_pid=2 slx_comm=payload.elf slx_start_sec=3 slx_start_usec=4\n",
      "writer=radio305-core pid=1 slx_pid=-2 slx_comm=payload.elf slx_start_sec=3 slx_start_usec=4\n",
      "writer=radio305-core pid=1 slx_pid=99999999999 slx_comm=payload.elf slx_start_sec=3 slx_start_usec=4\n",
      "writer=radio305-core pid=1 slx_pid=2 slx_comm= slx_start_sec=3 slx_start_usec=4\n",
      "writer=radio305-core pid=1 slx_pid=2 slx_comm=payload.elf slx_start_sec=3x slx_start_usec=4\n",
      "writer=radio305-core pid=1 slx_pid=2 slx_comm=payload.elf slx_start_sec=3 slx_start_usec=1000000\n",
      "writer=radio305-core pid=1 slx_pid=2 slx_comm=payload.elf slx_start_sec=3 slx_start_usec=4 junk\n",
  };
  struct hang_fields f;
  for (size_t i = 0; i < sizeof kBad / sizeof kBad[0]; ++i)
    CHECK(parse_hang_fields(kBad[i], &f) == 0);
}

static void test_comm_length(void) {
  char comm[80];
  char text[256];
  struct hang_fields f;
  /* 63 characters fit SR_PROC_COMM_MAX (64 with NUL): accepted. */
  memset(comm, 'c', 63);
  comm[63] = '\0';
  snprintf(text, sizeof text,
           "writer=radio305-core pid=1 slx_pid=2 slx_comm=%s slx_start_sec=3 slx_start_usec=4\n", comm);
  CHECK(parse_hang_fields(text, &f) == 1);
  /* 64 characters do not: refused. */
  memset(comm, 'c', 64);
  comm[64] = '\0';
  snprintf(text, sizeof text,
           "writer=radio305-core pid=1 slx_pid=2 slx_comm=%s slx_start_sec=3 slx_start_usec=4\n", comm);
  CHECK(parse_hang_fields(text, &f) == 0);
}

static void set_id(sr_proc_identity_t* id, int pid, const char* comm, long long sec, long long usec,
                   int valid) {
  sr_proc_identity_clear(id);
  id->pid = pid;
  snprintf(id->comm, sizeof id->comm, "%s", comm);
  id->start_sec = sec;
  id->start_usec = usec;
  id->valid = valid;
}

/* Truth table for the exact-identity match the hang check requires. */
static void test_identity_truth_table(void) {
  sr_proc_identity_t a, b;
  set_id(&a, 42, "payload.elf", 100, 200, 1);
  set_id(&b, 42, "payload.elf", 100, 200, 1);
  CHECK(sr_proc_identity_equal(&a, &b) == 1);

  set_id(&b, 43, "payload.elf", 100, 200, 1);
  CHECK(sr_proc_identity_equal(&a, &b) == 0); /* pid differs */

  set_id(&b, 42, "eboot.bin", 100, 200, 1);
  CHECK(sr_proc_identity_equal(&a, &b) == 0); /* comm differs */

  set_id(&b, 42, "payload.elf", 101, 200, 1);
  CHECK(sr_proc_identity_equal(&a, &b) == 0); /* start_sec differs (pid reuse) */

  set_id(&b, 42, "payload.elf", 100, 201, 1);
  CHECK(sr_proc_identity_equal(&a, &b) == 0); /* start_usec differs */

  set_id(&b, 42, "payload.elf", 100, 200, 0);
  CHECK(sr_proc_identity_equal(&a, &b) == 0); /* b not valid */

  set_id(&a, 42, "payload.elf", 100, 200, 0);
  set_id(&b, 42, "payload.elf", 100, 200, 1);
  CHECK(sr_proc_identity_equal(&a, &b) == 0); /* a not valid */

  set_id(&a, 42, "payload.elf", 100, 200, 1);
  CHECK(sr_proc_identity_equal(&a, NULL) == 0);

  set_id(&a, 0, "payload.elf", 100, 200, 1);
  set_id(&b, 0, "payload.elf", 100, 200, 1);
  CHECK(sr_proc_identity_equal(&a, &b) == 0); /* pid must be positive */

  set_id(&a, 42, "", 100, 200, 1);
  set_id(&b, 42, "", 100, 200, 1);
  CHECK(sr_proc_identity_equal(&a, &b) == 0); /* empty comm never matches */
}

/* The tuple a report names, built by hang_slx_identity, equals the bound identity. */
static void test_report_matches_bound(void) {
  struct hang_fields f;
  sr_proc_identity_t named, bound;
  CHECK(parse_hang_fields(kValid, &f) == 1);
  hang_slx_identity(&f, &named);
  set_id(&bound, 4242, "payload.elf", 1765000000LL, 123456LL, 1);
  CHECK(sr_proc_identity_equal(&bound, &named) == 1);
  set_id(&bound, 4242, "payload.elf", 1765000000LL, 123457LL, 1);
  CHECK(sr_proc_identity_equal(&bound, &named) == 0);
}

/* A component with only what the adopt/hang path reads set. */
static void make_comp(comp* c, const char* name) {
  memset(c, 0, sizeof *c);
  c->name = name;
  c->idfile = NULL;
}

static void write_hang(const char* text) {
  FILE* f = fopen(HANG_PATH, "wb");
  CHECK(f != NULL);
  if (!f) return;
  CHECK(fputs(text, f) >= 0);
  fclose(f);
}

/* Remove the two rotating hang set-aside slots. */
static void unlink_aside(void) {
  for (int i = 0; i < 2; ++i) {
    char aside[160];
    snprintf(aside, sizeof aside, "%s.stale.%d", HANG_PATH, i);
    unlink(aside);
  }
}

/* Adopting a pre-existing core binds its identity from a fresh payload.elf
 * query that still matches the identity seen when its PID file was read; a
 * report it wrote is then acted on (here the named slx is already gone, so the
 * file is kept as evidence, never signalled). */
static void test_adopt_binds_core_for_hang(void) {
  fake_clear();
  fake_proc(4321, "payload.elf", 1765000000LL, 123456LL, 1); /* writer core */
  fake_proc(4242, "payload.elf", 1765000000LL, 123456LL, 1); /* slx */
  comp core;
  make_comp(&core, "radio305-core");
  sr_proc_identity_t base;
  set_id(&base, 4321, "payload.elf", 1765000000LL, 123456LL, 1);
  CHECK(bind_adopted(&core, 4321, &base) == 1);
  CHECK(core.ident_valid == 1);

  comp slx;
  make_comp(&slx, "slx (Soloist)");
  sr_proc_identity_t slx_base;
  set_id(&slx_base, 4242, "payload.elf", 1765000000LL, 123456LL, 1);
  CHECK(bind_adopted(&slx, 4242, &slx_base) == 1);
  CHECK(slx.ident_valid == 1);

  reset_policy_state();
  write_hang(kValid);
  fake_proc(4242, "payload.elf", 0, 0, 0); /* the named slx already exited */
  g_mono_secs = 1000000;
  check_slx_hang(&core, &slx, g_mono_secs);
  CHECK(access(HANG_PATH, F_OK) != 0);
  CHECK(access(HANG_LAST, F_OK) == 0);
  unlink(HANG_LAST);

  /* A non-payload comm cannot be bound (fail closed). */
  fake_proc(4322, "sh", 1765000000LL, 123456LL, 1);
  comp other;
  make_comp(&other, "other");
  set_id(&base, 4322, "sh", 1765000000LL, 123456LL, 1);
  CHECK(bind_adopted(&other, 4322, &base) == 0);
  CHECK(other.ident_valid == 0);
}

/* A same-PID replacement in the gap between the PID-file sighting and the bind
 * query: the fresh identity no longer matches the baseline, so nothing is
 * bound and a hang report is refused (fail closed). */
static void test_adopt_identity_mismatch_rejects(void) {
  fake_clear();
  fake_proc(5001, "payload.elf", 200, 300, 1); /* fresh query: a newer process */
  comp core;
  make_comp(&core, "radio305-core");
  sr_proc_identity_t baseline;
  set_id(&baseline, 5001, "payload.elf", 199, 300, 1); /* seen at the PID-file read */
  CHECK(bind_adopted(&core, 5001, &baseline) == 0);
  CHECK(core.ident_valid == 0);

  /* Same pid and comm, different start time (pid reuse): also refused. */
  set_id(&baseline, 5001, "payload.elf", 200, 301, 1);
  CHECK(bind_adopted(&core, 5001, &baseline) == 0);
  CHECK(core.ident_valid == 0);

  /* With the core unbound, check_slx_hang sets the report aside, never kills. */
  comp slx;
  make_comp(&slx, "slx (Soloist)");
  fake_proc(4242, "payload.elf", 1765000000LL, 123456LL, 1);
  sr_proc_identity_t sb;
  set_id(&sb, 4242, "payload.elf", 1765000000LL, 123456LL, 1);
  CHECK(bind_adopted(&slx, 4242, &sb) == 1);
  fake_proc(4321, "payload.elf", 1765000000LL, 123456LL, 1);
  reset_policy_state();
  write_hang(kValid);
  g_mono_secs = 1000000;
  check_slx_hang(&core, &slx, g_mono_secs);
  CHECK(access(HANG_PATH, F_OK) != 0); /* set aside */
  unlink_aside();
}

/* Fix C: a hang-path kill (explicit SIGKILL after a hang report) marks the restart that
 * follows as a hang restart, exempt from the crash budget; a separate crash still counts. */
static void test_hang_restart_not_counted(void) {
  fake_clear();
  reset_policy_state();
  g_mono_secs = 1000000;
  fake_proc(4321, "payload.elf", 1765000000LL, 123456LL, 1); /* writer core */
  fake_proc(4242, "payload.elf", 1765000000LL, 123456LL, 1); /* slx, wedged */
  comp core, slx;
  make_comp(&core, "radio305-core");
  make_comp(&slx, "slx (Soloist)");
  slx.pidfile = "sr_launch_hang_test.pid";
  sr_proc_identity_t base;
  set_id(&base, 4321, "payload.elf", 1765000000LL, 123456LL, 1);
  CHECK(bind_adopted(&core, 4321, &base) == 1);
  set_id(&base, 4242, "payload.elf", 1765000000LL, 123456LL, 1);
  CHECK(bind_adopted(&slx, 4242, &base) == 1);

  write_hang(kValid);
  slx.failures = 2;
  check_slx_hang(&core, &slx, g_mono_secs);
  CHECK(g_kill_calls == 1);
  CHECK(slx.next_restart_reason == RESTART_REASON_HANG);

  /* The restart site honours the flag without consuming crash budget. */
  int hang = 0;
  CHECK(restart_account(&slx, &hang) == 0);
  CHECK(hang == 1);
  CHECK(slx.failures == 2);
  CHECK(slx.next_restart_reason == RESTART_REASON_NONE); /* one-shot */

  /* A separate crash (no hang flag: process gone without a hang trigger) still counts. */
  CHECK(restart_account(&slx, &hang) == 0);
  CHECK(hang == 0);
  CHECK(slx.failures == 3);

  /* The crash budget still caps genuine crashes... */
  slx.failures = MAX_RESTARTS;
  CHECK(restart_account(&slx, &hang) == 1);
  CHECK(hang == 0);
  CHECK(slx.failures == MAX_RESTARTS);

  /* ...but never a hang restart. */
  slx.next_restart_reason = RESTART_REASON_HANG;
  CHECK(restart_account(&slx, &hang) == 0);
  CHECK(hang == 1 && slx.failures == MAX_RESTARTS);
  CHECK(slx.next_restart_reason == RESTART_REASON_NONE);
  unlink(HANG_LAST);
  unlink(slx.pidfile);
}

/* Fix C: a failed SIGKILL (kill returns -1) is not a hang restart: the one-shot reason stays
 * clear and the following crash still counts against the crash budget. */
static void test_failed_kill_not_exempt(void) {
  fake_clear();
  reset_policy_state();
  g_mono_secs = 1000000;
  fake_proc(4321, "payload.elf", 1765000000LL, 123456LL, 1); /* writer core */
  fake_proc(4242, "payload.elf", 1765000000LL, 123456LL, 1); /* slx, wedged */
  comp core, slx;
  make_comp(&core, "radio305-core");
  make_comp(&slx, "slx (Soloist)");
  slx.pidfile = "sr_launch_hang_test.pid";
  sr_proc_identity_t base;
  set_id(&base, 4321, "payload.elf", 1765000000LL, 123456LL, 1);
  CHECK(bind_adopted(&core, 4321, &base) == 1);
  set_id(&base, 4242, "payload.elf", 1765000000LL, 123456LL, 1);
  CHECK(bind_adopted(&slx, 4242, &base) == 1);

  write_hang(kValid);
  slx.failures = 2;
  g_kill_fail = 1;
  check_slx_hang(&core, &slx, g_mono_secs);
  CHECK(g_kill_calls == 1);
  CHECK(slx.next_restart_reason == RESTART_REASON_NONE); /* failed kill: not exempt */
  /* EPERM is not ESRCH: the hang budget/streak is not charged. */
  CHECK(g_hang_bo.streak == 0);
  CHECK(g_hang_bo.kill_count == 0);
  CHECK(g_hang_bo.next_allowed == 0);
  CHECK(g_hang_bo.degraded == 0);

  int hang = 0;
  CHECK(restart_account(&slx, &hang) == 0);
  CHECK(hang == 0);
  CHECK(slx.failures == 3); /* the subsequent crash IS counted */
  unlink(HANG_LAST);
  unlink(slx.pidfile);
}

static const char kValidWithId[] =
    "writer=radio305-core pid=4321\n"
    "slx_pid=4242 slx_comm=payload.elf\n"
    "slx_start_sec=1765000000 slx_start_usec=123456\n"
    "hang_id=hid-1 reason=ws-stall\n";

/* Escalating cooldowns (15, 30, 60, 120, 300 indexed by streak) and the
 * true rolling HANG_WINDOW_S budget (kills at 1000..1225 saturate the 5-slot
 * window: a 6th is refused at 1525 when the cooldown has already expired). */
static void test_hang_cooldown_escalation_and_rolling_window(void) {
  reset_policy_state();
  const int64_t t = 1000;
  CHECK(hang_allowed(t) == 1);
  hang_record(t, "h1");
  CHECK(g_hang_bo.streak == 1);
  CHECK(g_hang_bo.next_allowed == t + 15);
  CHECK(hang_allowed(t + 14) == 0);

  CHECK(hang_allowed(t + 15) == 1);
  hang_record(t + 15, "h2");
  CHECK(g_hang_bo.streak == 2);
  CHECK(g_hang_bo.next_allowed == t + 45);
  CHECK(hang_allowed(t + 44) == 0);

  CHECK(hang_allowed(t + 45) == 1);
  hang_record(t + 45, "h3");
  CHECK(g_hang_bo.streak == 3);
  CHECK(g_hang_bo.next_allowed == t + 105);
  CHECK(hang_allowed(t + 104) == 0);

  CHECK(hang_allowed(t + 105) == 1);
  hang_record(t + 105, "h4");
  CHECK(g_hang_bo.streak == 4);
  CHECK(g_hang_bo.next_allowed == t + 225);
  CHECK(hang_allowed(t + 224) == 0);

  CHECK(hang_allowed(t + 225) == 1);
  hang_record(t + 225, "h5");
  CHECK(g_hang_bo.streak == 5);
  CHECK(g_hang_bo.next_allowed == t + 525); /* 300 s cap */
  CHECK(g_hang_bo.kill_count == 5);
  CHECK(hang_allowed(t + 524) == 0);
  CHECK(hang_allowed(t + 525) == 0); /* cooldown over, rolling window still full */
  CHECK(hang_allowed(t + 599) == 0);

  /* At t+600 the first kill leaves the rolling window. */
  CHECK(hang_allowed(t + 600) == 1);
  hang_record(t + 600, "h6");
  CHECK(g_hang_bo.streak == 6);
  CHECK(g_hang_bo.next_allowed == t + 900); /* still capped at 300 s */
  CHECK(g_hang_bo.kill_count == 5);
  CHECK(g_hang_bo.degraded == 0);
  CHECK(g_notify_count == 0);
}

/* Eight consecutive hang kills without STABLE_S healthy running reach the
 * terminal degraded ceiling: the ninth report is not killed, one notify fires,
 * and the WARN log carries the hang_id. */
static void test_hang_degraded_after_eight(void) {
  fake_clear();
  reset_policy_state();
  g_mono_secs = 1000;
  fake_proc(4321, "payload.elf", 1765000000LL, 123456LL, 1); /* writer core */
  comp core, slx;
  make_comp(&core, "radio305-core");
  make_comp(&slx, "slx (Soloist)");
  slx.pidfile = "sr_launch_hang_test.pid";
  sr_proc_identity_t core_base, slx_base;
  set_id(&core_base, 4321, "payload.elf", 1765000000LL, 123456LL, 1);
  CHECK(bind_adopted(&core, 4321, &core_base) == 1);
  set_id(&slx_base, 4242, "payload.elf", 1765000000LL, 123456LL, 1);

  const char* const logpath = "sr_launch_hang_test.log";
  g_log = fopen(logpath, "w");
  CHECK(g_log != NULL);
  static const int64_t kKillTimes[MAX_CONSEC_HANGS] = {1000, 1015, 1045, 1105, 1225, 1600, 1900, 2200};
  slx.failures = MAX_RESTARTS; /* hangs still bypass the crash cap */
  for (int i = 0; i < MAX_CONSEC_HANGS; ++i) {
    fake_proc(4242, "payload.elf", 1765000000LL, 123456LL, 1);
    CHECK(bind_adopted(&slx, 4242, &slx_base) == 1);
    write_hang(kValidWithId);
    check_slx_hang(&core, &slx, kKillTimes[i]);
    CHECK(g_kill_calls == i + 1);
    CHECK(slx.next_restart_reason == RESTART_REASON_HANG);
    int hang = 0;
    CHECK(restart_account(&slx, &hang) == 0);
    CHECK(hang == 1 && slx.failures == MAX_RESTARTS);
    CHECK(g_hang_bo.streak == i + 1);
    if (i < MAX_CONSEC_HANGS - 1) CHECK(g_hang_bo.degraded == 0);
  }
  CHECK(g_hang_bo.degraded == 1);
  CHECK(g_notify_count == 1);
  CHECK(strcmp(g_notify_last, "Radio 305: Soloist keeps stalling, so automatic restarts were paused") == 0);

  /* Degraded: another report is refused and no further kill happens. */
  fake_proc(4242, "payload.elf", 1765000000LL, 123456LL, 1);
  CHECK(bind_adopted(&slx, 4242, &slx_base) == 1);
  write_hang(kValidWithId);
  check_slx_hang(&core, &slx, 3000);
  CHECK(g_kill_calls == MAX_CONSEC_HANGS);
  CHECK(g_notify_count == 1);
  CHECK(slx.next_restart_reason == RESTART_REASON_NONE);
  CHECK(access(HANG_PATH, F_OK) != 0);
  CHECK(access(HANG_LAST, F_OK) == 0);

  fflush(g_log);
  fclose(g_log);
  g_log = NULL;
  FILE* rf = fopen(logpath, "rb");
  CHECK(rf != NULL);
  char buf[8192];
  size_t n = rf ? fread(buf, 1, sizeof buf - 1, rf) : 0;
  if (rf) fclose(rf);
  buf[n] = '\0';
  CHECK(strstr(buf, "WARN") != NULL);
  CHECK(strstr(buf, "hang_id=hid-1") != NULL);
  CHECK(strstr(buf, "reason=ws-stall") != NULL);
  unlink(logpath);
  unlink(HANG_LAST);
  unlink(slx.pidfile);
}

/* The streak/budget only resets after STABLE_S of healthy running with no
 * recent validated hang event. */
static void test_hang_reset_after_stable_run(void) {
  reset_policy_state();
  g_hang_bo.streak = 5;
  g_hang_bo.degraded = 1;
  g_hang_bo.degraded_logged = 1;
  g_hang_bo.next_allowed = 5000;
  g_hang_bo.kill_count = 2;
  g_hang_bo.kills[0] = 4900;
  g_hang_bo.kills[1] = 4950;
  g_hang_bo.last_event_mono = 1000;
  comp slx;
  make_comp(&slx, "slx (Soloist)");
  slx.started = 1000;
  slx.failures = 3;

  stable_running_reset(&slx, 1, 1599);
  CHECK(g_hang_bo.streak == 5 && g_hang_bo.degraded == 1 && slx.failures == 3);

  stable_running_reset(&slx, 1, 1600);
  CHECK(g_hang_bo.streak == 0);
  CHECK(g_hang_bo.degraded == 0);
  CHECK(g_hang_bo.degraded_logged == 0);
  CHECK(g_hang_bo.kill_count == 0);
  CHECK(g_hang_bo.next_allowed == 0);
  CHECK(g_hang_bo.last_event_mono == 0);
  CHECK(slx.failures == 0);

  /* A validated hang event inside the window delays the reset even if the
   * process uptime already crossed STABLE_S. */
  g_hang_bo.streak = 4;
  g_hang_bo.last_event_mono = 1550;
  slx.started = 1000;
  stable_running_reset(&slx, 1, 1600);
  CHECK(g_hang_bo.streak == 4);
  stable_running_reset(&slx, 1, 1550 + STABLE_S);
  CHECK(g_hang_bo.streak == 0);
}

/* Set a heartbeat file's mtime (a wall-clock value) without touching the fake
 * monotonic clock. */
static void write_hb(const char* path, time_t mtime_sec) {
  FILE* f = fopen(path, "wb");
  CHECK(f != NULL);
  if (!f) return;
  CHECK(fputs("x", f) >= 0);
  fclose(f);
  struct timeval tv[2];
  tv[0].tv_sec = mtime_sec;
  tv[0].tv_usec = 0;
  tv[1].tv_sec = mtime_sec;
  tv[1].tv_usec = 0;
  CHECK(utimes(path, tv) == 0);
}

/* Heartbeat staleness is driven by mtime changes on the monotonic clock, so
 * wall-clock jumps (forward or backward) cannot forge or hide a wedge. */
static void test_heartbeat_monotonic_clock(void) {
  const char* hb = "sr_launch_hang_test.hb";
  unlink(hb);
  comp c;
  make_comp(&c, "slx (Soloist)");
  c.heartbeat = hb;
  c.started = 50;
  g_mono_secs = 100;
  CHECK(mono_now() == 100);
  write_hb(hb, 5000); /* mtime far in the future */
  CHECK(heartbeat_stale(&c, 100) == 0);
  CHECK(c.heartbeat_seen == 1);
  CHECK(c.hb_last_mtime == (time_t)5000);
  CHECK(c.hb_last_change_mono == 100);
  CHECK(heartbeat_stale(&c, 129) == 0);
  CHECK(heartbeat_stale(&c, 130) == 0); /* exactly 30 s old: not stale yet */
  CHECK(heartbeat_stale(&c, 131) == 1);

  /* Backward wall-clock jump: the new mtime looks old, but the change is
   * observed now and freshness counts from now. */
  write_hb(hb, 1);
  g_mono_secs = 132;
  CHECK(heartbeat_stale(&c, 132) == 0);
  CHECK(c.hb_last_mtime == (time_t)1);
  CHECK(c.hb_last_change_mono == 132);
  CHECK(heartbeat_stale(&c, 162) == 0);
  CHECK(heartbeat_stale(&c, 163) == 1);

  /* Forward wall-clock jump: a new future mtime is again only fresh for the
   * next HEARTBEAT_STALE_S monotonic seconds. */
  write_hb(hb, 1765000000);
  g_mono_secs = 164;
  CHECK(heartbeat_stale(&c, 164) == 0);
  CHECK(c.hb_last_change_mono == 164);
  CHECK(heartbeat_stale(&c, 194) == 0);
  CHECK(heartbeat_stale(&c, 195) == 1);

  /* Startup grace still applies after a fresh start. */
  c.started = 195;
  c.hb_last_change_mono = 100;
  CHECK(heartbeat_stale(&c, 200) == 0);
  CHECK(heartbeat_stale(&c, 230) == 1);

  /* A component that never publishes a heartbeat file is never stale. */
  comp nohb;
  make_comp(&nohb, "radio305-core");
  nohb.heartbeat = "sr_launch_hang_test.missing";
  nohb.started = 0;
  CHECK(heartbeat_stale(&nohb, 99999) == 0);
  unlink(hb);
}

/* A single watch tick whose monotonic delta exceeds REST_RESUME_JUMP_S is a
 * Rest Mode resume: startup grace and heartbeat change clocks are re-baselined
 * so healthy children are not killed. */
static void test_rest_mode_resume_rebaseline(void) {
  comp comps[2];
  make_comp(&comps[0], "radio305-core");
  make_comp(&comps[1], "slx (Soloist)");
  comps[0].started = 100;
  comps[1].started = 100;
  comps[1].heartbeat_seen = 1;
  comps[1].hb_last_mtime = 5000;
  comps[1].hb_last_change_mono = 100;

  const char* hb = "sr_launch_hang_test.hb2";
  unlink(hb);
  comps[1].heartbeat = hb;
  write_hb(hb, 5000);

  int64_t last_now = 0;
  CHECK(watch_clock_tick(comps, 2, 100, &last_now) == 0);
  CHECK(last_now == 100);
  CHECK(watch_clock_tick(comps, 2, 105, &last_now) == 0);
  CHECK(last_now == 105);
  CHECK(comps[1].hb_last_change_mono == 100);

  /* Before resume the heartbeat is stale by monotonic age (105 - 100? make it later). */
  CHECK(heartbeat_stale(&comps[1], 200) == 1);

  /* Next tick jumps far past the 15 s tolerance: re-baseline both children. */
  const int64_t jump = watch_clock_tick(comps, 2, 500, &last_now);
  CHECK(jump == 395);
  CHECK(last_now == 500);
  CHECK(comps[0].started == 500);
  CHECK(comps[1].started == 500);
  CHECK(comps[1].hb_last_change_mono == 500);
  CHECK(comps[1].stale_logged == 0);

  /* Right after resume: fresh, not stale, and grace restarted. */
  g_mono_secs = 500;
  CHECK(heartbeat_stale(&comps[1], 500) == 0);
  CHECK(heartbeat_stale(&comps[1], 510) == 0); /* inside restarted grace */
  CHECK(heartbeat_stale(&comps[1], 531) == 1); /* grace passed and >30 s stale */

  /* A normal tick after resume does not re-baseline again. */
  CHECK(watch_clock_tick(comps, 2, 505, &last_now) == 0);
  unlink(hb);
}

static void write_shadow(const char* text) {
  FILE* f = fopen(SHADOW_FULL_PATH, "wb");
  CHECK(f != NULL);
  if (!f) return;
  CHECK(fputs(text, f) >= 0);
  fclose(f);
}

/* Planned shadow-table recycle classification: identity match + marker
 * consumption + its own bounded rolling budget, falling back to crash
 * accounting once spent. */
static void test_shadow_recycle_classification(void) {
  reset_policy_state();
  comp slx;
  make_comp(&slx, "slx (Soloist)");
  slx.pidfile = "sr_launch_hang_test.pid";
  set_id(&slx.ident, 4242, "payload.elf", 1765000000LL, 123456LL, 1);
  slx.ident_valid = 1;

  static const char kMatch[] =
      "reason=shadow-near-full table=mutex fill=7500/8192 pid=4242 "
      "slx_start_sec=1765000000 slx_start_usec=123456\n";
  unlink(SHADOW_FULL_PATH);
  CHECK(check_shadow_recycle(&slx, 10000) == 0); /* no marker */

  for (int i = 0; i < MAX_RECYCLES_WINDOW; ++i) {
    write_shadow(kMatch);
    CHECK(check_shadow_recycle(&slx, 10000 + i) == 1);
    CHECK(access(SHADOW_FULL_PATH, F_OK) != 0); /* consumed once */
  }
  CHECK(g_recycle_bo.count == MAX_RECYCLES_WINDOW);

  /* Fifth inside the rolling hour falls back to crash accounting. */
  write_shadow(kMatch);
  CHECK(check_shadow_recycle(&slx, 10004) == 0);
  CHECK(access(SHADOW_FULL_PATH, F_OK) != 0); /* matched marker still consumed */
  CHECK(g_recycle_bo.count == MAX_RECYCLES_WINDOW);
  slx.failures = 0;
  slx.next_restart_reason = RESTART_REASON_NONE;
  int hang = 0;
  CHECK(restart_account(&slx, &hang) == 0);
  CHECK(hang == 0);
  CHECK(slx.failures == 1);

  /* After the first recycle leaves the 3600 s window, a new one is allowed. */
  write_shadow(kMatch);
  CHECK(check_shadow_recycle(&slx, 10000 + RECYCLE_WINDOW_S) == 1);

  /* A recycle restart reason bypasses crash accounting like a hang reason. */
  slx.failures = 2;
  slx.next_restart_reason = RESTART_REASON_RECYCLE;
  hang = 0;
  CHECK(restart_account(&slx, &hang) == 0);
  CHECK(hang == 0);
  CHECK(slx.failures == 2);
  CHECK(slx.next_restart_reason == RESTART_REASON_NONE);

  /* Identity mismatches and malformed markers fall back. */
  static const char* const kMismatch[] = {
      "reason=shadow-near-full table=mutex fill=1/2 pid=9999 "
      "slx_start_sec=1765000000 slx_start_usec=123456\n",
      "reason=shadow-near-full table=mutex fill=1/2 pid=4242 "
      "slx_start_sec=1765000001 slx_start_usec=123456\n",
      "reason=shadow-near-full table=mutex fill=1/2 pid=4242 "
      "slx_start_sec=1765000000 slx_start_usec=123457\n",
      "reason=shadow-near-full table=mutex fill=1/2 pid=4242 slx_start_sec=1765000000\n",
      "garbage\n",
  };
  for (size_t i = 0; i < sizeof kMismatch / sizeof kMismatch[0]; ++i) {
    write_shadow(kMismatch[i]);
    const int before = g_recycle_bo.count;
    CHECK(check_shadow_recycle(&slx, 20000) == 0);
    CHECK(g_recycle_bo.count == before);
  }

  /* A marker without the start pair (the current slx format) matches on the
   * bound pid and is consumed once the budget has room again. */
  static const char kNoStart[] =
      "reason=shadow-near-full table=mutex fill=7500/8192 pid=4242\n";
  memset(&g_recycle_bo, 0, sizeof g_recycle_bo);
  write_shadow(kNoStart);
  CHECK(check_shadow_recycle(&slx, 30000) == 1);
  CHECK(access(SHADOW_FULL_PATH, F_OK) != 0);
  unlink(SHADOW_FULL_PATH);

  /* Unbound identity never classifies (fail closed). */
  comp unbound;
  make_comp(&unbound, "slx (Soloist)");
  write_shadow(kMatch);
  CHECK(check_shadow_recycle(&unbound, 20000) == 0);
  unlink(SHADOW_FULL_PATH);
}

/* hang_set_aside_from rotates between exactly two stale slots. */
static void test_hang_stale_rotation_bounded(void) {
  reset_policy_state();
  unlink_aside();
  for (int i = 0; i < 6; ++i) {
    write_hang(kValid);
    hang_set_aside_from(HANG_PATH, "rotation test");
  }
  CHECK(access(HANG_PATH ".stale.0", F_OK) == 0);
  CHECK(access(HANG_PATH ".stale.1", F_OK) == 0);
  CHECK(access(HANG_PATH ".stale.2", F_OK) != 0);
  int stale_count = 0;
  const char* const prefix = HANG_PATH ".stale.";
  const size_t plen = strlen(prefix);
  DIR* d = opendir(".");
  if (d) {
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
      if (strncmp(e->d_name, prefix, plen) == 0) ++stale_count;
    }
    closedir(d);
  }
  CHECK(stale_count == 2);
  unlink_aside();
}

/* Bind a matching radio-core + slx pair in the fake process table. */
static void setup_bound_pair(comp* core, comp* slx) {
  make_comp(core, "radio305-core");
  make_comp(slx, "slx (Soloist)");
  slx->pidfile = "sr_launch_hang_test.pid";
  sr_proc_identity_t base;
  set_id(&base, 4321, "payload.elf", 1765000000LL, 123456LL, 1);
  CHECK(bind_adopted(core, 4321, &base) == 1);
  set_id(&base, 4242, "payload.elf", 1765000000LL, 123456LL, 1);
  CHECK(bind_adopted(slx, 4242, &base) == 1);
}

/* Astra M2: the atomic claim is the first step. A report absent or withdrawn
 * before the claim (SoloistLink recovered) must never signal slx or charge the
 * hang budget. */
static void test_withdrawn_hang_no_kill(void) {
  fake_clear();
  reset_policy_state();
  g_mono_secs = 1000000;
  fake_proc(4321, "payload.elf", 1765000000LL, 123456LL, 1);
  fake_proc(4242, "payload.elf", 1765000000LL, 123456LL, 1);
  comp core, slx;
  setup_bound_pair(&core, &slx);

  unlink(HANG_PATH);
  unlink(HANG_CLAIM_PATH);
  check_slx_hang(&core, &slx, g_mono_secs);
  CHECK(g_kill_calls == 0);
  CHECK(g_hang_bo.kill_count == 0 && g_hang_bo.streak == 0);
  CHECK(g_hang_bo.next_allowed == 0 && g_hang_bo.degraded == 0);
  CHECK(g_hang_bo.last_event_mono == 0);
  CHECK(slx.next_restart_reason == RESTART_REASON_NONE);
  CHECK(access(HANG_PATH, F_OK) != 0);
  CHECK(access(HANG_CLAIM_PATH, F_OK) != 0);
  CHECK(access(HANG_LAST, F_OK) != 0);

  /* Written then withdrawn before the claim: same no-op. */
  write_hang(kValid);
  unlink(HANG_PATH);
  check_slx_hang(&core, &slx, g_mono_secs);
  CHECK(g_kill_calls == 0);
  CHECK(g_hang_bo.kill_count == 0 && g_hang_bo.streak == 0);
  CHECK(slx.next_restart_reason == RESTART_REASON_NONE);
  CHECK(access(HANG_CLAIM_PATH, F_OK) != 0);
}

/* Astra M3 + Opus Major #2: after a Rest Mode monotonic jump, hang reports are
 * set aside for REST_RESUME_GRACE_S without killing slx or charging budget. */
static void test_post_resume_grace_sets_aside(void) {
  fake_clear();
  reset_policy_state();
  unlink_aside();
  fake_proc(4321, "payload.elf", 1765000000LL, 123456LL, 1);
  fake_proc(4242, "payload.elf", 1765000000LL, 123456LL, 1);
  comp core, slx;
  setup_bound_pair(&core, &slx);

  comp comps[2];
  make_comp(&comps[0], "radio305-core");
  make_comp(&comps[1], "slx (Soloist)");
  int64_t last_now = 0;
  CHECK(watch_clock_tick(comps, 2, 100, &last_now) == 0);
  const int64_t jump = watch_clock_tick(comps, 2, 500, &last_now);
  CHECK(jump == 400);
  CHECK(g_resume_grace_until == 500 + REST_RESUME_GRACE_S);

  write_hang(kValid);
  g_mono_secs = 559;
  check_slx_hang(&core, &slx, 559);
  CHECK(g_kill_calls == 0);
  CHECK(g_hang_bo.kill_count == 0 && g_hang_bo.streak == 0);
  CHECK(g_hang_bo.next_allowed == 0 && g_hang_bo.degraded == 0);
  CHECK(g_hang_bo.last_event_mono == 0);
  CHECK(slx.next_restart_reason == RESTART_REASON_NONE);
  CHECK(access(HANG_PATH, F_OK) != 0);
  CHECK(access(HANG_CLAIM_PATH, F_OK) != 0);
  CHECK(access(HANG_PATH ".stale.0", F_OK) == 0 || access(HANG_PATH ".stale.1", F_OK) == 0);

  /* At the grace deadline the same report is acted on normally. */
  write_hang(kValid);
  g_mono_secs = 560;
  check_slx_hang(&core, &slx, 560);
  CHECK(g_kill_calls == 1);
  CHECK(g_hang_bo.kill_count == 1 && g_hang_bo.streak == 1);
  CHECK(slx.next_restart_reason == RESTART_REASON_HANG);
  unlink_aside();
  unlink(HANG_LAST);
  unlink(slx.pidfile);
}

/* Astra M2 follow-up: an unknown slx query sets the claimed report aside (never
 * restores it) and a newer report written while claiming is never overwritten. */
static const char kNewerHang[] =
    "writer=radio305-core pid=4321\n"
    "slx_pid=4242 slx_comm=payload.elf\n"
    "slx_start_sec=1765000000 slx_start_usec=123456\n"
    "hang_id=newer-1 reason=ws-stall\n";

static void query_hook_newer(int pid) {
  if (pid != 4242) return;
  FILE* f = fopen(HANG_PATH, "wb");
  if (!f) return;
  fputs(kNewerHang, f);
  fclose(f);
}

static void test_unknown_query_sets_aside_not_restore(void) {
  fake_clear();
  reset_policy_state();
  unlink_aside();
  unlink(HANG_PATH);
  unlink(HANG_LAST);
  unlink(HANG_CLAIM_PATH);
  g_mono_secs = 1000000;
  fake_proc(4321, "payload.elf", 1765000000LL, 123456LL, 1);
  fake_proc(4242, "payload.elf", 1765000000LL, 123456LL, 1);
  comp core, slx;
  setup_bound_pair(&core, &slx);

  write_hang(kValid);
  g_unknown_pid = 4242;
  check_slx_hang(&core, &slx, g_mono_secs);
  CHECK(g_kill_calls == 0);
  CHECK(g_hang_bo.kill_count == 0 && g_hang_bo.streak == 0);
  CHECK(g_hang_bo.last_event_mono == 0);
  CHECK(slx.next_restart_reason == RESTART_REASON_NONE);
  CHECK(access(HANG_PATH, F_OK) != 0); /* set aside, never restored */
  CHECK(access(HANG_CLAIM_PATH, F_OK) != 0);
  CHECK(access(HANG_PATH ".stale.0", F_OK) == 0 || access(HANG_PATH ".stale.1", F_OK) == 0);

  /* A newer HANG_PATH written while the claim is being checked must survive the
   * unknown-query branch untouched. */
  unlink_aside();
  unlink(HANG_PATH);
  write_hang(kValid);
  g_query_hook = query_hook_newer;
  check_slx_hang(&core, &slx, g_mono_secs);
  g_query_hook = NULL;
  CHECK(g_kill_calls == 0);
  CHECK(access(HANG_CLAIM_PATH, F_OK) != 0);
  char buf[512];
  FILE* f = fopen(HANG_PATH, "rb");
  CHECK(f != NULL);
  const size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
  if (f) fclose(f);
  buf[n] = '\0';
  CHECK(strstr(buf, "hang_id=newer-1") != NULL);
  unlink(HANG_PATH);
  unlink(HANG_LAST);
  unlink_aside();
}

/* Astra M9: a FIFO at a control-file path must be rejected without blocking
 * the watchdog (O_NONBLOCK + regular-file check). */
static void test_non_regular_hang_file_no_block(void) {
  fake_clear();
  reset_policy_state();
  unlink_aside();
  fake_proc(4321, "payload.elf", 1765000000LL, 123456LL, 1);
  fake_proc(4242, "payload.elf", 1765000000LL, 123456LL, 1);
  comp core, slx;
  setup_bound_pair(&core, &slx);

  unlink(HANG_PATH);
  CHECK(mkfifo(HANG_PATH, 0600) == 0);
  g_mono_secs = 1000000;
  check_slx_hang(&core, &slx, g_mono_secs);
  CHECK(g_kill_calls == 0);
  CHECK(g_hang_bo.kill_count == 0 && g_hang_bo.streak == 0);
  CHECK(g_hang_bo.last_event_mono == 0);
  CHECK(slx.next_restart_reason == RESTART_REASON_NONE);
  CHECK(access(HANG_PATH, F_OK) != 0);
  CHECK(access(HANG_CLAIM_PATH, F_OK) != 0);
  unlink_aside();

  /* shadow-full FIFO marker: refused without blocking, budget untouched. */
  unlink(SHADOW_FULL_PATH);
  CHECK(mkfifo(SHADOW_FULL_PATH, 0600) == 0);
  CHECK(check_shadow_recycle(&slx, 10000) == 0);
  CHECK(g_recycle_bo.count == 0);
  unlink(SHADOW_FULL_PATH);

  /* pid file FIFO: read_pid returns -1 without blocking. */
  const char* fifo_pid = "sr_launch_hang_test.fifo.pid";
  unlink(fifo_pid);
  CHECK(mkfifo(fifo_pid, 0600) == 0);
  CHECK(read_pid(fifo_pid) == -1);
  unlink(fifo_pid);
}

int main(void) {
  unlink(HANG_PATH);
  unlink(HANG_LAST);
  unlink(HANG_CLAIM_PATH);
  unlink(SHADOW_FULL_PATH);
  test_valid();
  test_any_order();
  test_missing_each_required();
  test_malformed_values();
  test_comm_length();
  test_hang_optional_fields();
  test_recycle_parser();
  test_identity_truth_table();
  test_report_matches_bound();
  test_adopt_binds_core_for_hang();
  test_adopt_identity_mismatch_rejects();
  test_hang_restart_not_counted();
  test_failed_kill_not_exempt();
  test_hang_cooldown_escalation_and_rolling_window();
  test_hang_degraded_after_eight();
  test_hang_reset_after_stable_run();
  test_heartbeat_monotonic_clock();
  test_rest_mode_resume_rebaseline();
  test_shadow_recycle_classification();
  test_hang_stale_rotation_bounded();
  test_withdrawn_hang_no_kill();
  test_post_resume_grace_sets_aside();
  test_unknown_query_sets_aside_not_restore();
  test_non_regular_hang_file_no_block();
  unlink(HANG_PATH);
  unlink(HANG_LAST);
  unlink(HANG_CLAIM_PATH);
  unlink(SHADOW_FULL_PATH);
  printf("sr_launch_hang (%d failure(s))\n", failures);
  return failures == 0 ? 0 : 1;
}
