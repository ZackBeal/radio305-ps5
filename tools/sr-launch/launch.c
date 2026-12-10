// sr-launch.elf: start the Spotify-radio stack in order and keep it running.
//
//   /data/sr/payloads/spotify-radio.elf  the radio payload
//   /data/sr/payloads/slx.elf            the Soloist loader (port/slx)
//
// 1. spotify-radio.elf, unless its PID file names a live process; wait for the file.
// 2. slx.elf, the same way (/data/soloist/slx.pid).
// 3. Watch: a PID file whose process is gone means a crash -> restart it, with
//    backoff. No PID file means it was stopped on purpose (quit file): leave it.
// Touch /data/sr/quit to stop the watchdog (the payloads keep running).
// Log: /data/sr/launch.log
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <time.h>
#include <unistd.h>

#define DIR "/data/sr"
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

static int send_elf(const char* path) {
  FILE* f = fopen(path, "rb");
  if (!f) { L("missing %s", path); return -1; }
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  char* data = malloc((size_t)n);
  if (!data || fread(data, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(data); return -1; }
  fclose(f);
  int s = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_port = htons(9021);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int rc = -1;
  if (s >= 0 && connect(s, (struct sockaddr*)&a, sizeof a) == 0) {
    long off = 0;
    while (off < n) {
      const ssize_t w = write(s, data + off, (size_t)(n - off));
      if (w <= 0) break;
      off += w;
    }
    rc = off == n ? 0 : -1;
  }
  if (s >= 0) close(s);
  free(data);
  L("sent %s (%ld bytes): %s", path, n, rc ? "FAILED" : "ok");
  return rc;
}

typedef struct {
  const char* name;
  const char* elf;
  const char* pidfile;
  int failures;
  time_t next_try, started;
  int running; /* seen alive since our last (re)start */
  int want;    /* keep it running; cleared when it stops itself (removes its PID file) */
} comp;

static int start_comp(comp* c) {
  unlink(c->pidfile);
  if (send_elf(c->elf)) return -1;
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

int main(void) {
  mkdir(DIR, 0777);
  struct stat ls;
  if (stat(DIR "/launch.log", &ls) == 0 && ls.st_size > 256 * 1024) rename(DIR "/launch.log", DIR "/launch.log.1");
  g_log = fopen(DIR "/launch.log", "a"); /* keep history: restarts are what we want to see (one old copy) */
  unlink(DIR "/quit");
  L("sr-launch start (pid %d)", getpid());

  comp comps[2] = {
      {"spotify-radio", DIR "/payloads/spotify-radio.elf", "/data/spotify-radio/pid", 0, 0, 0, 0, 1},
      {"slx (Soloist)", DIR "/payloads/slx.elf", "/data/soloist/slx.pid", 0, 0, 0, 0, 1},
  };
  /* 1 + 2: start what isn't running */
  for (int i = 0; i < 2; ++i) {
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

  /* 3. watch */
  static const int backoff[] = {5, 15, 30, 60, 120, 300};
  for (;;) {
    sleep(5);
    if (access(DIR "/quit", F_OK) == 0) {
      unlink(DIR "/quit");
      L("quit file seen: watchdog stops (payloads keep running)");
      break;
    }
    const time_t now = time(0);
    for (int i = 0; i < 2; ++i) {
      comp* c = &comps[i];
      if (!c->want) continue;
      struct stat st;
      const int has_pid = stat(c->pidfile, &st) == 0;
      const pid_t p = read_pid(c->pidfile);
      if (has_pid && alive(p)) {
        c->running = 1;
        if (c->failures && now - c->started > 600) c->failures = 0; /* stable for 10 min */
        continue;
      }
      if (!has_pid && c->running) { /* it removed its own PID file: stopped on purpose */
        L("%s stopped on purpose (quit file): not restarting", c->name);
        c->want = 0;
        c->running = 0;
        continue;
      }
      if (now < c->next_try) continue;
      c->running = 0;
      L("%s is down%s: restarting (attempt %d)", c->name, has_pid ? " (crashed)" : "", c->failures + 1);
      const int k = c->failures < 5 ? c->failures : 5;
      c->failures++;
      c->next_try = start_comp(c) ? now + backoff[k] : 0;
    }
  }
  if (g_log) fclose(g_log);
  return 0;
}
