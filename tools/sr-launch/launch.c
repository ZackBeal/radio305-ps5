// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// radio305.elf: start the Radio 305 stack in order and keep it running.
//
// The two payloads are embedded (blobs.S: dist/radio305-core.elf and
// dist/soloist-ps5/slx.elf), so this one file is all a user sends. A file at
//   /data/radio305/launcher/payloads/radio305-core.elf  or  /data/radio305/launcher/payloads/slx.elf
// overrides the embedded copy (developer override, logged at each send).
//
// 1. radio305-core.elf, unless its PID file names a live process; wait for the file.
// 2. slx.elf, the same way (/data/soloist/slx.pid).
// 3. Watch: a PID file whose process is gone means a crash -> restart it, with
//    backoff. No PID file means it was stopped on purpose (quit file): leave it.
//    The radio core also publishes /data/radio305/stop-intent (pid + per-run
//    token, the same token its PID file carries) before its bounded shutdown;
//    a retained PID file matching it once the process is confirmed gone is a
//    deliberate stop (deadline exit), never a crash: files are removed and it
//    is not restarted. An older launcher ignores the intent file and may
//    restart the radio once after such a timeout (known limitation).
//    A live process whose progress heartbeat file stops advancing is wedged:
//    hard-kill and restart it the same way (components without a heartbeat file
//    are treated as not having one and still only pid-checked).
//    slx publishes its bound identity to /data/soloist/slx.id (SoloistLink reads
//    it). A stall report /data/soloist/hang from radio305-core names the writer
//    and the slx; sr-launch SIGKILLs that slx only when both still match the
//    identities it bound, and fails closed (set aside, no kill) on any mismatch.
// Touch /data/radio305/launcher/quit to stop the watchdog (the payloads keep running).
// Log: /data/radio305/launcher/launch.log
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#ifndef SR_LAUNCH_TEST
#include <sys/sysctl.h>
#endif
#include <sys/time.h>
#include <sys/types.h>
#ifndef SR_LAUNCH_TEST
#include <sys/user.h>
#endif
#include <time.h>
#include <unistd.h>

#include "../../src/stop_intent.h" /* shared strict pid+token parsing (header-only) */
#include "atomic_write.h" /* sr_launch_atomic_write: bounded 0600 atomic publish */
#include "hang_file.h" /* pure slx hang-report parser (header-only) */
#include "proc_supervise.h" /* pure tri-state process status + identity matching */

#define DIR "/data/radio305/launcher"
#define OLD_DIR "/data/spotify-radio"
#define WATCHDOG_PID DIR "/pid"
#define MAX_RESTARTS 8
#define SEND_TIMEOUT_SEC 10 /* a reader that accepts then stalls must not block the launcher */
#define LOG_CAP (256 * 1024) /* launch.log cap: rotated to launch.log.1 (one old copy) */
#define SLX_ID_PATH "/data/soloist/slx.id" /* bound slx identity, published for SoloistLink */
#ifndef HANG_PATH
#define HANG_PATH "/data/soloist/hang" /* stall report written by radio305-core's SoloistLink */
#endif
#ifndef HANG_LAST
#define HANG_LAST "/data/soloist/hang.last" /* the last report acted on, kept as evidence */
#endif
#ifndef HANG_CLAIM_PATH
#define HANG_CLAIM_PATH "/data/soloist/hang.claiming" /* atomic claim of the current report */
#endif
#ifndef SHADOW_FULL_PATH
#define SHADOW_FULL_PATH "/data/soloist/shadow-full" /* planned recycle marker written by slx */
#endif
#define HANG_BUF 512 /* a valid report is ~150 bytes; a larger file is refused */
#define HANG_WINDOW_S 600 /* rolling hang-kill budget window (monotonic seconds) */
#define HANG_MAX_IN_WINDOW 5 /* slx kills allowed inside any rolling window */
#define MAX_CONSEC_HANGS 8 /* consecutive hangs before hang supervision degrades */
#define STABLE_S 600 /* healthy running time that resets streaks and budgets */
#define SHADOW_FULL_BUF 256 /* a valid recycle marker is ~120 bytes */
#define RECYCLE_WINDOW_S 3600 /* rolling recycle-budget window (monotonic seconds) */
#define MAX_RECYCLES_WINDOW 4 /* planned recycles allowed per RECYCLE_WINDOW_S */
#define HEARTBEAT_GRACE_S 30 /* startup grace before heartbeat staleness applies */
#define HEARTBEAT_STALE_S 30 /* heartbeat mtime must change within this many seconds */
#define WATCH_INTERVAL_S 5 /* watch loop sleep, seconds */
#define REST_RESUME_JUMP_S 15 /* one-tick monotonic delta above this is a resume */
#define REST_RESUME_GRACE_S 60 /* set aside hang reports for this long after a resume */
#ifndef SR_VERSION
#define SR_VERSION "unknown"
#endif
/* Embedded blobs (tools/sr-launch/blobs.S). */
extern const unsigned char sr_blob_radio_start[], sr_blob_radio_end[];
extern const unsigned char sr_blob_slx_start[], sr_blob_slx_end[];
extern const unsigned char sr_blob_config_start[], sr_blob_config_end[];
extern const unsigned char sr_blob_slxconf_start[], sr_blob_slxconf_end[];
extern const unsigned char sr_blob_ca_start[], sr_blob_ca_end[];

#ifndef SR_LAUNCH_TEST
typedef struct {
  char unused[45];
  char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t*, size_t, int);

static void notify(const char* msg) {
  notify_request_t req;
  memset(&req, 0, sizeof req);
  snprintf(req.message, sizeof req.message, "%s", msg);
  sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}
#else
static int g_notify_count;
static char g_notify_last[160];
static void notify(const char* msg) {
  ++g_notify_count;
  snprintf(g_notify_last, sizeof g_notify_last, "%s", msg);
}
#endif

/* Monotonic clock (CLOCK_MONOTONIC seconds) for every policy interval:
 * backoff, stability, startup grace, heartbeat staleness, hang/recycle budgets
 * and cooldowns. Wall-clock jumps never affect these decisions. */
#ifndef SR_MONO_NOW
static int64_t mono_now(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (int64_t)ts.tv_sec;
}
#endif

static FILE* g_log;
static void L(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char b[512];
  vsnprintf(b, sizeof b, fmt, ap);
  va_end(ap);
  const time_t t = time(0);
  char ts[32];
  struct tm* tmv = localtime(&t);
  if (tmv) strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", tmv);
  else snprintf(ts, sizeof ts, "1970-01-01 00:00:00");
  printf("[sr-launch] %s\n", b);
  if (g_log) fprintf(g_log, "%s %s\n", ts, b), fflush(g_log);
}

/* ---- process status (step by ki_structsize: the PS5's record is larger than the SDK's) ---- */
/* Tri-state query for one PID: GONE only on positive evidence (sysctl
 * success with no record, ESRCH/ENOENT from sysctl or kill), PRESENT when a
 * process is positively there (identified when the record is complete and
 * names this PID, otherwise present-but-unidentified), UNKNOWN on any other
 * failure. Never collapse UNKNOWN into GONE: callers must wait, not clean
 * up, restart, or signal on an unknown answer. */
static sr_proc_status_t proc_query(pid_t pid, sr_proc_identity_t* id) {
  sr_proc_identity_clear(id);
  if (pid <= 0) return SR_PROC_UNKNOWN;
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
  struct kinfo_proc kp[2];
  size_t len = sizeof kp;
  memset(kp, 0, sizeof kp);
  const int sysctl_failed = sysctl(mib, 4, kp, &len, 0, 0) != 0;
  const int sysctl_errno = sysctl_failed ? errno : 0;
  const int record_ok = !sysctl_failed && len >= sizeof kp[0];
  const int pid_matches = record_ok && kp[0].ki_pid == pid;
  int kill_failed = 1;
  int kill_errno = EINVAL;
  if (sysctl_failed && sysctl_errno != ESRCH && sysctl_errno != ENOENT) {
    if (kill(pid, 0) == 0) {
      kill_failed = 0;
      kill_errno = 0;
    } else {
      kill_errno = errno;
    }
  }
  const sr_proc_status_t status =
      sr_proc_classify((int)pid, sysctl_failed, sysctl_errno, len, pid_matches, kill_failed, kill_errno);
  if (status == SR_PROC_PRESENT && pid_matches && id) {
    char comm[SR_PROC_COMM_MAX];
    snprintf(comm, sizeof comm, "%s", kp[0].ki_comm);
    if (comm[0] != '\0') {
      id->pid = (int)pid;
      snprintf(id->comm, sizeof id->comm, "%s", comm);
      id->start_sec = (long long)kp[0].ki_start.tv_sec;
      id->start_usec = (long long)kp[0].ki_start.tv_usec;
      id->valid = 1;
    }
  }
  return status;
}
/* Control files must never block the watchdog: O_NONBLOCK stops a FIFO from
 * hanging the open/read, O_NOFOLLOW refuses a symlink, and fstat rejects
 * anything that is not a plain regular file. */
