// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
/* Host tests for sr-launch's pure slx hang-report parser (tools/sr-launch/hang_file.h)
 * and the identity equality it feeds (proc_supervise.h). launch.c itself needs the
 * PS5 sysctl and payload APIs, so the reader, the kill path and the slx.id publish
 * are not exercised here (a process-level integration test is out of scope). */
#include <stdio.h>
#include <string.h>

#include "hang_file.h"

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

int main(void) {
  test_valid();
  test_any_order();
  test_missing_each_required();
  test_malformed_values();
  test_comm_length();
  test_identity_truth_table();
  test_report_matches_bound();
  printf("sr_launch_hang (%d failure(s))\n", failures);
  return failures == 0 ? 0 : 1;
}
