// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
/*
 * slx_trace_persistence_test: an ordinary POSIX stdio buffering experiment.
 *
 * This is a libc behaviour harness only. It does NOT exercise slx, Soloist,
 * the guest trampoline, signals, or a crash, and it is not proof of the
 * cause of issue #1.
 *
 * Correspondence with port/slx/slx.c (read for this harness, not linked):
 *   - slx_trace_to(path) closes any old g_trace and does fopen(path, "w");
 *     slx_trace_to(NULL) fclose()s g_trace.
 *   - main() opens getenv("SLX_TRACE") the same way: fopen(path, "w").
 *   - slx_post_call() writes each trace line with
 *       fprintf(g_trace, "%p %s -> 0x%llx errno %d\n", ...)
 *     under g_trace_mx, with no fflush() and no setvbuf() on g_trace
 *     (the setvbuf calls in main() cover only stdout/stderr).
 *   - So a trace line in flight is subject to the stdio buffering of a
 *     regular file unless the fclose() in slx_trace_to(NULL) runs.
 *
 * What this harness mimics, in a plain forked child using the host libc:
 * fopen(path, "w") + fprintf(..., "\n") + _exit() (no fclose, no exit
 * cleanup), under three buffering choices. _exit() here is the ordinary
 * "handlers/atexit never ran" step, nothing more.
 *
 * Assertions are deliberately asymmetric:
 *   - default buffering: OBSERVATION ONLY. Whether a short line survives
 *     _exit() depends on the libc's default buffering for a regular file,
 *     so no byte count is asserted -- only that what arrived is either
 *     nothing or the intact line (never a partial/garbled fragment).
 *   - explicit fflush() before _exit(): the exact line must be present.
 *   - setvbuf(_IOLBF) with a trailing newline before _exit(): ditto.
 *   - reopening the same path with fopen(path, "w"): the prior trace must
 *     be gone; only the reopened write is present.
 */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#define _DEFAULT_SOURCE 1 /* mkstemp() declaration on glibc with -std=c11 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_fail;
#define CHECK(c) \
  do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

/* Same shape as slx_post_call()'s "%p %s -> 0x%llx errno %d\n". */
static const char kTraceLine[] = "0x00001234 test_import -> 0x56 errno 0\n";
static const char kPriorTrace[] =
    "prior trace line that reopening must truncate away\n"
    "a second prior line, longer than the replacement\n";

enum trace_mode {
  MODE_DEFAULT,    /* no setvbuf, no fflush: as slx_post_call() writes today */
  MODE_FLUSHED,    /* fprintf + fflush before _exit */
  MODE_LINE_BUFFERED, /* setvbuf(_IOLBF) + fprintf("\n"-terminated) */
};

/* Child side: opens its OWN FILE* for path (never an inherited one), writes
 * the trace-style line, then _exit()s without fclose()/exit() cleanup.
 * Distinct exit codes name the failing step for the parent's report. */
static void child_write_and_exit(const char* path, enum trace_mode mode) {
  FILE* fp = fopen(path, "w"); /* "w": truncates, as in slx_trace_to()/SLX_TRACE */
  if (!fp) _exit(42);
  if (mode == MODE_LINE_BUFFERED && setvbuf(fp, NULL, _IOLBF, 0) != 0) _exit(43);
  if (fprintf(fp, "%s", kTraceLine) < 0) _exit(44);
  if (mode == MODE_FLUSHED && fflush(fp) != 0) _exit(45);
  _exit(0); /* MODE_DEFAULT deliberately leaves the line in the stdio buffer */
}

/* Parent side: fork, let the child do the above, reap it, and require a
 * clean _exit(0). Returns 1 only in that case. */
static int run_child(const char* path, enum trace_mode mode) {
  fflush(stdout); /* keep any buffered parent output out of the child */
  pid_t pid = fork();
  if (pid < 0) {
    fprintf(stderr, "FAIL fork: %s\n", strerror(errno));
    ++g_fail;
    return 0;
  }
  if (pid == 0) child_write_and_exit(path, mode); /* never returns */

  int status = 0;
  pid_t waited;
  do {
    waited = waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  CHECK(waited == pid);
  if (waited != pid) return 0;
  if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    fprintf(stderr, "FAIL child for %s: wait status 0x%x (exit %d)\n", path, status, code);
    ++g_fail;
    return 0;
  }
  return 1;
}