static int open_control_file(const char* path) {
  const int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return -1;
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    close(fd);
    errno = EINVAL;
    return -1;
  }
  return fd;
}

static pid_t read_pid(const char* path) {
  const int fd = open_control_file(path);
  if (fd < 0) return -1;
  char buf[64];
  const ssize_t n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (n <= 0) return -1;
  buf[n] = '\0';
  int p = -1;
  if (sscanf(buf, "%d", &p) != 1) p = -1;
  return p;
}
#ifndef SR_LAUNCH_TEST
/* Status of the PID a file names. No file (ENOENT) is SR_PROC_GONE with
 * has_file=0; a stat error other than ENOENT is UNKNOWN with has_file=1 so
 * callers fail closed instead of mistaking it for "no file". */
static sr_proc_status_t named_status(const char* path, pid_t* pid_out, int* has_file,
                                     sr_proc_identity_t* id) {
  sr_proc_identity_clear(id);
  struct stat st;
  if (stat(path, &st) != 0) {
    if (pid_out) *pid_out = -1;
    if (errno == ENOENT) {
      if (has_file) *has_file = 0;
      return SR_PROC_GONE;
    }
    if (has_file) *has_file = 1;
    return SR_PROC_UNKNOWN;
  }
  if (has_file) *has_file = 1;
  const pid_t pid = read_pid(path);
  if (pid_out) *pid_out = pid;
  return proc_query(pid, id);
}

static int named_is_game(sr_proc_status_t status, const sr_proc_identity_t* id) {
  return sr_proc_identity_present(status, id) && sr_proc_is_game_comm(id->comm);
}

/* Identified, still one of our payloads (not the game): the positive
 * "a component may be running" answer. Anything else is handled by the
 * caller's GONE/game/UNKNOWN branches, never by assuming it is dead. */
static int named_component_present(sr_proc_status_t status, const sr_proc_identity_t* id) {
  return sr_proc_identity_present(status, id) && !sr_proc_is_game_comm(id->comm);
}

/* A named PID that is present (identified or not) or unknown: a second
 * copy must not be started while this holds. */
static int pidfile_may_be_running(const char* path) {
  int has_file = 0;
  sr_proc_identity_t id;
  const sr_proc_status_t status = named_status(path, NULL, &has_file, &id);
  return has_file && !sr_proc_may_start_replacement(status, has_file, named_is_game(status, &id));
}

static pid_t running_watchdog(void) {
  int has_file = 0;
  pid_t pid = -1;
  sr_proc_identity_t id;
  const sr_proc_status_t status = named_status(WATCHDOG_PID, &pid, &has_file, &id);
  if (!has_file || pid <= 0 || pid == getpid() || status == SR_PROC_GONE) return -1;
  if (named_is_game(status, &id)) return -1; /* PID reused by the game */
  if (!sr_proc_identity_present(status, &id)) return pid; /* unknown: fail closed, assume a watchdog */
  sr_proc_identity_t self;
  if (!sr_proc_identity_present(proc_query(getpid(), &self), &self)) return pid; /* cannot disprove */
  return strcmp(id.comm, self.comm) == 0 ? pid : -1;
}

/* Keep the lock file in place so simultaneous sends always lock the same inode.
 * If the file system has no flock, carry on unlocked (the pid file still guards the watchdog). */
static int lock_startup(int fd) {
  static int warned;
  int rc;
  do { rc = flock(fd, LOCK_EX); } while (rc < 0 && errno == EINTR);
  if (rc < 0 && !warned) {
    warned = 1;
    L("cannot lock launcher (%s): continuing without the start lock", strerror(errno));
  }
  return 0;
}

static int write_watchdog_pid(void) {
  FILE* f = fopen(WATCHDOG_PID, "w");
  if (!f) return -1;
  const int ok = fprintf(f, "%d\n", (int)getpid()) > 0;
  return fclose(f) == 0 && ok ? 0 : -1;
}

/* Monotonic milliseconds since t0: the whole-send deadline clock. */
static long long ms_since(const struct timespec* t0) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (long long)(t.tv_sec - t0->tv_sec) * 1000LL + (t.tv_nsec - t0->tv_nsec) / 1000000LL;
}

/* Wait until fd is writable, bounded by the whole-send deadline t0 + limit_ms.
 * Each poll() uses only the remaining budget, including after EINTR, so an
 * interrupted wait cannot stretch past the deadline.
 * Returns 1 writable, 0 deadline expired, -1 poll error (errno set). */
static int wait_writable(int fd, const struct timespec* t0, long long limit_ms) {
  for (;;) {
    const long long used = ms_since(t0);
    if (used >= limit_ms) return 0;
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLOUT;
    pfd.revents = 0;
    const int pr = poll(&pfd, 1, (int)(limit_ms - used));
    if (pr > 0) return 1;
    if (pr == 0) return 0;
    if (errno != EINTR) return -1;
  }
}

static int send_buf(const char* label, const unsigned char* data, size_t n) {
  int s = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_port = htons(9021);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  const long long limit_ms = SEND_TIMEOUT_SEC * 1000LL;
  size_t off = 0;
  int connected = 0;
  int timed_out = 0;
  int send_errno = 0;
  struct timespec t0;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  if (s >= 0) {
    /* One deadline bounds connect, every write, and every wait for the peer:
     * a reader that accepts then stalls (or drains slowly across many small
     * writes) must not block the launcher, which holds the start lock. */
    const int fl = fcntl(s, F_GETFL, 0);
    if (fl < 0 || fcntl(s, F_SETFL, fl | O_NONBLOCK) != 0) {
      /* Fail closed: a blocking connect() would be unbounded. The close()
       * below still runs on this path. */
      L("send_buf: fcntl O_NONBLOCK failed: %s", strerror(errno));
    } else {
      /* Per-write fallback only; the deadline above is what bounds the send. */
      struct timeval tv;
      tv.tv_sec = SEND_TIMEOUT_SEC;
      tv.tv_usec = 0;
      if (setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) != 0)
        L("send_buf: cannot set a %d s send timeout: %s", SEND_TIMEOUT_SEC, strerror(errno));
      if (connect(s, (struct sockaddr*)&a, sizeof a) == 0) {
        connected = 1;
      } else if (errno == EINPROGRESS || errno == EALREADY || errno == EINTR) {
        const int wait_rc = wait_writable(s, &t0, limit_ms);
        if (wait_rc > 0) {
          int so_err = 0;
          socklen_t so_len = sizeof so_err;
          if (getsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &so_len) == 0 && so_err == 0) connected = 1;
        } else if (wait_rc == 0) {
          timed_out = 1;
        } else {
          send_errno = errno;
        }
      }
      while (connected && off < n) {
        if (ms_since(&t0) >= limit_ms) {
          timed_out = 1;
          break;
        }
        const ssize_t w = write(s, data + off, n - off);
        if (w > 0) {
          off += (size_t)w;
          continue;
        }
        if (w == 0) {
          send_errno = EPIPE;
          break;
        }
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
          send_errno = errno;
          break;
        }
        const int wait_rc = wait_writable(s, &t0, limit_ms);
        if (wait_rc > 0) continue;
        if (wait_rc == 0) timed_out = 1;
        else send_errno = errno;
        break;
      }
    }
  }
  const int rc = connected && off == n ? 0 : -1;
  if (s >= 0) {
    if (rc != 0) {
      /* A clean close would hand elfldr a valid-looking truncated ELF; an
       * RST makes the loader see the failure instead of hanging on it. */
      struct linger lg;
      lg.l_onoff = 1;
      lg.l_linger = 0;
      if (setsockopt(s, SOL_SOCKET, SO_LINGER, &lg, sizeof lg) != 0)
        L("send_buf: cannot set SO_LINGER: %s", strerror(errno));
    }
    close(s);
  }
  if (timed_out)
    L("send_buf: send timed out after %d s to 127.0.0.1:9021 (%zu of %zu bytes)", SEND_TIMEOUT_SEC, off, n);
  else if (send_errno)
    L("send_buf: send failed after %zu of %zu bytes: %s", off, n, strerror(send_errno));
  L("sent %s (%zu bytes): %s", label, n, rc ? "FAILED" : "ok");
  return rc;
}

static int send_file(const char* path) {
  FILE* f = fopen(path, "rb");
  if (!f) { L("missing %s", path); return -1; }
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  char* data = malloc(n > 0 ? (size_t)n : 1);
  if (!data || (n > 0 && fread(data, 1, (size_t)n, f) != (size_t)n)) { fclose(f); free(data); return -1; }
  fclose(f);
  const int rc = send_buf(path, (const unsigned char*)data, n > 0 ? (size_t)n : 0);
  free(data);
  return rc;
}

