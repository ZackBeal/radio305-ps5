// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once

/* Pure parser for the stall report /data/soloist/hang that radio305-core
 * writes (src/source/soloist_link.cpp, publishHangFile). Header-only, like
 * proc_supervise.h, so the host test runs it without the PS5 process APIs.
 *
 * The file is whitespace-separated key=value tokens in any order. Required
 * keys, each exactly once: writer=radio305-core, pid, slx_pid, slx_comm,
 * slx_start_sec, slx_start_usec. Other keys (reason=...) are ignored.
 * Fails closed: a missing, duplicated, malformed or out-of-range value
 * rejects the whole file. */
#include <limits.h>
#include <stddef.h>
#include <string.h>

#include "proc_supervise.h"

struct hang_fields {
  int writer_pid;                  /* pid=<P>: the radio core that wrote the report */
  int slx_pid;                     /* slx_pid=<P> */
  char slx_comm[SR_PROC_COMM_MAX]; /* slx_comm=<C>, NUL-terminated */
  long long slx_start_sec;         /* slx_start_sec=<S> */
  long long slx_start_usec;        /* slx_start_usec=<U>, below 1000000 */
};

#define HANG_SEEN_WRITER 1u
#define HANG_SEEN_WRITER_PID 2u
#define HANG_SEEN_SLX_PID 4u
#define HANG_SEEN_SLX_COMM 8u
#define HANG_SEEN_SLX_SEC 16u
#define HANG_SEEN_SLX_USEC 32u
#define HANG_SEEN_ALL 63u

static inline int hang_is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

static inline int hang_key_is(const char* tok, size_t klen, const char* key) {
  return strlen(key) == klen && memcmp(tok, key, klen) == 0;
}

/* Decimal digits only, 1 to 18 of them, into *out. */
static inline int hang_number(const char* v, size_t n, long long* out) {
  if (n == 0 || n > 18) return 0;
  long long x = 0;
  for (size_t i = 0; i < n; ++i) {
    if (v[i] < '0' || v[i] > '9') return 0;
    x = x * 10 + (v[i] - '0');
  }
  *out = x;
  return 1;
}

/* 1 when every required key is present exactly once and well formed, else 0
 * (and *out is then unusable). buf must be NUL-terminated. */
static inline int parse_hang_fields(const char* buf, struct hang_fields* out) {
  unsigned seen = 0;
  long long num = 0;
  if (!buf || !out) return 0;
  memset(out, 0, sizeof *out);
  const char* p = buf;
  for (;;) {
    while (*p && hang_is_space(*p)) ++p;
    if (*p == '\0') break;
    const char* tok = p;
    while (*p && !hang_is_space(*p)) ++p;
    const size_t tlen = (size_t)(p - tok);
    const char* eq = memchr(tok, '=', tlen);
    if (!eq) return 0; /* a bare word is not key=value */
    const size_t klen = (size_t)(eq - tok);
    const char* val = eq + 1;
    const size_t vlen = tlen - klen - 1;
    if (hang_key_is(tok, klen, "writer")) {
      if ((seen & HANG_SEEN_WRITER) || vlen != 13 || memcmp(val, "radio305-core", 13) != 0) return 0;
      seen |= HANG_SEEN_WRITER;
    } else if (hang_key_is(tok, klen, "pid")) {
      if ((seen & HANG_SEEN_WRITER_PID) || !hang_number(val, vlen, &num) || num <= 0 || num > INT_MAX)
        return 0;
      out->writer_pid = (int)num;
      seen |= HANG_SEEN_WRITER_PID;
    } else if (hang_key_is(tok, klen, "slx_pid")) {
      if ((seen & HANG_SEEN_SLX_PID) || !hang_number(val, vlen, &num) || num <= 0 || num > INT_MAX)
        return 0;
      out->slx_pid = (int)num;
      seen |= HANG_SEEN_SLX_PID;
    } else if (hang_key_is(tok, klen, "slx_comm")) {
      if ((seen & HANG_SEEN_SLX_COMM) || vlen == 0 || vlen >= SR_PROC_COMM_MAX) return 0;
      memcpy(out->slx_comm, val, vlen);
      out->slx_comm[vlen] = '\0';
      seen |= HANG_SEEN_SLX_COMM;
    } else if (hang_key_is(tok, klen, "slx_start_sec")) {
      if ((seen & HANG_SEEN_SLX_SEC) || !hang_number(val, vlen, &num)) return 0;
      out->slx_start_sec = num;
      seen |= HANG_SEEN_SLX_SEC;
    } else if (hang_key_is(tok, klen, "slx_start_usec")) {
      if ((seen & HANG_SEEN_SLX_USEC) || !hang_number(val, vlen, &num) || num >= 1000000) return 0;
      out->slx_start_usec = num;
      seen |= HANG_SEEN_SLX_USEC;
    }
    /* any other key (reason=...) is ignored */
  }
  return seen == HANG_SEEN_ALL;
}

/* The slx identity a parsed report names, for an exact comparison with the
 * identity this launcher bound (sr_proc_identity_equal). */
static inline void hang_slx_identity(const struct hang_fields* f, sr_proc_identity_t* id) {
  sr_proc_identity_clear(id);
  id->pid = f->slx_pid;
  memcpy(id->comm, f->slx_comm, sizeof id->comm);
  id->start_sec = f->slx_start_sec;
  id->start_usec = f->slx_start_usec;
  id->valid = 1;
}
