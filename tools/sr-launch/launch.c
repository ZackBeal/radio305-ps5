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
// Touch /data/radio305/launcher/quit to stop the watchdog (the payloads keep running).
// Log: /data/radio305/launcher/launch.log
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <time.h>
#include <unistd.h>

#define DIR "/data/radio305/launcher"
#define OLD_DIR "/data/spotify-radio"
#define WATCHDOG_PID DIR "/pid"
#define MAX_RESTARTS 8
#ifndef SR_VERSION
#define SR_VERSION "unknown"
#endif
/* Embedded blobs (tools/sr-launch/blobs.S). */
extern const unsigned char sr_blob_radio_start[], sr_blob_radio_end[];
extern const unsigned char sr_blob_slx_start[], sr_blob_slx_end[];
extern const unsigned char sr_blob_config_start[], sr_blob_config_end[];
extern const unsigned char sr_blob_slxconf_start[], sr_blob_slxconf_end[];
extern const unsigned char sr_blob_ca_start[], sr_blob_ca_end[];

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

static FILE* g_log;
static void L(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char b[512];
  vsnprintf(b, sizeof b, fmt, ap);
  va_end(ap);
  const time_t t = time(0);
  char ts[32];
  strftime(ts, sizeof ts, "%H:%M:%S", localtime(&t));
  printf("[sr-launch] %s\n", b);
  if (g_log) fprintf(g_log, "%s %s\n", ts, b), fflush(g_log);
}

/* ---- process list (step by ki_structsize: the PS5's record is larger than the SDK's) ---- */
static int proc_comm(pid_t pid, char* comm, size_t n) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
  struct kinfo_proc kp[2];
  size_t len = sizeof kp;
  memset(kp, 0, sizeof kp);
  if (sysctl(mib, 4, kp, &len, 0, 0) || len == 0) return 0;
  snprintf(comm, n, "%s", kp[0].ki_comm);
  return kp[0].ki_pid == pid;
}
static pid_t read_pid(const char* path) {
  FILE* f = fopen(path, "r");
  if (!f) return -1;
  int p = -1;
  if (fscanf(f, "%d", &p) != 1) p = -1;
  fclose(f);
  return p;
}
/* alive and still one of our payloads (guards against PID reuse) */
static int alive(pid_t pid) {
  char comm[64];
  return pid > 0 && kill(pid, 0) == 0 && proc_comm(pid, comm, sizeof comm) && strcmp(comm, "eboot.bin");
}

