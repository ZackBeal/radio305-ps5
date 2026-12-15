// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once

/* Shared, pure stop-intent parsing/matching for the C launcher
 * (tools/sr-launch/launch.c) and the C++ radio core (src/shutdown_deadline.*).
 * Header-only and allocation-free so both can use it without a new TU in the
 * launcher's single-file build.
 *
 * File grammar (both the radio PID file and the stop-intent file):
 *   <decimal pid> SP <32 lowercase hex chars> [LF]
 * The PID file keeps the decimal PID first so existing fscanf("%d") readers
 * keep working; the token is a per-run random value (src/shutdown_deadline.cpp).
 * Parsing is strict: no leading zeros/signs/spaces, no extra fields, no CR,
 * at most one trailing LF, token never all-zero (the generator never emits it).
 */
#include <stddef.h>
#include <string.h>

#define SR_STOP_INTENT_TOKEN_HEX_LEN 32
#define SR_STOP_INTENT_TEXT_MAX 48 /* "2147483647" + SP + 32 hex + LF + NUL fits */

typedef struct sr_stop_intent {
  int pid;
  char token[SR_STOP_INTENT_TOKEN_HEX_LEN + 1];
} sr_stop_intent_t;

static inline int sr_stop_intent_token_valid(const char* token) {
  int nonzero = 0;
  if (!token) return 0;
  for (int i = 0; i < SR_STOP_INTENT_TOKEN_HEX_LEN; ++i) {
    const char c = token[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
    if (c != '0') nonzero = 1;
  }
  return token[SR_STOP_INTENT_TOKEN_HEX_LEN] == '\0' && nonzero;
}

static inline int sr_stop_intent_parse(const char* text, size_t len, sr_stop_intent_t* out) {
  size_t n = len;
  size_t i = 0;
  long long pid = 0;
  if (!text || !out) return 0;
  if (n > 0 && text[n - 1] == '\n') --n; /* one optional trailing LF */
  if (n == 0 || text[i] < '0' || text[i] > '9' || text[i] == '0') return 0; /* no leading zero */
  while (i < n && text[i] >= '0' && text[i] <= '9') {
    if (pid > (2147483647LL - (text[i] - '0')) / 10) return 0;
    pid = pid * 10 + (text[i] - '0');
    ++i;
  }
  if (pid <= 0) return 0;
  if (i >= n || text[i] != ' ') return 0;
  ++i;
  if (n - i != SR_STOP_INTENT_TOKEN_HEX_LEN) return 0;
  memcpy(out->token, text + i, SR_STOP_INTENT_TOKEN_HEX_LEN);
  out->token[SR_STOP_INTENT_TOKEN_HEX_LEN] = '\0';
  if (!sr_stop_intent_token_valid(out->token)) return 0;
  out->pid = (int)pid;
  return 1;
}

/* Writes "<pid> <token>\n" (incl. NUL). Returns the byte count excluding the
 * NUL, or -1 on an invalid pid/token or a too-small buffer. */
static inline int sr_stop_intent_format(char* buf, size_t buf_len, int pid, const char* token) {
  char rev[16];
  int nd = 0;
  int v = pid;
  size_t need;
  size_t o = 0;
  if (!buf || pid <= 0 || !sr_stop_intent_token_valid(token)) return -1;
  while (v > 0) {
    rev[nd++] = (char)('0' + v % 10);
    v /= 10;
  }
  need = (size_t)nd + 1 + SR_STOP_INTENT_TOKEN_HEX_LEN + 1;
  if (buf_len < need + 1) return -1;
  while (nd > 0) buf[o++] = rev[--nd];
  buf[o++] = ' ';
  memcpy(buf + o, token, SR_STOP_INTENT_TOKEN_HEX_LEN);
  o += SR_STOP_INTENT_TOKEN_HEX_LEN;
  buf[o++] = '\n';
  buf[o] = '\0';
  return (int)o;
}

static inline int sr_stop_intent_matches(const sr_stop_intent_t* a, const sr_stop_intent_t* b) {
  return a && b && a->pid == b->pid && strcmp(a->token, b->token) == 0;
}

/* Deliberate-stop decision shared by the launcher and the tests: both files
 * parse strictly and agree on pid AND token. Anything else (missing/malformed
 * files, a stale intent from an earlier run, an old PID-only file) is not a
 * deliberate stop. The caller must still confirm the process is gone first. */
static inline int sr_stop_intent_is_deliberate(const char* pid_text, size_t pid_len,
                                               const char* intent_text, size_t intent_len) {
  sr_stop_intent_t from_pid;
  sr_stop_intent_t from_intent;
  if (!sr_stop_intent_parse(pid_text, pid_len, &from_pid)) return 0;
  if (!sr_stop_intent_parse(intent_text, intent_len, &from_intent)) return 0;
  return sr_stop_intent_matches(&from_pid, &from_intent);
}