/* Write the embedded default only when the target does not exist yet. */
static void write_if_missing(const char* path, const unsigned char* data, size_t n) {
  if (access(path, F_OK) == 0) return;
  FILE* f = fopen(path, "wb");
  if (!f) { L("cannot write %s: %s", path, strerror(errno)); return; }
  const int ok = n == 0 || fwrite(data, 1, n, f) == n;
  if (fclose(f) != 0) { L("cannot write %s: %s", path, strerror(errno)); return; }
  if (ok) L("wrote %s (%zu bytes)", path, n);
  else L("cannot write %s: %s", path, strerror(errno));
}
#endif

#ifndef SR_LAUNCH_TEST
/* After the data-dir migration: the moved config.txt may still point at the old
 * music folder by its old path. Rewrite that one exact line in place. */
static int rewrite_radio_dir(void) {
  static const char* const path = "/data/radio305/config.txt";
  static const char old_line[] = "radio_dir=/data/spotify-radio/music";
  static const char new_line[] = "radio_dir=/data/radio305/music";
  FILE* f = fopen(path, "rb");
  if (!f) return 0;
  char buf[8192];
  const size_t n = fread(buf, 1, sizeof buf - 1, f);
  const int read_err = ferror(f);
  fclose(f);
  if (read_err || n >= sizeof buf - 1) return 0;
  buf[n] = '\0';
  char out[8192];
  size_t o = 0;
  int changed = 0;
  for (size_t i = 0; i < n;) {
    if ((i == 0 || buf[i - 1] == '\n') && n - i >= sizeof old_line - 1 &&
        memcmp(buf + i, old_line, sizeof old_line - 1) == 0 &&
        (i + sizeof old_line - 1 == n || buf[i + sizeof old_line - 1] == '\n' ||
         buf[i + sizeof old_line - 1] == '\r')) {
      memcpy(out + o, new_line, sizeof new_line - 1);
      o += sizeof new_line - 1;
      i += sizeof old_line - 1;
      changed = 1;
    } else {
      out[o++] = buf[i++];
    }
  }
  if (!changed) return 0;
  f = fopen(path, "wb");
  if (!f) return 0;
  const int ok = fwrite(out, 1, o, f) == o;
  if (fclose(f) != 0) return 0;
  return ok;
}
#endif

typedef struct {
  const char* name;
  const char* elf; /* developer-override path, if a file exists there */
  const char* pidfile;
  const char* heartbeat; /* progress heartbeat file (payload bumps it while it works) */
  const unsigned char* blob;
  size_t blob_len;
  int failures;
  int64_t next_try, started;
  int running;         /* seen alive since our last (re)start */
  int want;            /* keep it running; cleared when it stops itself (removes its PID file) */
  int heartbeat_seen;  /* a heartbeat file has appeared since our last (re)start */
  time_t hb_last_mtime; /* its st_mtime the last time we saw it */
  int64_t hb_last_change_mono; /* mono_now when hb_last_mtime last changed */
  const char* intent;  /* stop-intent file (radio only; NULL for slx, which is unchanged) */
  const char* log;     /* previous run's log, rotated to <log>.1 before a crash restart (slx only) */
  /* Identity bound only when this launcher positively observed the startup
   * it sent (start_comp saw the fresh PID file). Adopted pre-existing
   * components stay unbound and are never signalled on a stale PID file. */
  sr_proc_identity_t ident;
  int ident_valid;
  int unknown_logged; /* "status unknown, waiting" already logged for this episode */
  int stale_logged;   /* "heartbeat stale, cannot signal" already logged for this episode */
  const char* idfile; /* slx only: bound identity published here (slx.id); NULL otherwise */
  /* Why the next restart is happening (one-shot): HANG and RECYCLE restarts
   * bypass the crash cap; CRASH and HEARTBEAT count against it. */
  uint8_t next_restart_reason;
} comp;

#define RESTART_REASON_NONE 0
#define RESTART_REASON_CRASH 1
#define RESTART_REASON_HANG 2
#define RESTART_REASON_HEARTBEAT 3
#define RESTART_REASON_RECYCLE 4

static void clear_bound(comp* c) {
  sr_proc_identity_clear(&c->ident);
  c->ident_valid = 0;
  c->stale_logged = 0;
}

/* Account one restart at the crash-restart site. Returns 1 when the crash budget
 * is spent (the caller stops the component). Only a hang or planned-recycle
 * restart is exempt from the crash budget; every other path counts. The
 * one-shot reason flag is cleared here, honoured or not. */
static int restart_account(comp* c, int* hang_out) {
  const uint8_t reason = c->next_restart_reason;
  c->next_restart_reason = RESTART_REASON_NONE;
  if (hang_out) *hang_out = reason == RESTART_REASON_HANG;
  if (reason == RESTART_REASON_HANG || reason == RESTART_REASON_RECYCLE) return 0;
  if (c->failures >= MAX_RESTARTS) return 1;
  c->failures++;
  return 0;
}

#ifndef SR_LAUNCH_TEST
/* Read a whole small file (an identity file is ~45 bytes). 1 ok, 0 otherwise.
 * Uses the bounded non-blocking regular-file open so a FIFO or symlink can
 * never hang the watchdog. */
static int read_small(const char* path, char* buf, size_t n, size_t* len) {
  const int fd = open_control_file(path);
  if (fd < 0) return 0;
  size_t got = 0;
  while (got < n) {
    const ssize_t r = read(fd, buf + got, n - got);
    if (r == 0) break;
    if (r < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return 0;
    }
    got += (size_t)r;
  }
  close(fd);
  if (got == n) return 0; /* oversized/malformed: never deliberate */
  *len = got;
  return 1;
}

/* Deliberate stop? Only the retained PID file plus a stop-intent agreeing on
 * pid AND token (shared strict parser). Callers invoke this only once the
 * process is confirmed gone; a live process is never acted on here. */
static int deliberate_stop(const comp* c, pid_t retained_pid) {
  char pid_text[128], intent_text[128];
  size_t pid_len = 0, intent_len = 0;
  sr_stop_intent_t parsed;
  if (!c->intent) return 0;
  if (!read_small(c->pidfile, pid_text, sizeof pid_text, &pid_len)) return 0;
  if (!sr_stop_intent_parse(pid_text, pid_len, &parsed) || parsed.pid != (int)retained_pid) return 0;
  if (!read_small(c->intent, intent_text, sizeof intent_text, &intent_len)) return 0;
  return sr_stop_intent_is_deliberate(pid_text, pid_len, intent_text, intent_len);
}
#endif

/* Publish the bound identity for SoloistLink (slx.id: pid, comm, start_sec,
 * start_usec, one key per line). Called only right after a positively observed
 * bind. A failure is logged, not fatal: SoloistLink retries. */
static void publish_identity(const comp* c) {
  if (!c->idfile || !c->ident_valid) return;
  char buf[128];
  const int n = snprintf(buf, sizeof buf, "pid=%d\ncomm=%s\nstart_sec=%lld\nstart_usec=%lld\n",
                         (int)c->ident.pid, c->ident.comm, c->ident.start_sec, c->ident.start_usec);
  if (n < 0 || (size_t)n >= sizeof buf) {
    L("cannot publish %s: identity text too long", c->idfile);
    return;
  }
  if (sr_launch_atomic_write(c->idfile, buf, (size_t)n) != 0)
    L("cannot publish %s: %s", c->idfile, strerror(errno));
}

/* Bind the identity of a pre-existing (adopted) component from its PID file's
 * live process: accept only a fresh query whose comm is payload.elf and that
 * still matches `baseline`, the identity observed the moment the PID file was
 * sighted (a same-PID replacement in that gap would otherwise be mis-bound).
 * Returns 1 and publishes any idfile on success; otherwise leaves it unbound
 * (fail closed, never signalled from the PID file alone). */
static int bind_adopted(comp* c, pid_t p, const sr_proc_identity_t* baseline) {
  if (p <= 0) return 0;
  sr_proc_identity_t id;
  const sr_proc_status_t st = proc_query(p, &id);
  if (!sr_proc_identity_present(st, &id) || !sr_proc_is_payload_comm(id.comm)) return 0;
  if (baseline && !sr_proc_identity_equal(baseline, &id)) {
    L("bind adopted %s: identity mismatch pid=%d, not binding", c->name, (int)p);
    return 0;
  }
  c->ident = id;
  c->ident_valid = 1;
  c->stale_logged = 0;
  publish_identity(c);
  return 1;
}

/* ---- slx stall report (/data/soloist/hang) ---- */
static unsigned g_hang_stale_slot;
struct hang_backoff {
  int64_t kills[HANG_MAX_IN_WINDOW]; /* rolling window of charged kill times (monotonic) */
  int kill_count;                    /* valid entries in kills, oldest first */
  int64_t next_allowed;              /* no slx kills before this monotonic second */
  int64_t last_event_mono;           /* last validated hang event (stable-reset guard) */
  int streak;                        /* consecutive hangs since STABLE_S healthy running */
  int degraded;                      /* terminal degraded state: no more hang kills */
  int degraded_logged;               /* WARN/notify already emitted for this degraded episode */
};
static struct hang_backoff g_hang_bo;
/* Rest Mode resume grace: hang reports claimed before this monotonic second
 * are set aside without killing slx or charging the hang budget. */