static pid_t running_watchdog(void) {
  const pid_t pid = read_pid(WATCHDOG_PID);
  char comm[64], self[64];
  return pid != getpid() && alive(pid) && proc_comm(pid, comm, sizeof comm) &&
         proc_comm(getpid(), self, sizeof self) && strcmp(comm, self) == 0 ? pid : -1;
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

static int send_buf(const char* label, const unsigned char* data, size_t n) {
  int s = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_port = htons(9021);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int rc = -1;
  if (s >= 0 && connect(s, (struct sockaddr*)&a, sizeof a) == 0) {
    size_t off = 0;
    while (off < n) {
      const ssize_t w = write(s, data + off, n - off);
      if (w <= 0) break;
      off += (size_t)w;
    }
    rc = off == n ? 0 : -1;
  }
  if (s >= 0) close(s);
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

typedef struct {
  const char* name;
  const char* elf; /* developer-override path, if a file exists there */
  const char* pidfile;
  const unsigned char* blob;
  size_t blob_len;
  int failures;
  time_t next_try, started;
  int running; /* seen alive since our last (re)start */
  int want;    /* keep it running; cleared when it stops itself (removes its PID file) */
} comp;

static int start_comp(comp* c) {
  unlink(c->pidfile);
  if (access(c->elf, F_OK) == 0) {
    L("using override %s", c->elf);
    if (send_file(c->elf)) return -1;
  } else if (send_buf(c->name, c->blob, c->blob_len)) {
    return -1;
  }
  for (int i = 0; i < 100; ++i) { /* up to 10 s for the PID file */
    usleep(100000);
    const pid_t p = read_pid(c->pidfile);
    if (alive(p)) {
      L("%s running (pid %d)", c->name, p);
      c->started = time(0);
      c->running = 1;
      return 0;
    }
  }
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
  const pid_t old = read_pid(OLD_DIR "/pid");
  if (alive(old)) {
    /* Append only if the legacy log exists; leave both directory trees alone. */
    const int fd = open(OLD_DIR "/spotify-radio.log", O_WRONLY | O_APPEND);
    if (fd >= 0) {
      g_log = fdopen(fd, "a");
      if (!g_log) close(fd);
    }
    L("older radio still running (pid %d): stop it before migrating %s", (int)old, OLD_DIR);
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
  if (watch && stat(DIR "/launch.log", &ls) == 0 && ls.st_size > 256 * 1024)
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
      {"radio305-core", DIR "/payloads/radio305-core.elf", "/data/radio305/pid",
       sr_blob_radio_start, (size_t)(sr_blob_radio_end - sr_blob_radio_start), 0, 0, 0, 0, 1},
      {"slx (Soloist)", DIR "/payloads/slx.elf", "/data/soloist/slx.pid",
       sr_blob_slx_start, (size_t)(sr_blob_slx_end - sr_blob_slx_start), 0, 0, 0, 0, 1},
  };
  if (access("/data/soloist/soloist", F_OK) != 0) {
    L("missing /data/soloist/soloist (your own Spotify client binary): not starting slx");
    notify("Radio 305: copy Soloist to /data/soloist/soloist");
    comps[1].want = 0;
  }
  /* One-shot: the user's Soloist API key in /data/soloist/api-key.txt. slx sees the file, runs
   * `soloist setup-api-key` with it (removing it) and exits; then slx starts normally below. */
  if (comps[1].want && access("/data/soloist/api-key.txt", F_OK) == 0) {
    if (alive(read_pid(comps[1].pidfile))) {
      L("api-key.txt found, but slx is already running: stop it (/data/soloist/quit), then send this again");
    } else {
      L("api-key.txt found: starting Soloist key setup");
      start_comp(&comps[1]); /* may exit before its PID file is seen: fine */
      for (int i = 0; i < 600 && alive(read_pid(comps[1].pidfile)); ++i) usleep(100000);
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
    const pid_t p = read_pid(comps[i].pidfile);
    if (alive(p)) {
      L("%s already running (pid %d)", comps[i].name, p);
      comps[i].started = time(0);
      comps[i].running = 1;
    } else if (start_comp(&comps[i])) {
      comps[i].failures = 1;
      comps[i].next_try = time(0) + 10;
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
  for (;;) {
    sleep(5);
    if (lock_startup(lock) != 0) break;
    if (access(DIR "/quit", F_OK) == 0) {
      unlink(DIR "/quit");
      L("quit file seen: watchdog stops (payloads keep running)");
      break;
    }
    const time_t now = time(0);
    for (int i = 0; i < 2; ++i) {
      comp* c = &comps[i];
      struct stat st;
      const int has_pid = stat(c->pidfile, &st) == 0;
      const pid_t p = read_pid(c->pidfile);
      if (has_pid && alive(p)) {
        if (!c->want) {
          /* A later send may start Soloist for the first time or restart a stopped input. */
          c->want = 1;
          c->failures = 0;
          c->next_try = 0;
          c->started = now;
        }
        c->running = 1;
        if (c->failures && now - c->started > 600) c->failures = 0; /* stable for 10 min */
        continue;
      }
      if (!c->want) continue;
      if (!has_pid && c->running) { /* it removed its own PID file: stopped on purpose */
        L("%s stopped on purpose (quit file): not restarting", c->name);
        c->want = 0;
        c->running = 0;
        continue;
      }
      if (now < c->next_try) continue;
      c->running = 0;
      if (c->failures >= MAX_RESTARTS) {
        c->want = 0;
        c->running = 0;
        L("%s keeps crashing (%d start attempts without 10 stable minutes): not restarting it again; see its log", c->name, c->failures);
        notify(c == &comps[1]
               ? "Radio 305: Soloist keeps crashing, so it was stopped (see /data/soloist/slx.log)"
               : "Radio 305: the radio keeps crashing, so it was stopped (see /data/radio305/radio305.log)");
        continue;
      }
      L("%s is down%s: restarting (attempt %d)", c->name, has_pid ? " (crashed)" : "", c->failures + 1);
      const int k = c->failures < 5 ? c->failures : 5;
      c->failures++;
      /* Backoff applies to crashes too, even when the restart itself succeeds. */
      start_comp(c);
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
