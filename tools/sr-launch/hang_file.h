// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once

/* Pure parsers for the stall report /data/soloist/hang and the planned
 * recycle marker /data/soloist/shadow-full that radio305-core and slx write.
 * Header-only, like proc_supervise.h, so the host test runs them without the
 * PS5 process APIs.
 *
 * Both files are whitespace-separated key=value tokens in any order. They
 * fail closed: a missing, duplicated, malformed or out-of-range value rejects
 * the whole file.
 *
 * /data/soloist/hang required keys, each exactly once: writer=radio305-core,
 * pid, slx_pid, slx_comm, slx_start_sec, slx_start_usec. Optional keys (each
 * at most once, non-empty, below 64 bytes): hang_id, reason. Other keys are
 * ignored.
 *
 * /data/soloist/shadow-full required key, exactly once: pid. Optional keys
 * (each at most once): table, live, slots (or the older combined
 * fill=<live>/<slots> form), reason=shadow-near-full (when present must
 * match), and the slx_start_sec/slx_start_usec pair (both or neither; the
 * pair sets has_start). Other keys are ignored. */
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
  char hang_id[64];                /* hang_id=<id>, empty when absent */
  char reason[64];                 /* reason=<rsn>, empty when absent */
};

#define HANG_SEEN_WRITER 1u
#define HANG_SEEN_WRITER_PID 2u
#define HANG_SEEN_SLX_PID 4u
#define HANG_SEEN_SLX_COMM 8u
#define HANG_SEEN_SLX_SEC 16u
#define HANG_SEEN_SLX_USEC 32u
#define HANG_SEEN_HANG_ID 64u
#define HANG_SEEN_REASON 128u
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
    } else if (hang_key_is(tok, klen, "hang_id")) {
      if ((seen & HANG_SEEN_HANG_ID) || vlen == 0 || vlen >= sizeof out->hang_id) return 0;
      memcpy(out->hang_id, val, vlen);
      out->hang_id[vlen] = '\0';
      seen |= HANG_SEEN_HANG_ID;
    } else if (hang_key_is(tok, klen, "reason")) {
      if ((seen & HANG_SEEN_REASON) || vlen == 0 || vlen >= sizeof out->reason) return 0;
      memcpy(out->reason, val, vlen);
      out->reason[vlen] = '\0';
      seen |= HANG_SEEN_REASON;
    }
    /* any other key is ignored */
  }
  return (seen & HANG_SEEN_ALL) == HANG_SEEN_ALL;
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

struct recycle_fields {
  int slx_pid;              /* pid=<P> (the exiting slx's pid) */
  long long slx_start_sec;  /* slx_start_sec=<S>, valid when has_start */
  long long slx_start_usec; /* slx_start_usec=<U>, below 1000000 when has_start */
  int has_start;            /* both start fields were present at most once */
  char table[32];           /* table=<name>, NUL-terminated */
  unsigned live;            /* fill=<live>/<slots>: live slots */
  unsigned slots;           /* fill=<live>/<slots>: table size */
};

#define RECYCLE_SEEN_PID 1u
#define RECYCLE_SEEN_TABLE 2u
#define RECYCLE_SEEN_LIVE 4u
#define RECYCLE_SEEN_SLOTS 8u
#define RECYCLE_SEEN_FILL 16u
#define RECYCLE_SEEN_REASON 32u
#define RECYCLE_SEEN_START_SEC 64u
#define RECYCLE_SEEN_START_USEC 128u

/* Decimal digits only into an unsigned, bounded by UINT_MAX. */
static inline int hang_uint(const char* v, size_t n, unsigned* out) {
  long long x = 0;
  if (!hang_number(v, n, &x) || x > (long long)UINT_MAX) return 0;
  *out = (unsigned)x;
  return 1;
}

/* Parse the planned shadow-table recycle marker /data/soloist/shadow-full.
 * 1 when every required key is present exactly once and well formed, else 0
 * (and *out is then unusable). buf must be NUL-terminated. */
