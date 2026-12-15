// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Host test for kill-payloads' launcher protection (tools/slx-kill/kill-payloads.c): the ppid-chain
// skip set and the pidfile text parser, against a synthetic kinfo_proc array. No syscalls.
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

/* The host has no BSD kinfo_proc; define the slice kill-payloads uses before including it. */
struct kinfo_proc {
  int ki_structsize;
  pid_t ki_pid;
  pid_t ki_ppid;
  char ki_comm[16];
};

#define KILL_PAYLOADS_HOST_TEST 1
#include "../tools/slx-kill/kill-payloads.c"

static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static struct kinfo_proc entry(pid_t pid, pid_t ppid) {
  struct kinfo_proc e;
  memset(&e, 0, sizeof e);
  e.ki_structsize = (int)sizeof e;
  e.ki_pid = pid;
  e.ki_ppid = ppid;
  return e;
}

static int set_eq(const pid_t* got, int n, const pid_t* want, int want_n) {
  if (n != want_n) return 0;
  for (int i = 0; i < n; ++i) {
    if (got[i] != want[i]) return 0;
  }
  return 1;
}

static void check_parse_ok(const char* text, pid_t want) {
  pid_t pid = 0;
  CHECK(parse_launcher_pid_text(text, strlen(text), &pid) == 0);
  CHECK(pid == want);
}

static void check_parse_bad(const char* text) {
  pid_t pid = 0;
  CHECK(parse_launcher_pid_text(text, strlen(text), &pid) != 0);
}

int main(void) {
  /* Chain: 100 -> 10 -> 1 gives {100, 10, 1}. */
  {
    const struct kinfo_proc kp[] = {entry(100, 10), entry(10, 1), entry(1, 0)};
    pid_t out[SKIP_MAX];
    const int n = build_skip_set(kp, 3, sizeof kp[0], 100, out, SKIP_MAX);
    const pid_t want[] = {100, 10, 1};
    CHECK(set_eq(out, n, want, 3));
    CHECK(pid_in_set(out, n, 10));
    CHECK(!pid_in_set(out, n, 999));
  }
  /* Cycle: 100 -> 50 -> 100 stops (no duplicates, well under the cap), no infinite loop. */
  {
    const struct kinfo_proc kp[] = {entry(100, 50), entry(50, 100)};
    pid_t out[SKIP_MAX];
    const int n = build_skip_set(kp, 2, sizeof kp[0], 100, out, SKIP_MAX);
    const pid_t want[] = {100, 50};
    CHECK(set_eq(out, n, want, 2));
    CHECK(n <= SKIP_MAX);
  }
  /* Hard cap: a chain longer than the cap is truncated at SKIP_MAX entries. */
  {
    struct kinfo_proc kp[40];
    for (int i = 0; i < 40; ++i) kp[i] = entry(1000 + i, 1001 + i);
    pid_t out[SKIP_MAX];
    const int n = build_skip_set(kp, 40, sizeof kp[0], 1000, out, SKIP_MAX);
    CHECK(n == SKIP_MAX);
    CHECK(out[0] == 1000);
    CHECK(out[SKIP_MAX - 1] == 1000 + SKIP_MAX - 1);
  }
  /* Launcher not in the array: the skip set is just the launcher pid. */
  {
    const struct kinfo_proc kp[] = {entry(10, 1), entry(1, 0)};
    pid_t out[SKIP_MAX];
    const int n = build_skip_set(kp, 2, sizeof kp[0], 999, out, SKIP_MAX);
    const pid_t want[] = {999};
    CHECK(set_eq(out, n, want, 1));
    CHECK(build_skip_set(kp, 2, sizeof kp[0], 0, out, SKIP_MAX) == 0);
  }
  /* Strided records (the PS5 kernel record is larger than the SDK's): lookups must step by stride. */
  {
    struct {
      struct kinfo_proc e;
      char pad[8];
    } recs[] = {{entry(100, 10), {0}}, {entry(10, 1), {0}}, {entry(1, 0), {0}}};
    pid_t out[SKIP_MAX];
    const int n = build_skip_set(&recs[0].e, 3, sizeof recs[0], 100, out, SKIP_MAX);
    const pid_t want[] = {100, 10, 1};
    CHECK(set_eq(out, n, want, 3));
  }
  /* Pidfile text parsing. */
  check_parse_ok("100\n", 100);
  check_parse_ok("  42 \t\r\n", 42);
  check_parse_ok("7", 7);
  check_parse_bad("");
  check_parse_bad("  \n");
  check_parse_bad("abc");
  check_parse_bad("12x");
  check_parse_bad("x12");
  check_parse_bad("1 2");
  check_parse_bad("0");
  check_parse_bad("-5");
  check_parse_bad("99999999999999999999");
  if (g_fail) {
    fprintf(stderr, "kill_payloads: %d failure(s)\n", g_fail);
    return 1;
  }
  printf("kill_payloads: all checks passed\n");
  return 0;
}