static int64_t g_resume_grace_until;

/* Escalating cooldowns after consecutive hang kills, indexed by streak - 1. */
static const int kHangCooldownS[] = {15, 30, 60, 120, 300};
#define HANG_COOLDOWN_COUNT ((int)(sizeof kHangCooldownS / sizeof kHangCooldownS[0]))

/* Set the report at `src` aside as evidence and act on nothing (one warning).
 * Removed if it cannot be renamed, so it is never read again. At most two
 * rotating stale slots exist; `src` is never left behind. */
static void hang_set_aside_from(const char* src, const char* why) {
  char dst[160];
  const unsigned slot = g_hang_stale_slot++ & 1u;
  snprintf(dst, sizeof dst, "%s.stale.%u", HANG_PATH, slot);
  if (rename(src, dst) == 0) {
    L("hang: %s: set aside as %s, not acting", why, dst);
    return;
  }
  const int e = errno;
  unlink(src);
  L("hang: %s: removed (cannot set it aside: %s), not acting", why, strerror(e));
}

/* 1 = a plain file of 1..HANG_BUF-1 bytes was read (buf NUL-terminated),
 * 0 = no file, -1 = present but unusable (symlink, not a regular file, too big). */
static int read_hang_path(const char* path, char* buf) {
  const int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return errno == ENOENT ? 0 : -1;
  struct stat st;
  ssize_t n = -1;
  if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < HANG_BUF) {
    n = read(fd, buf, (size_t)st.st_size);
    if (n != (ssize_t)st.st_size) n = -1;
  }
  close(fd);
  if (n < 0) return -1;
  buf[n] = '\0';
  return 1;
}

/* Same bounded plain-file read for /data/soloist/shadow-full. */
static int read_shadow_full(char* buf, size_t cap) {
  const int fd = open(SHADOW_FULL_PATH, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return errno == ENOENT ? 0 : -1;
  struct stat st;
  ssize_t n = -1;
  if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && (size_t)st.st_size < cap) {
    n = read(fd, buf, (size_t)st.st_size);
    if (n != (ssize_t)st.st_size) n = -1;
  }
  close(fd);
  if (n < 0) return -1;
  buf[n] = '\0';
  return 1;
}

/* True monotonic rolling window: drop kills older than HANG_WINDOW_S. */
static void hang_prune(int64_t now) {
  int out = 0;
  for (int i = 0; i < g_hang_bo.kill_count; ++i) {
    if (now - g_hang_bo.kills[i] < HANG_WINDOW_S) g_hang_bo.kills[out++] = g_hang_bo.kills[i];
  }
  g_hang_bo.kill_count = out;
}

/* 1 when a hang kill may be attempted now: not degraded, past any escalating
 * cooldown, and under HANG_MAX_IN_WINDOW kills in the rolling HANG_WINDOW_S. */
static int hang_allowed(int64_t now) {
  if (g_hang_bo.degraded) return 0;
  if (g_hang_bo.next_allowed > now) return 0;
  hang_prune(now);
  return g_hang_bo.kill_count < HANG_MAX_IN_WINDOW;
}

/* Charge one hang kill: append to the rolling window, extend the consecutive
 * streak, arm the escalating cooldown and enter the terminal degraded state
 * once MAX_CONSEC_HANGS is reached without STABLE_S of healthy running. */
static void hang_record(int64_t now, const char* hang_id) {
  hang_prune(now);
  if (g_hang_bo.kill_count >= HANG_MAX_IN_WINDOW) {
    memmove(&g_hang_bo.kills[0], &g_hang_bo.kills[1],
            sizeof g_hang_bo.kills[0] * (HANG_MAX_IN_WINDOW - 1));
    g_hang_bo.kill_count = HANG_MAX_IN_WINDOW - 1;
  }
  g_hang_bo.kills[g_hang_bo.kill_count++] = now;
  g_hang_bo.last_event_mono = now;
  if (g_hang_bo.streak < MAX_CONSEC_HANGS) g_hang_bo.streak++;
  int idx = g_hang_bo.streak - 1;
  if (idx < 0) idx = 0;
  if (idx >= HANG_COOLDOWN_COUNT) idx = HANG_COOLDOWN_COUNT - 1;
  g_hang_bo.next_allowed = now + kHangCooldownS[idx];
  const char* hid = hang_id && hang_id[0] ? hang_id : "-";
  if (g_hang_bo.streak >= MAX_CONSEC_HANGS && !g_hang_bo.degraded) {
    g_hang_bo.degraded = 1;
    g_hang_bo.degraded_logged = 1;
    L("hang: WARN: %d consecutive hangs without %d s stable (hang_id=%s): "
      "automatic Soloist restarts paused (degraded)",
      g_hang_bo.streak, STABLE_S, hid);
    notify("Radio 305: Soloist keeps stalling, so automatic restarts were paused");
  }
}

/* Reset the hang rolling window, streak, cooldown and degraded state after a
 * stable healthy run. */
static void hang_reset_stable(void) {
  if (g_hang_bo.streak || g_hang_bo.degraded || g_hang_bo.kill_count || g_hang_bo.next_allowed)
    L("hang: slx stable for %d s: hang streak and budget reset", STABLE_S);
  memset(&g_hang_bo, 0, sizeof g_hang_bo);
}

/* ---- planned shadow-table recycle (/data/soloist/shadow-full) ---- */
struct recycle_budget {
  int64_t times[MAX_RECYCLES_WINDOW]; /* rolling window of recycle times (monotonic) */
  int count;
};
static struct recycle_budget g_recycle_bo;

static void recycle_prune(int64_t now) {
  int out = 0;
  for (int i = 0; i < g_recycle_bo.count; ++i) {
    if (now - g_recycle_bo.times[i] < RECYCLE_WINDOW_S) g_recycle_bo.times[out++] = g_recycle_bo.times[i];
  }
  g_recycle_bo.count = out;
}

static int recycle_allowed(int64_t now) {
  recycle_prune(now);
  return g_recycle_bo.count < MAX_RECYCLES_WINDOW;
}

static void recycle_record(int64_t now) {
  recycle_prune(now);
  if (g_recycle_bo.count >= MAX_RECYCLES_WINDOW) {
    memmove(&g_recycle_bo.times[0], &g_recycle_bo.times[1],
            sizeof g_recycle_bo.times[0] * (MAX_RECYCLES_WINDOW - 1));
    g_recycle_bo.count = MAX_RECYCLES_WINDOW - 1;
  }
  g_recycle_bo.times[g_recycle_bo.count++] = now;
}

/* Classify an slx exit that left its PID file intact as a planned shadow-table
 * recycle: the marker must parse and name the bound slx by pid, and by full
 * start identity whenever the marker carries the start pair. The marker is
 * consumed once on a match. Returns 1 when the recycle budget allows the
 * restart (exempt from crash accounting); 0 falls back to crash accounting,
 * including when the recycle budget is spent. */
static int check_shadow_recycle(comp* c, int64_t now) {
  if (!c || !c->ident_valid || !sr_proc_is_payload_comm(c->ident.comm)) return 0;
  char text[SHADOW_FULL_BUF];
  const int rd = read_shadow_full(text, sizeof text);
  if (rd <= 0) return 0;
  struct recycle_fields rf;
  if (!parse_recycle_fields(text, &rf)) {
    L("%s: shadow-full malformed or unreadable: not a planned recycle", c->name);
    return 0;
  }
  if (rf.slx_pid != c->ident.pid ||
      (rf.has_start && (rf.slx_start_sec != c->ident.start_sec ||
                        rf.slx_start_usec != c->ident.start_usec))) {
    L("%s: shadow-full identity mismatch (pid %d start %lld/%lld, bound pid %d start %lld/%lld): "
      "not a planned recycle",
      c->name, rf.slx_pid, rf.slx_start_sec, rf.slx_start_usec, c->ident.pid,
      c->ident.start_sec, c->ident.start_usec);
    return 0;
  }
  if (unlink(SHADOW_FULL_PATH) != 0 && errno != ENOENT)
    L("%s: cannot consume shadow-full: %s", c->name, strerror(errno));
  if (!recycle_allowed(now)) {
    L("%s: shadow recycle budget (%d per %d s) spent: counting this exit as a crash", c->name,
      MAX_RECYCLES_WINDOW, RECYCLE_WINDOW_S);
    return 0;
  }
  recycle_record(now);
  L("%s: planned shadow recycle (table %s, %u/%u slots): %d/%d in %d s", c->name, rf.table,
    rf.live, rf.slots, g_recycle_bo.count, MAX_RECYCLES_WINDOW, RECYCLE_WINDOW_S);
  return 1;
}

/* Run once per tick while the bound slx is alive. First atomically claim the
 * report (rename hang -> hang.claiming) so a report withdrawn by SoloistLink on
 * recovery is never acted on. Kill slx only when the claimed report names
 * radio305-core's bound writer AND this launcher's bound slx, the slx is still
 * that same process by a fresh query, the budget allows and hang supervision is
 * not degraded. Otherwise the claim is set aside (mismatch or paused) or put
 * back (unknown status: look again next tick). A killed slx is respawned by
 * the normal restart path. */
