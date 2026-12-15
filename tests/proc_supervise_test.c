// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
/* Pure host tests for the launcher's tri-state process status and bound
 * identity matching (tools/sr-launch/proc_supervise.h). No sysctl, no
 * signals: the query outcomes are fed to the classifier directly. */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "proc_supervise.h"

static int failures;

#define CHECK(cond)                                                                 \
  do {                                                                              \
    if (!(cond)) {                                                                  \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
      ++failures;                                                                   \
    }                                                                               \
  } while (0)

static sr_proc_identity_t mk(int pid, const char* comm, long long sec, long long usec, int valid) {
  sr_proc_identity_t id;
  memset(&id, 0, sizeof id);
  id.pid = pid;
  snprintf(id.comm, sizeof id.comm, "%s", comm ? comm : "");
  id.start_sec = sec;
  id.start_usec = usec;
  id.valid = valid;
  return id;
}

int main(void) {
  /* Classification: a failed query is not an exit. */
  CHECK(sr_proc_classify(0, 0, 0, 0, 0, 1, ESRCH) == SR_PROC_UNKNOWN);
  CHECK(sr_proc_classify(-3, 0, 0, 0, 0, 1, ESRCH) == SR_PROC_UNKNOWN);
  CHECK(sr_proc_classify(42, 0, 0, 0, 0, 1, EINVAL) == SR_PROC_GONE);
  CHECK(sr_proc_classify(42, 0, 0, 128, 1, 1, EINVAL) == SR_PROC_PRESENT);
  CHECK(sr_proc_classify(42, 0, 0, 128, 0, 1, EINVAL) == SR_PROC_UNKNOWN); /* wrong/truncated record */
  CHECK(sr_proc_classify(42, 1, ESRCH, 0, 0, 1, EINVAL) == SR_PROC_GONE);
  CHECK(sr_proc_classify(42, 1, ENOENT, 0, 0, 1, EINVAL) == SR_PROC_GONE);
  CHECK(sr_proc_classify(42, 1, EINVAL, 0, 0, 0, 0) == SR_PROC_PRESENT); /* kill(pid,0) ok */
  CHECK(sr_proc_classify(42, 1, ENOMEM, 0, 0, 1, EPERM) == SR_PROC_PRESENT);
  CHECK(sr_proc_classify(42, 1, EINVAL, 0, 0, 1, ESRCH) == SR_PROC_GONE);
  CHECK(sr_proc_classify(42, 1, EINVAL, 0, 0, 1, EINVAL) == SR_PROC_UNKNOWN);

  /* Identity: pid + comm + full start sec/usec, both observed. */
  const sr_proc_identity_t a = mk(42, "payload.elf", 100, 200, 1);
  const sr_proc_identity_t diff_usec = mk(42, "payload.elf", 100, 201, 1);
  const sr_proc_identity_t diff_sec = mk(42, "payload.elf", 101, 200, 1);
  const sr_proc_identity_t diff_pid = mk(43, "payload.elf", 100, 200, 1);
  const sr_proc_identity_t diff_comm = mk(42, "other", 100, 200, 1);
  const sr_proc_identity_t unobserved = mk(42, "payload.elf", 100, 200, 0);
  const sr_proc_identity_t empty_comm = mk(42, "", 100, 200, 1);
  const sr_proc_identity_t zeroed = mk(0, "", 0, 0, 0);
  CHECK(sr_proc_identity_equal(&a, &a));
  CHECK(!sr_proc_identity_equal(&a, &zeroed));
  CHECK(!sr_proc_identity_equal(&a, &diff_usec));
  CHECK(!sr_proc_identity_equal(&a, &diff_sec));
  CHECK(!sr_proc_identity_equal(&a, &diff_pid));
  CHECK(!sr_proc_identity_equal(&a, &diff_comm));
  CHECK(!sr_proc_identity_equal(&a, &unobserved));
  CHECK(!sr_proc_identity_equal(&a, &empty_comm));
  CHECK(!sr_proc_identity_equal(NULL, &a) && !sr_proc_identity_equal(&a, NULL));

  /* Signalling: only an exact bound match, positively present, never the game. */
  CHECK(sr_proc_may_signal(&a, SR_PROC_PRESENT, &a));
  CHECK(!sr_proc_may_signal(&a, SR_PROC_UNKNOWN, &a));
  CHECK(!sr_proc_may_signal(&a, SR_PROC_GONE, &a));
  CHECK(!sr_proc_may_signal(&a, SR_PROC_PRESENT, &diff_usec));
  CHECK(!sr_proc_may_signal(NULL, SR_PROC_PRESENT, &a));
  CHECK(!sr_proc_may_signal(&diff_comm, SR_PROC_PRESENT, &diff_comm)); /* only payload.elf may be signalled */
  const sr_proc_identity_t game = mk(7, "eboot.bin", 1, 2, 1);
  CHECK(!sr_proc_may_signal(&game, SR_PROC_PRESENT, &game));

  /* Replacement starts and confirmed exits fail closed on UNKNOWN. */
  CHECK(sr_proc_may_start_replacement(SR_PROC_UNKNOWN, 0, 0)); /* no PID file names a process */
  CHECK(sr_proc_may_start_replacement(SR_PROC_GONE, 1, 0));
  CHECK(sr_proc_may_start_replacement(SR_PROC_PRESENT, 1, 1)); /* PID now the game's */
  CHECK(!sr_proc_may_start_replacement(SR_PROC_PRESENT, 1, 0));
  CHECK(!sr_proc_may_start_replacement(SR_PROC_UNKNOWN, 1, 0));
  CHECK(!sr_proc_may_start_replacement(SR_PROC_UNKNOWN, 1, 1));

  CHECK(sr_proc_confirmed_component_gone(SR_PROC_GONE, 1, 0));
  CHECK(sr_proc_confirmed_component_gone(SR_PROC_PRESENT, 1, 1));
  CHECK(!sr_proc_confirmed_component_gone(SR_PROC_PRESENT, 1, 0));
  CHECK(!sr_proc_confirmed_component_gone(SR_PROC_UNKNOWN, 1, 0));
  CHECK(!sr_proc_confirmed_component_gone(SR_PROC_GONE, 0, 0)); /* deliberate needs the retained file */

  CHECK(sr_proc_identity_present(SR_PROC_PRESENT, &a));
  CHECK(!sr_proc_identity_present(SR_PROC_PRESENT, &unobserved));
  CHECK(!sr_proc_identity_present(SR_PROC_GONE, &a));
  CHECK(sr_proc_is_game_comm("eboot.bin") && !sr_proc_is_game_comm("payload.elf") &&
        !sr_proc_is_game_comm(NULL));
  CHECK(sr_proc_is_payload_comm("payload.elf") && !sr_proc_is_payload_comm("eboot.bin") &&
        !sr_proc_is_payload_comm(NULL));

  if (failures) printf("%d proc_supervise failure(s)\n", failures);
  return failures != 0;
}
