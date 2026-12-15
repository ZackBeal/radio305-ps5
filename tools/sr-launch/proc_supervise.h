// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once

/* Pure, allocation-free process-status decisions for tools/sr-launch/launch.c.
 * Kept in a header so the launcher stays a single TU and the host tests can
 * exercise the classification/matching logic without sysctl or PS5 symbols.
 *
 * A PID number alone never identifies a process: PIDs are reused. A bound
 * identity is pid + comm + full start time (sec and usec), captured when a
 * component's startup was positively observed (the launcher sent it and then
 * saw its PID file appear). Signalling requires a fresh query to match that
 * bound identity exactly. Anything unknown fails closed (no signal, no
 * deliberate-stop cleanup, no replacement start).
 *
 * Residual limitation (unavoidable on POSIX without pidfd-like handles,
 * which the target does not provide): between the final identity recheck
 * and kill() the process could still exit and its PID be reused; kill()
 * targets the PID number. The recheck immediately before kill() makes that
 * window as small as this API allows, but it cannot be eliminated. */
#include <errno.h>
#include <stddef.h>
#include <string.h>

#define SR_PROC_COMM_MAX 64

typedef struct sr_proc_identity {
  int pid;
  char comm[SR_PROC_COMM_MAX];
  long long start_sec;  /* process start, tv_sec */
  long long start_usec; /* process start, tv_usec */
  int valid;            /* fields above were positively observed */
} sr_proc_identity_t;

typedef enum sr_proc_status {
  SR_PROC_GONE = 0,    /* positively confirmed: no process has this PID */
  SR_PROC_PRESENT = 1, /* a process has this PID (identity may be unobserved) */
  SR_PROC_UNKNOWN = 2  /* cannot tell: query failed, truncated, or bad PID */
} sr_proc_status_t;

static inline void sr_proc_identity_clear(sr_proc_identity_t* id) {
  if (id) memset(id, 0, sizeof *id);
}

static inline int sr_proc_is_game_comm(const char* comm) {
  return comm && strcmp(comm, "eboot.bin") == 0;
}

/* Both components run as elfldr payloads, whose process name is
 * "payload.elf". Only such an identity can be bound at startup or signalled;
 * any other comm is treated as a possibly reused PID and left alone. */
static inline int sr_proc_is_payload_comm(const char* comm) {
  return comm && strcmp(comm, "payload.elf") == 0;
}

/* Classify one KERN_PROC_PID sysctl query (plus a kill(pid,0) fallback used
 * only when sysctl fails for a reason other than "no such process").
 * Missing process and query failure are deliberately different outcomes:
 * len==0 on success (or ESRCH/ENOENT) is positive evidence of exit, while
 * other sysctl errors are UNKNOWN unless kill() positively answers. */
static inline sr_proc_status_t sr_proc_classify(int pid, int sysctl_failed, int sysctl_errno,
                                                size_t len, int pid_matches, int kill_failed,
                                                int kill_errno) {
  if (pid <= 0) return SR_PROC_UNKNOWN;
  if (!sysctl_failed) {
    if (len == 0) return SR_PROC_GONE;
    return pid_matches ? SR_PROC_PRESENT : SR_PROC_UNKNOWN;
  }
  if (sysctl_errno == ESRCH || sysctl_errno == ENOENT) return SR_PROC_GONE;
  if (!kill_failed) return SR_PROC_PRESENT;
  if (kill_errno == EPERM) return SR_PROC_PRESENT;
  if (kill_errno == ESRCH || kill_errno == ENOENT) return SR_PROC_GONE;
  return SR_PROC_UNKNOWN;
}

static inline int sr_proc_identity_present(sr_proc_status_t status,
                                           const sr_proc_identity_t* id) {
  return status == SR_PROC_PRESENT && id && id->valid;
}

static inline int sr_proc_identity_equal(const sr_proc_identity_t* a,
                                         const sr_proc_identity_t* b) {
  return a && b && a->valid && b->valid && a->pid > 0 && a->pid == b->pid && a->comm[0] &&
         strcmp(a->comm, b->comm) == 0 && a->start_sec == b->start_sec &&
         a->start_usec == b->start_usec;
}

/* The only licence to signal: a trustworthy bound identity, a positively
 * identified current process, and an exact match (PID reuse changes at
 * least the start time, usually the comm too). Only a payload may be
 * signalled; the game never is. */
static inline int sr_proc_may_signal(const sr_proc_identity_t* bound, sr_proc_status_t status,
                                     const sr_proc_identity_t* current) {
  return bound && current && status == SR_PROC_PRESENT &&
         sr_proc_identity_equal(bound, current) && sr_proc_is_payload_comm(bound->comm);
}

/* May a replacement be started for a PID file that names `status`? Only when
 * there is no named process (no file), the named PID is positively gone, or
 * the named PID is now positively the game (so the component that owned the
 * PID file is gone). A present component or an unknown status blocks a
 * second copy. */
static inline int sr_proc_may_start_replacement(sr_proc_status_t status, int has_named_file,
                                                int named_is_game) {
  if (!has_named_file) return 1;
  if (status == SR_PROC_GONE) return 1;
  if (status == SR_PROC_PRESENT && named_is_game) return 1;
  return 0;
}

/* Positively confirmed that the component a PID file named has exited:
 * the PID is gone, or it now belongs to the game process. UNKNOWN and
 * present-but-unidentified never qualify, so deliberate-stop cleanup and
 * crash restart both wait. */
static inline int sr_proc_confirmed_component_gone(sr_proc_status_t status, int has_named_file,
                                                   int named_is_game) {
  return has_named_file &&
         (status == SR_PROC_GONE || (status == SR_PROC_PRESENT && named_is_game));
}