static void check_slx_hang(const comp* core, comp* slx, int64_t now) {
  /* Atomic claim before reading: a concurrent rename by SoloistLink means the
   * report was withdrawn, so there is nothing to act on. */
  if (rename(HANG_PATH, HANG_CLAIM_PATH) != 0) {
    if (errno == ENOENT) return; /* absent or withdrawn: no signalling */
    L("hang: cannot claim report: %s: not acting", strerror(errno));
    return;
  }
  if (now < g_resume_grace_until) {
    hang_set_aside_from(HANG_CLAIM_PATH, "post-resume grace");
    return;
  }
  char text[HANG_BUF];
  const int rd = read_hang_path(HANG_CLAIM_PATH, text);
  if (rd == 0) return;
  if (rd < 0) {
    hang_set_aside_from(HANG_CLAIM_PATH, "unreadable (not a plain small file)");
    return;
  }
  struct hang_fields hf;
  if (!parse_hang_fields(text, &hf)) {
    hang_set_aside_from(HANG_CLAIM_PATH, "malformed");
    return;
  }
  const char* hang_id = hf.hang_id[0] ? hf.hang_id : "-";
  const char* reason = hf.reason[0] ? hf.reason : "-";
  /* 1: the writer is the radio core this launcher bound at its startup. */
  sr_proc_identity_t writer;
  const sr_proc_status_t wst = proc_query((pid_t)hf.writer_pid, &writer);
  if (!core->ident_valid || hf.writer_pid != core->ident.pid || !sr_proc_identity_present(wst, &writer) ||
      !sr_proc_identity_equal(&core->ident, &writer)) {
    hang_set_aside_from(HANG_CLAIM_PATH, "writer is not the radio core bound by this launcher");
    return;
  }
  /* 2: the slx the report names is the one this launcher bound. */
  sr_proc_identity_t named;
  hang_slx_identity(&hf, &named);
  if (!slx->ident_valid || !sr_proc_identity_equal(&slx->ident, &named)) {
    hang_set_aside_from(HANG_CLAIM_PATH, "names an slx this launcher did not bind");
    return;
  }
  /* 3: that slx is still the bound process, by a fresh query. */
  sr_proc_identity_t cur;
  const sr_proc_status_t sst = proc_query(slx->ident.pid, &cur);
  if (sst == SR_PROC_UNKNOWN) {
    /* Cannot tell whether the bound slx is still there: fail closed and set the report
     * aside rather than restoring it (which could resurrect a recovered hang or overwrite
     * a newer report). Bounded republication covers a genuine persistent hang. */
    hang_set_aside_from(HANG_CLAIM_PATH, "slx identity unknown");
    return;
  }
  if (sst == SR_PROC_GONE) {
    /* Already exited on its own: keep the report as evidence; the restart path takes over. */
    if (rename(HANG_CLAIM_PATH, HANG_LAST) != 0) unlink(HANG_CLAIM_PATH);
    g_hang_bo.last_event_mono = now;
    L("hang: slx (pid %d) already exited (hang_id=%s reason=%s): not signalling it, restart path takes over",
      slx->ident.pid, hang_id, reason);
    return;
  }
  if (!sr_proc_may_signal(&slx->ident, sst, &cur)) {
    hang_set_aside_from(HANG_CLAIM_PATH, "slx pid now belongs to another process");
    return;
  }
  if (g_hang_bo.degraded) {
    g_hang_bo.last_event_mono = now;
    hang_set_aside_from(HANG_CLAIM_PATH, "hang supervision degraded");
    if (!g_hang_bo.degraded_logged) {
      g_hang_bo.degraded_logged = 1;
      L("hang: WARN: %d consecutive hangs without %d s stable (hang_id=%s reason=%s): "
        "automatic Soloist restarts paused (degraded)",
        g_hang_bo.streak, STABLE_S, hang_id, reason);
      notify("Radio 305: Soloist keeps stalling, so automatic restarts were paused");
    } else {
      L("hang: degraded, not killing slx pid %d (hang_id=%s reason=%s)", (int)slx->ident.pid, hang_id,
        reason);
    }
    return;
  }
  if (!hang_allowed(now)) {
    g_hang_bo.last_event_mono = now;
    hang_set_aside_from(HANG_CLAIM_PATH, "slx kills paused after repeated hangs");
    return;
  }
  /* Validation complete: archive the claimed report as evidence, then kill
   * immediately (no blocking call between the fresh query and kill). */
  if (rename(HANG_CLAIM_PATH, HANG_LAST) != 0) unlink(HANG_CLAIM_PATH);
  const pid_t victim = slx->ident.pid;
  int killed = 0;
  int kill_errno = 0;
  if (kill(victim, SIGKILL) < 0) {
    kill_errno = errno;
    L("hang: SIGKILL of slx (pid %d) failed (hang_id=%s reason=%s): %s", (int)victim, hang_id, reason,
      strerror(kill_errno));
  } else {
    killed = 1;
  }
  /* Charge the rolling budget/streak only when a kill happened or the target
   * was already gone (ESRCH); other kill errors leave the budget untouched. */
  if (killed || kill_errno == ESRCH) {
    hang_record(now, hang_id);
    if (killed)
      L("hang: radio305-core reports slx (pid %d) wedged (hang_id=%s reason=%s): SIGKILL, "
        "restarting it (streak %d)",
        (int)victim, hang_id, reason, g_hang_bo.streak);
  } else {
    g_hang_bo.last_event_mono = now;
  }
  /* Wait up to 2 s for the kill to take. A process still alive is never respawned over. */
  int exited = 0;
  for (int i = 0; i < 40 && !exited; ++i) {
    usleep(50 * 1000);
    sr_proc_identity_t after;
    const sr_proc_status_t ast = proc_query(victim, &after);
    if (ast == SR_PROC_GONE)
      exited = 1;
    else if (sr_proc_identity_present(ast, &after) && !sr_proc_identity_equal(&slx->ident, &after))
      exited = 1; /* PID reused: the bound process is gone */
  }
  if (!exited) {
    L("hang: slx (pid %d) still alive 2 s after SIGKILL (hang_id=%s reason=%s): not restarting over it",
      (int)victim, hang_id, reason);
    return;
  }
  /* Same cleanup as the heartbeat kill: only our own PID file, then the restart path. */
  if (read_pid(slx->pidfile) == victim) unlink(slx->pidfile);
  if (slx->heartbeat) unlink(slx->heartbeat);
  slx->heartbeat_seen = 0;
  slx->hb_last_mtime = 0;
  slx->hb_last_change_mono = 0;
  clear_bound(slx);
  slx->running = 0;
  /* Only our own successful SIGKILL makes the restart that follows a hang restart; a failed kill
   * (the process was already gone) leaves the normal crash accounting in place. */
  if (killed) slx->next_restart_reason = RESTART_REASON_HANG;
  slx->next_try = g_hang_bo.next_allowed > now ? g_hang_bo.next_allowed : now;
}

/* ---- monotonic heartbeat and stability policy (shared with host tests) ---- */

/* Observe the heartbeat file and age a staleness clock in monotonic time.
 * Any mtime change (forward or backward wall-clock jump included) re-baselines
 * hb_last_change_mono. A component that never publishes a heartbeat file is
 * never stale. Returns 1 once past the startup grace when the last mtime change
 * is older than HEARTBEAT_STALE_S monotonic seconds. */
static int heartbeat_stale(comp* c, int64_t now) {
  if (!c->heartbeat) return 0;
  struct stat hst;
  if (stat(c->heartbeat, &hst) == 0) {
    if (!c->heartbeat_seen) {
      c->heartbeat_seen = 1;
      c->hb_last_mtime = hst.st_mtime;
      c->hb_last_change_mono = now;
      c->stale_logged = 0;
    } else if (hst.st_mtime != c->hb_last_mtime) {
      c->hb_last_mtime = hst.st_mtime;
      c->hb_last_change_mono = now;
      c->stale_logged = 0;
    }
  }
  if (c->started > 0 && now - c->started < HEARTBEAT_GRACE_S) return 0;
  if (!c->heartbeat_seen || c->hb_last_change_mono <= 0) return 0;
  const int stale = now - c->hb_last_change_mono > HEARTBEAT_STALE_S;
  if (!stale) c->stale_logged = 0;
  return stale;
}

/* Watch tick clock: a single tick whose monotonic delta exceeds
 * REST_RESUME_JUMP_S means the console resumed from Rest Mode. Re-baseline
 * every component's startup grace and heartbeat observation clock so healthy
 * children are not misread as wedged. Returns the jump in seconds (0 = normal). */