static inline int parse_recycle_fields(const char* buf, struct recycle_fields* out) {
  unsigned seen = 0;
  long long num = 0;
  unsigned u1 = 0, u2 = 0;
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
    if (!eq || eq == tok) return 0;
    const size_t klen = (size_t)(eq - tok);
    const char* val = eq + 1;
    const size_t vlen = tlen - klen - 1;
    if (hang_key_is(tok, klen, "pid")) {
      if ((seen & RECYCLE_SEEN_PID) || !hang_number(val, vlen, &num) || num <= 0 || num > INT_MAX)
        return 0;
      out->slx_pid = (int)num;
      seen |= RECYCLE_SEEN_PID;
    } else if (hang_key_is(tok, klen, "table")) {
      if ((seen & RECYCLE_SEEN_TABLE) || vlen == 0 || vlen >= sizeof out->table) return 0;
      memcpy(out->table, val, vlen);
      out->table[vlen] = '\0';
      seen |= RECYCLE_SEEN_TABLE;
    } else if (hang_key_is(tok, klen, "live")) {
      if ((seen & (RECYCLE_SEEN_LIVE | RECYCLE_SEEN_FILL)) || !hang_uint(val, vlen, &u1)) return 0;
      out->live = u1;
      seen |= RECYCLE_SEEN_LIVE;
    } else if (hang_key_is(tok, klen, "slots")) {
      if ((seen & (RECYCLE_SEEN_SLOTS | RECYCLE_SEEN_FILL)) || !hang_uint(val, vlen, &u2)) return 0;
      out->slots = u2;
      seen |= RECYCLE_SEEN_SLOTS;
    } else if (hang_key_is(tok, klen, "fill")) {
      if (seen & (RECYCLE_SEEN_FILL | RECYCLE_SEEN_LIVE | RECYCLE_SEEN_SLOTS)) return 0;
      const char* slash = memchr(val, '/', vlen);
      if (!slash) return 0;
      const size_t llen = (size_t)(slash - val);
      const size_t slen = vlen - llen - 1;
      if (!hang_uint(val, llen, &u1) || !hang_uint(slash + 1, slen, &u2) || u2 == 0 || u1 > u2)
        return 0;
      out->live = u1;
      out->slots = u2;
      seen |= RECYCLE_SEEN_FILL;
    } else if (hang_key_is(tok, klen, "reason")) {
      if ((seen & RECYCLE_SEEN_REASON) || vlen != 16 || memcmp(val, "shadow-near-full", 16) != 0)
        return 0;
      seen |= RECYCLE_SEEN_REASON;
    } else if (hang_key_is(tok, klen, "slx_start_sec")) {
      if ((seen & RECYCLE_SEEN_START_SEC) || !hang_number(val, vlen, &num)) return 0;
      out->slx_start_sec = num;
      seen |= RECYCLE_SEEN_START_SEC;
    } else if (hang_key_is(tok, klen, "slx_start_usec")) {
      if ((seen & RECYCLE_SEEN_START_USEC) || !hang_number(val, vlen, &num) || num >= 1000000)
        return 0;
      out->slx_start_usec = num;
      seen |= RECYCLE_SEEN_START_USEC;
    }
    /* any other key is ignored */
  }
  const unsigned start_bits = seen & (RECYCLE_SEEN_START_SEC | RECYCLE_SEEN_START_USEC);
  if (start_bits != 0 && start_bits != (RECYCLE_SEEN_START_SEC | RECYCLE_SEEN_START_USEC)) return 0;
  if ((seen & RECYCLE_SEEN_SLOTS) &&
      (out->slots == 0 || ((seen & RECYCLE_SEEN_LIVE) && out->live > out->slots)))
    return 0;
  out->has_start = start_bits != 0;
  return (seen & RECYCLE_SEEN_PID) != 0;
}