/* mkstemp a fresh path (closed empty file); the caller unlinks it. */
static int make_path(char* path, size_t cap) {
  if (snprintf(path, cap, "/tmp/slx_trace_persistence_XXXXXX") >= (int)cap) return 0;
  int fd = mkstemp(path);
  if (fd < 0) return 0;
  if (close(fd) != 0) {
    unlink(path);
    return 0;
  }
  return 1;
}

/* Read the whole file (it is far below cap by construction). On overflow
 * *out_len reports cap+1 so exact-match checks fail on length. */
static int read_file(const char* path, char* buf, size_t cap, size_t* out_len) {
  FILE* fp = fopen(path, "rb");
  if (!fp) return 0;
  size_t n = fread(buf, 1, cap, fp);
  if (ferror(fp)) {
    fclose(fp);
    return 0;
  }
  if (n == cap && fgetc(fp) != EOF) {
    *out_len = cap + 1;
    fclose(fp);
    return 1;
  }
  if (fclose(fp) != 0) return 0;
  *out_len = n;
  return 1;
}

static int bytes_match(const char* buf, size_t len, const char* expected) {
  size_t want = strlen(expected);
  return len == want && memcmp(buf, expected, want) == 0;
}

static void expect_exact(const char* what, const char* buf, size_t len, const char* expected) {
  if (bytes_match(buf, len, expected)) return;
  ++g_fail;
  fprintf(stderr, "FAIL %s: expected %zu bytes, got %zu bytes: '%.*s'\n", what, strlen(expected), len,
          (int)(len < 512 ? len : 512), buf);
}

int main(void) {
  char path[64];
  char buf[512];
  size_t len = 0;

  printf("slx trace persistence: ordinary libc stdio experiment "
         "(not slx integration, not proof of issue #1 cause)\n");

  /* 1. Default buffering + _exit: observation only, asserted nowhere. */
  CHECK(make_path(path, sizeof path));
  if (run_child(path, MODE_DEFAULT)) {
    CHECK(read_file(path, buf, sizeof buf, &len));
    printf("default buffering: %zu of %zu trace bytes survived _exit "
           "(platform-dependent; not asserted)\n",
           len, strlen(kTraceLine));
    CHECK(len == 0 || bytes_match(buf, len, kTraceLine));
  }
  unlink(path);

  /* 2. Explicit fflush before _exit: exact line must be on disk. */
  CHECK(make_path(path, sizeof path));
  if (run_child(path, MODE_FLUSHED)) {
    CHECK(read_file(path, buf, sizeof buf, &len));
    expect_exact("fflush", buf, len, kTraceLine);
  }
  unlink(path);

  /* 3. Line buffering: the trailing newline must flush the line. */
  CHECK(make_path(path, sizeof path));
  if (run_child(path, MODE_LINE_BUFFERED)) {
    CHECK(read_file(path, buf, sizeof buf, &len));
    expect_exact("line-buffered", buf, len, kTraceLine);
  }
  unlink(path);

  /* 4. Reopening with "w" truncates a prior trace (slx_trace_to() shape):
   *    seed a longer prior trace, verify it, then a child reopens the same
   *    path with "w", writes the short line, fflushes, _exits. */
  CHECK(make_path(path, sizeof path));
  {
    FILE* fp = fopen(path, "w");
    CHECK(fp != NULL);
    if (fp) {
      CHECK(fputs(kPriorTrace, fp) != EOF);
      CHECK(fclose(fp) == 0);
    }
    CHECK(read_file(path, buf, sizeof buf, &len));
    expect_exact("seeded prior trace", buf, len, kPriorTrace);

    if (run_child(path, MODE_FLUSHED)) {
      CHECK(read_file(path, buf, sizeof buf, &len));
      expect_exact("reopen with \"w\" truncates prior trace", buf, len, kTraceLine);
    }
  }
  unlink(path);

  printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