static int64_t watch_clock_tick(comp* comps, int ncomps, int64_t now, int64_t* last_now) {
  const int64_t prev = *last_now;
  *last_now = now;
  if (prev <= 0) return 0;
  const int64_t delta = now - prev;
  if (delta <= REST_RESUME_JUMP_S) return 0;
  g_resume_grace_until = now + REST_RESUME_GRACE_S;
  for (int i = 0; i < ncomps; ++i) {
    if (comps[i].started > 0) comps[i].started = now;
    if (comps[i].heartbeat_seen) comps[i].hb_last_change_mono = now;
    comps[i].stale_logged = 0;
  }
  return delta;
}

/* Reset crash and hang streaks after STABLE_S of healthy running. A recent
 * validated hang event also holds the hang reset even if the process never
 * restarted. */
static void stable_running_reset(comp* c, int is_slx, int64_t now) {
  if (c->started <= 0 || now - c->started < STABLE_S) return;
  if (c->failures) c->failures = 0;
  if (!is_slx) return;
  if (g_hang_bo.last_event_mono > 0 && now - g_hang_bo.last_event_mono < STABLE_S) return;
  hang_reset_stable();
}

#ifndef SR_LAUNCH_TEST
static int start_comp(comp* c, int preserve_log) {
  /* Duplicate guard, rechecked under the start lock: never unlink files or
   * send a second copy while the named PID may still be our component.
   * Only a positively gone PID (or one now owned by the game) is replaced. */
  {
    int has_file = 0;
    sr_proc_identity_t cur;
    const sr_proc_status_t status = named_status(c->pidfile, NULL, &has_file, &cur);
    if (!sr_proc_may_start_replacement(status, has_file, named_is_game(status, &cur))) {
      L("%s not started: named pid status unknown or already running (fail closed)", c->name);
      return -1;
    }
  }
  unlink(c->pidfile);
  if (c->heartbeat) unlink(c->heartbeat); /* a stale file must not fool the watchdog */
  if (c->intent) {
    if (access(c->intent, F_OK) == 0) L("clearing stale stop-intent for %s", c->name);
    unlink(c->intent);
  }
  c->heartbeat_seen = 0;
  c->hb_last_mtime = 0;
  c->hb_last_change_mono = 0;
  c->unknown_logged = 0;
  clear_bound(c); /* the old identity is positively gone; a new one is bound below */
  /* Crash restart: preserve the previous run's log before the replacement
   * truncates it. Only past the duplicate guard above (a replacement is
   * confirmed eligible) and immediately before the send. A tiny log holds
   * nothing worth keeping: it must not overwrite the previous crash's lines
   * in a fast crash loop. */
  if (preserve_log && c->log) {
    struct stat lst;
    if (stat(c->log, &lst) == 0 && lst.st_size > 512) {
      char old[128];
      snprintf(old, sizeof old, "%s.1", c->log);
      if (rename(c->log, old) == 0)
        L("%s rotated to %s before restart", c->log, old);
      else if (errno != ENOENT)
        L("cannot rotate %s: %s", c->log, strerror(errno));
    }
  }
  /* Drop the published identity of the copy being replaced before the send, so
   * SoloistLink never reads a dead pid (it retries until the new one is bound). */
  if (c->idfile && unlink(c->idfile) != 0 && errno != ENOENT)
    L("cannot clear %s: %s", c->idfile, strerror(errno));
  if (access(c->elf, F_OK) == 0) {
    L("using override %s", c->elf);
    if (send_file(c->elf)) return -1;
  } else if (send_buf(c->name, c->blob, c->blob_len)) {
    return -1;
  }
  int saw_unknown = 0;
  pid_t last_pid = -1;
  for (int i = 0; i < 100; ++i) { /* up to 10 s for the PID file */
    usleep(100000);
    int has_file = 0;
    pid_t p = -1;
    sr_proc_identity_t cur;
    const sr_proc_status_t status = named_status(c->pidfile, &p, &has_file, &cur);
    if (named_component_present(status, &cur) && sr_proc_is_payload_comm(cur.comm)) {
      /* Positively observed startup of the copy we just sent (the PID file
       * was unlinked by us before the send): bind pid+comm+start sec/usec
       * as the only identity this launcher may ever signal for it. */
      L("%s running (pid %d)", c->name, p);
      c->ident = cur;
      c->ident_valid = 1;
      publish_identity(c);
      c->started = mono_now();
      c->running = 1;
      return 0;
    }
    if (has_file && !sr_proc_confirmed_component_gone(status, has_file, named_is_game(status, &cur))) {
      saw_unknown = 1; /* present but unidentified, or status unknown */
      last_pid = p;
    } else if (has_file) {
      last_pid = p;
    }
  }
  if (saw_unknown)
    L("%s did not come up confirmed (pid %d status unknown): not sending another copy while unknown",
      c->name, (int)last_pid);
  else
    L("%s did not come up", c->name);
  return -1;
}

/* Do not create the destination on failure: a later send must be able to retry. */
static int migrate_data(void) {
  struct stat st;
  if (lstat("/data/radio305", &st) == 0) return 0;
  if (errno != ENOENT) {
    L("cannot check /data/radio305: %s", strerror(errno));
    notify("Radio 305: could not check the data directory");
    return -1;
  }
  if (lstat(OLD_DIR, &st) != 0) {
    if (errno == ENOENT) return 0;
    L("cannot check %s: %s", OLD_DIR, strerror(errno));
    notify("Radio 305: could not check the old data directory");
    return -1;
  }
  pid_t old = -1;
  int old_has_file = 0;
  sr_proc_identity_t old_id;
  const sr_proc_status_t old_status = named_status(OLD_DIR "/pid", &old, &old_has_file, &old_id);
  if (!sr_proc_may_start_replacement(old_status, old_has_file, named_is_game(old_status, &old_id))) {
    /* Append only if the legacy log exists; leave both directory trees alone. */
    const int fd = open(OLD_DIR "/spotify-radio.log", O_WRONLY | O_APPEND);
    if (fd >= 0) {
      g_log = fdopen(fd, "a");
      if (!g_log) close(fd);
    }
    L("older radio still running or status unknown (pid %d): stop it before migrating %s", (int)old,
      OLD_DIR);
    if (g_log) fclose(g_log);
    g_log = NULL;
    notify("Radio 305: stop the older radio and load Radio 305 again");
    return -1;
  }
  if (rename(OLD_DIR, "/data/radio305") != 0) {
    L("migration from %s failed: %s", OLD_DIR, strerror(errno));
    notify("Radio 305: could not migrate the old data directory; try again");
    return -1;
  }
  return 1;
}

int main(void) {
  const int migrated = migrate_data();
  if (migrated < 0) return 1;
  const int migrated_config = migrated && rewrite_radio_dir();
  mkdir("/data/radio305", 0777);
  mkdir(DIR, 0777); /* /data/radio305/launcher */
  const int lock = open(DIR "/start.lock", O_CREAT | O_RDWR, 0600);
  if (lock < 0) {
    L("cannot open launcher lock: %s", strerror(errno));
    return 1;
  }
  if (lock_startup(lock) != 0) {
    close(lock);
    return 1;
  }
  /* A lifetime lock also protects against a stale PID being reused by another payload. */
  const int owner = open(DIR "/watch.lock", O_CREAT | O_RDWR, 0600);
  if (owner < 0) {
    L("cannot open watchdog lock: %s", strerror(errno));
    close(lock);
    return 1;
  }
  int watch = flock(owner, LOCK_EX | LOCK_NB) == 0;
  if (!watch && errno != EWOULDBLOCK) {
    /* No flock here: fall back to the pid file alone. */
    L("cannot claim watchdog lock (%s): checking the pid file instead", strerror(errno));
    watch = running_watchdog() <= 0;
  }
  struct stat ls;
  if (watch && stat(DIR "/launch.log", &ls) == 0 && ls.st_size > LOG_CAP)
    rename(DIR "/launch.log", DIR "/launch.log.1");
  g_log = fopen(DIR "/launch.log", "a"); /* keep history: restarts are what we want to see (one old copy) */
  L("sr-launch %s", SR_VERSION);
  if (watch) {
    if (write_watchdog_pid() != 0) {
      L("cannot write launcher pid file: %s", strerror(errno));
      unlink(WATCHDOG_PID);
      if (g_log) fclose(g_log);
      close(owner);
      close(lock);
      return 1;
    }
    unlink(DIR "/quit");
    L("sr-launch start (pid %d)", (int)getpid());
  } else {
    const pid_t watcher = running_watchdog();
    if (watcher > 0) L("watchdog already running (pid %d)", (int)watcher);
    else L("watchdog already running (PID unavailable)");
    close(owner);
  }
  if (migrated) L("migrated %s to /data/radio305", OLD_DIR);
  if (migrated_config) L("rewrote radio_dir=/data/radio305/music in /data/radio305/config.txt");

  mkdir("/data/radio305/music", 0777);
  mkdir("/data/soloist", 0777);
  mkdir("/data/soloist/data", 0777);
  mkdir("/data/soloist/cache", 0777);
  write_if_missing("/data/radio305/config.txt", sr_blob_config_start,
                   (size_t)(sr_blob_config_end - sr_blob_config_start));
  write_if_missing("/data/soloist/slx.conf", sr_blob_slxconf_start,
                   (size_t)(sr_blob_slxconf_end - sr_blob_slxconf_start));
#ifdef SR_HAS_CA
  write_if_missing("/data/soloist/ca-bundle.pem", sr_blob_ca_start,
                   (size_t)(sr_blob_ca_end - sr_blob_ca_start));
#endif

  comp comps[2] = {
      {"radio305-core", DIR "/payloads/radio305-core.elf", "/data/radio305/pid", "/data/radio305/heartbeat",
       sr_blob_radio_start, (size_t)(sr_blob_radio_end - sr_blob_radio_start), 0, 0, 0, 0, 1, 0, 0, 0,
       "/data/radio305/stop-intent", NULL, {0, "", 0, 0, 0}, 0, 0, 0, NULL, 0},
      {"slx (Soloist)", DIR "/payloads/slx.elf", "/data/soloist/slx.pid", "/data/soloist/heartbeat",
       sr_blob_slx_start, (size_t)(sr_blob_slx_end - sr_blob_slx_start), 0, 0, 0, 0, 1, 0, 0, 0, NULL,
       "/data/soloist/slx.log", {0, "", 0, 0, 0}, 0, 0, 0, SLX_ID_PATH, 0},
  };
  if (access("/data/soloist/soloist", F_OK) != 0) {
    L("missing /data/soloist/soloist (your own Spotify client binary): not starting slx");
    notify("Radio 305: copy Soloist to /data/soloist/soloist");
    comps[1].want = 0;
  }
  /* One-shot: the user's Soloist API key in /data/soloist/api-key.txt. slx sees the file, runs
   * `soloist setup-api-key` with it (removing it) and exits; then slx starts normally below. */
  if (comps[1].want && access("/data/soloist/api-key.txt", F_OK) == 0) {
    if (pidfile_may_be_running(comps[1].pidfile)) {
      /* Present or unknown: never start a second slx copy for the setup. */
      L("api-key.txt found, but slx is already running or its status is unknown: stop it "
        "(/data/soloist/quit), then send this again");
    } else {
      L("api-key.txt found: starting Soloist key setup");
      start_comp(&comps[1], 1); /* may exit before its PID file is seen: fine */
      for (int i = 0; i < 600 && pidfile_may_be_running(comps[1].pidfile); ++i) usleep(100000);
      if (access("/data/soloist/api-key.txt", F_OK) == 0) {
        L("api-key.txt is still there: slx didn't take it (see /data/soloist/slx.log); kept for the next try");
        notify("Radio 305: the Soloist API key wasn't taken (see /data/soloist/slx.log)");
      } else {
        L("api-key.txt consumed; see /data/soloist/slx.log for the setup result");
        notify("Radio 305: Soloist API key handed over; check slx.log if Spotify doesn't start");
      }
      comps[1].running = 0;
      comps[1].failures = 0;
      sleep(1);
    }
  }
  /* 1 + 2: start what isn't running */
  for (int i = 0; i < 2; ++i) {
    if (!comps[i].want) continue;
    int has_file = 0;
    pid_t p = -1;
    sr_proc_identity_t cur;
    const sr_proc_status_t status = named_status(comps[i].pidfile, &p, &has_file, &cur);
    if (named_component_present(status, &cur)) {
      /* Adopted: running, but its startup was not observed by this launcher
       * (no bound identity), so it must never be signalled from this PID
       * file alone. A bound identity from our own api-key setup copy is
       * kept only if it still matches this exact process. */
      L("%s already running (pid %d)", comps[i].name, p);
      if (comps[i].ident_valid && !sr_proc_identity_equal(&comps[i].ident, &cur)) clear_bound(&comps[i]);
      if (!comps[i].ident_valid) {
        if (bind_adopted(&comps[i], p, &cur))
          L("bound adopted %s pid=%d", comps[i].name, (int)p);
        else
          L("%s adopted pid %d: identity not bindable (not payload.elf or query failed): not signalling it",
            comps[i].name, (int)p);
      }
      comps[i].started = mono_now();
      comps[i].running = 1;
      /* Adopted slx: publish its identity to slx.id so SoloistLink can correlate hang reports.
       * The launcher still refuses to signal an adopted slx (no bound identity), but a stale
       * slx.id from a previous run would otherwise make SoloistLink wait the full 10 s gate. */
      if (comps[i].idfile && !comps[i].ident_valid && sr_proc_is_payload_comm(cur.comm)) {
        comp tmp = comps[i];
        tmp.ident = cur;
        tmp.ident_valid = 1;
        publish_identity(&tmp);
      }
    } else if (!sr_proc_may_start_replacement(status, has_file, named_is_game(status, &cur))) {
      /* Unknown (or present but unidentified): fail closed, start no copy.
       * The watchdog loop rechecks every cycle and waits the same way. */
      L("%s pid %d status unknown: not starting another copy", comps[i].name, (int)p);
      comps[i].started = mono_now();
      comps[i].unknown_logged = 1;
    } else if (start_comp(&comps[i], 1)) { /* first start: keep a leftover crash log too */
      comps[i].failures = 1;
      comps[i].next_try = mono_now() + 10;
    }
    if (i == 0) sleep(1); /* the radio first: Soloist's audio connects to it */
  }

  if (!watch) {
    if (g_log) fclose(g_log);
    close(lock);
    return 0;
  }
  flock(lock, LOCK_UN);
  /* 3. watch */
  static const int backoff[] = {5, 15, 30, 60, 120, 300};
  int64_t last_log_check = 0;
  int64_t last_now = 0;
  for (;;) {
    sleep(WATCH_INTERVAL_S);
    if (lock_startup(lock) != 0) break;
    if (access(DIR "/quit", F_OK) == 0) {
      unlink(DIR "/quit");
      L("quit file seen: watchdog stops (payloads keep running)");
      break;
    }
    const int64_t now = mono_now();
    /* Bound the log over a long-lived watch: rotate and reopen the path so a
     * non-watch send appends to the live inode, not to the renamed one. */
    if (last_log_check == 0 || now - last_log_check >= 60) {
      last_log_check = now;
      struct stat lls;
      if (stat(DIR "/launch.log", &lls) == 0 && lls.st_size > LOG_CAP) {
        int rot_errno = 0;
        if (g_log) fclose(g_log);
        g_log = NULL;
        if (rename(DIR "/launch.log", DIR "/launch.log.1") != 0) rot_errno = errno;
        g_log = fopen(DIR "/launch.log", "a");
        if (rot_errno == 0) L("launch.log rotated to launch.log.1");
        else L("cannot rotate launch.log: %s", strerror(rot_errno));
      }
      /* A failed reopen after a rotation (or at startup) must not silence the
       * log for good: retry the open on each check cycle, bounded to one try. */
      if (!g_log) {
        g_log = fopen(DIR "/launch.log", "a");
        if (!g_log) L("cannot reopen %s: %s", DIR "/launch.log", strerror(errno));
      }
    }
    /* Rest Mode resume: one watch tick whose monotonic delta jumps far past
     * WATCH_INTERVAL_S is a suspend/resume, not a stall. Re-baseline every
     * child's startup grace and heartbeat observation clock and skip this tick
     * instead of signalling healthy children. */
    const int64_t jump = watch_clock_tick(comps, 2, now, &last_now);
    if (jump > 0) {
      L("launcher: watch clock jumped +%llds: re-baselining watchdog", (long long)jump);
      flock(lock, LOCK_UN);
      continue;
    }
    for (int i = 0; i < 2; ++i) {
      comp* c = &comps[i];
      int has_pid = 0;
      pid_t p = -1;
      sr_proc_identity_t cur;
      const sr_proc_status_t status = named_status(c->pidfile, &p, &has_pid, &cur);
      const int identified = sr_proc_identity_present(status, &cur);
      const int is_game = named_is_game(status, &cur);
      const int confirmed_gone = sr_proc_confirmed_component_gone(status, has_pid, is_game);
      /* UNKNOWN, and PRESENT without an observed identity, both wait below:
       * no deliberate-stop cleanup, no restart, no signal. Only a positively
       * identified component (or a confirmed exit) leaves this cycle. */
      const int status_unknown = has_pid && !confirmed_gone && !(identified && !is_game);
      if (!status_unknown) c->unknown_logged = 0;
      if (identified && !is_game) {
        if (!c->want) {
          /* A later send may start Soloist for the first time or restart a stopped input.
           * Adopted here: bind its identity from a fresh query so the hang check can
           * recognise it; a non-payload comm leaves it unbound (fail closed). */
          c->want = 1;
          c->failures = 0;
          c->next_try = 0;
          c->started = now;
          if (bind_adopted(c, p, &cur))
            L("bound adopted %s pid=%d", c->name, (int)p);
          else
            L("%s adopted pid %d but its identity could not be bound: hang reports naming it are refused",
              c->name, (int)p);
        }
        if (c->ident_valid && !sr_proc_identity_equal(&c->ident, &cur)) {
          /* The PID file now names a different process than the startup we
           * bound (external restart or PID reuse). Drop the bound identity
           * fail-closed; this process is adopted untrusted, never signalled. */
          L("%s pid identity no longer matches its bound startup: adopting it without signalling rights",
            c->name);
          clear_bound(c);
        }
        c->running = 1;
        /* Alive but wedged: its progress heartbeat has stopped advancing. Only
         * once a heartbeat exists (an older build without one is left alone:
         * no file since our (re)start means "disabled") and past the startup
         * grace. Staleness is measured entirely in monotonic time from the
         * last observed mtime change, so wall-clock jumps cannot forge it. */
        {
          int stale = heartbeat_stale(c, now);
          if (stale && c == &comps[1] && g_hang_bo.degraded) {
            if (!c->stale_logged) {
              L("%s heartbeat stale but hang supervision is degraded: not killing", c->name);
              c->stale_logged = 1;
            }
            stale = 0;
          }
          if (!stale) stable_running_reset(c, c == &comps[1], now);
          if (stale) {
            /* Signal only the identity bound at the startup we positively
             * observed, rechecked against a fresh query (and a PID file
             * still naming that PID) immediately before kill(). Adopted
             * components have no bound identity: hands off, fail closed.
             * (Residual TOCTOU: kill() takes a PID number, so a reuse in
             * the instant between recheck and kill() cannot be excluded
             * on this OS; the recheck is the last thing before kill().) */
            if (!c->ident_valid || c->ident.pid != p || !sr_proc_may_signal(&c->ident, status, &cur)) {
              if (!c->stale_logged) {
                L("%s heartbeat stale but no bound identity matches pid %d: not signalling (fail closed)",
                  c->name, (int)p);
                c->stale_logged = 1;
              }
              continue;
            }
            if (read_pid(c->pidfile) != c->ident.pid) {
              if (!c->stale_logged)
                L("%s pid file no longer names its bound pid %d: not signalling", c->name,
                  (int)c->ident.pid);
              clear_bound(c);
              c->stale_logged = 1;
              continue;
            }
            sr_proc_identity_t re;
            const sr_proc_status_t re_status = proc_query(c->ident.pid, &re);
            if (!sr_proc_may_signal(&c->ident, re_status, &re)) continue; /* raced exit/reuse/unknown */
            /* Kill immediately after recheck so the log call can't widen the TOCTOU window. */
            const int kill_rc = kill(c->ident.pid, SIGKILL);
            const int kill_errno = kill_rc < 0 ? errno : 0;
            if (kill_rc < 0)
              L("%s SIGKILL failed (heartbeat stale for %llds): %s", c->name,
                (long long)(now - c->hb_last_change_mono), strerror(kill_errno));
            else
              L("%s wedged (heartbeat stale for %llds): hard kill and restart", c->name,
                (long long)(now - c->hb_last_change_mono));
            int confirmed_exited = 0;
            for (int waited = 0; waited < 5 && !confirmed_exited; ++waited) {
              sleep(1);
              sr_proc_identity_t after;
              const sr_proc_status_t after_status = proc_query(c->ident.pid, &after);
              if (after_status == SR_PROC_GONE) confirmed_exited = 1; /* bound process is gone */
              else if (sr_proc_identity_present(after_status, &after) &&
                       !sr_proc_identity_equal(&c->ident, &after))
                confirmed_exited = 1; /* PID reused: the bound process is gone */
              /* UNKNOWN / present-but-unidentified / still the bound process: keep waiting. */
            }
            if (!confirmed_exited) {
              sr_proc_identity_t fin;
              const sr_proc_status_t fin_status = proc_query(c->ident.pid, &fin);
              if (sr_proc_may_signal(&c->ident, fin_status, &fin)) {
                L("%s SIGKILL didn't take: skipping restart this cycle", c->name);
                continue;
              }
              if (!(fin_status == SR_PROC_GONE ||
                    (sr_proc_identity_present(fin_status, &fin) &&
                     !sr_proc_identity_equal(&c->ident, &fin)))) {
                L("%s status unknown after SIGKILL (pid %d): waiting, not restarting", c->name,
                  (int)c->ident.pid);
                continue;
              }
              /* The final query positively shows the bound process exited. */
            }
            /* Only unlink the pidfile if it still names the SIGKILLed PID: a replacement process
             * may have already overwritten it. */
            if (read_pid(c->pidfile) == c->ident.pid) unlink(c->pidfile);
            if (c->heartbeat) unlink(c->heartbeat);
            c->heartbeat_seen = 0;
            c->hb_last_mtime = 0;
            c->hb_last_change_mono = 0;
            clear_bound(c);
            c->running = 0;
            /* Let the restart path count this as one failure (its failures++ at the single site)
             * and apply backoff; we only ask it to try as soon as possible, not instantly. */
            c->next_restart_reason = RESTART_REASON_HEARTBEAT;
            c->next_try = now;
            continue;
          }
        }
        /* slx only: a stall report from radio305-core, checked against both bound identities. */
        if (c == &comps[1]) check_slx_hang(&comps[0], c, now);
        continue;
      }
      if (status_unknown) {
        /* Conservative wait: a query failure is not an exit. No deliberate-
         * stop cleanup, no crash restart, no signal until a later cycle
         * positively classifies this PID again. */
        if (!c->unknown_logged) {
          L("%s pid %d status unknown: waiting (not restarting, cleaning up, or signalling)", c->name,
            (int)p);
          c->unknown_logged = 1;
        }
        continue;
      }
      if (!c->want) continue;
      if (!has_pid && c->running) { /* it removed its own PID file: stopped on purpose */
        L("%s stopped on purpose (quit file): not restarting", c->name);
        if (c->intent) unlink(c->intent);
        c->want = 0;
        c->running = 0;
        clear_bound(c);
        continue;
      }
      if (c->intent && confirmed_gone && deliberate_stop(c, p)) {
        /* Confirmed gone above (PID gone, or now owned by the game) with its
         * PID file retained: pid AND token match the stop-intent, so its
         * bounded shutdown ended it on purpose (deadline exit). Clear the
         * per-run files and do not restart. A live, unknown, mismatching,
         * stale or malformed intent never reaches this branch. */
        L("%s stopped on purpose (stop-intent, pid %d): not restarting", c->name, (int)p);
        unlink(c->pidfile);
        if (c->heartbeat) unlink(c->heartbeat);
        unlink(c->intent);
        c->heartbeat_seen = 0;
        c->hb_last_mtime = 0;
        c->hb_last_change_mono = 0;
        c->want = 0;
        c->running = 0;
        clear_bound(c);
        continue;
      }
      /* Reaching here: no PID file, or the named PID is positively gone. */
      if (has_pid && !confirmed_gone) continue; /* unreachable by construction; fail closed */
      if (now < c->next_try) continue;
      c->running = 0;
      const int k = c->failures < 5 ? c->failures : 5;
      /* Planned recycle: slx exits leaving slx.pid intact with a shadow-full
       * marker naming its bound identity. It bypasses crash accounting within
       * its own rolling budget; runaway recycles fall back to crash accounting. */
      if (c == &comps[1] && has_pid && confirmed_gone && c->ident_valid &&
          (int)p == c->ident.pid && c->next_restart_reason == RESTART_REASON_NONE &&
          check_shadow_recycle(c, now))
        c->next_restart_reason = RESTART_REASON_RECYCLE;
      const int recycle_restart = c->next_restart_reason == RESTART_REASON_RECYCLE;
      const int heartbeat_restart = c->next_restart_reason == RESTART_REASON_HEARTBEAT;
      const int hang_requested = c->next_restart_reason == RESTART_REASON_HANG;
      int hang_restart = 0;
      if (restart_account(c, &hang_restart)) {
        c->want = 0;
        c->running = 0;
        clear_bound(c);
        L("%s keeps crashing (%d start attempts without 10 stable minutes): not restarting it again; see its log", c->name, c->failures);
        notify(c == &comps[1]
               ? "Radio 305: Soloist keeps crashing, so it was stopped (see /data/soloist/slx.log)"
               : "Radio 305: the radio keeps crashing, so it was stopped (see /data/radio305/radio305.log)");
        continue;
      }
      if (hang_restart || hang_requested)
        L("%s is down: restart reason: hang (not counted against crash budget)", c->name);
      else if (recycle_restart)
        L("%s is down: restart reason: planned shadow recycle (not counted against crash budget)", c->name);
      else if (heartbeat_restart)
        L("%s is down: restart reason: heartbeat (attempt %d)", c->name, c->failures);
      else
        L("%s is down%s: restarting (attempt %d)", c->name, has_pid ? " (crashed)" : "", c->failures);
      /* Backoff applies to crashes too, even when the restart itself succeeds.
       * A crash restart preserves the previous log before the replacement starts. */
      start_comp(c, 1);
      c->next_try = now + backoff[k];
    }
    flock(lock, LOCK_UN);
  }
  if (read_pid(WATCHDOG_PID) == getpid()) unlink(WATCHDOG_PID);
  if (g_log) fclose(g_log);
  close(owner);
  close(lock);
  return 0;
}
#endif
