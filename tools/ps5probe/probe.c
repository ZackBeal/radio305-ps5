// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// ps5probe: can the PS5 host Soloist the way we plan? Three console-only questions:
//  1. Can a payload map ~24 MB and execute code from it (Soloist's code segment)?
//  2. Does a payload's own thread-local block (PT_TLS) of Soloist's exact size and
//     alignment land at the same %fs offset Soloist's code expects, in every thread?
//  3. Can a supervisor ptrace another payload, stop it at system-call entry and
//     emulate a raw Linux syscall (Soloist's one startup mmap)?
// Results: /data/ps5probe/probe.log (and the target's /data/ps5probe/target.log).
// Touches only its own process and the target payload it starts itself.
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <machine/reg.h>
#include <machine/sysarch.h>
#include <time.h>
#include <unistd.h>

#include <ps5/kernel.h>

#define DIR "/data/ps5probe"
static FILE* g_log;
static void L(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char b[512];
  vsnprintf(b, sizeof b, fmt, ap);
  va_end(ap);
  printf("[ps5probe] %s\n", b);
  if (g_log) {
    fprintf(g_log, "%s\n", b);
    fflush(g_log);
  }
}

// ---------------------------------------------------------------- fault recovery
static sigjmp_buf g_jb;
static volatile int g_armed;
static void on_fault(int sig, siginfo_t* si, void* uc) {
  (void)uc;
  if (g_armed) {
    g_armed = 0;
    L("    fault: signal %d at %p", sig, si ? si->si_addr : 0);
    siglongjmp(g_jb, 1);
  }
  _exit(99);
}
static void arm_faults(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = on_fault;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &sa, 0);
  sigaction(SIGBUS, &sa, 0);
  sigaction(SIGILL, &sa, 0);
}

// ---------------------------------------------------------------- 1. executable memory
static const uint8_t kRet42[] = {0xb8, 0x2a, 0x00, 0x00, 0x00, 0xc3};  // mov eax,42; ret
#define BIG (24u << 20)

static int call_at(uint8_t* p) {
  int r = -1;
  g_armed = 1;
  if (!sigsetjmp(g_jb, 1)) {
    r = ((int (*)(void))p)();
    g_armed = 0;
  }
  return r;
}

static void test_exec(void) {
  L("1. executable memory (%u MB, code at start and end)", BIG >> 20);
  struct {
    const char* name;
    int how;
  } m[] = {{"mmap RWX", 0}, {"mmap RW + mprotect RX", 1}, {"mmap RW + kernel_mprotect RX", 2},
           {"mmap RW + kernel_mprotect RWX", 3}};
  for (unsigned i = 0; i < sizeof m / sizeof m[0]; ++i) {
    const int prot0 = m[i].how == 0 ? (PROT_READ | PROT_WRITE | PROT_EXEC) : (PROT_READ | PROT_WRITE);
    uint8_t* p = mmap(0, BIG, prot0, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED) {
      L("  %-32s mmap failed: errno %d", m[i].name, errno);
      continue;
    }
    memcpy(p, kRet42, sizeof kRet42);
    memcpy(p + BIG - 4096, kRet42, sizeof kRet42);
    int rc = 0;
    if (m[i].how == 1) rc = mprotect(p, BIG, PROT_READ | PROT_EXEC) ? errno : 0;
    if (m[i].how == 2) rc = kernel_mprotect(getpid(), (intptr_t)p, BIG, PROT_READ | PROT_EXEC);
    if (m[i].how == 3) rc = kernel_mprotect(getpid(), (intptr_t)p, BIG, PROT_READ | PROT_WRITE | PROT_EXEC);
    const int a = call_at(p), b = call_at(p + BIG - 4096);
    L("  %-32s protect rc %d, call start -> %d, call end -> %d  %s", m[i].name, rc, a, b,
      a == 42 && b == 42 ? "OK" : "no");
    munmap(p, BIG);
  }
}

// ---------------------------------------------------------------- 2. thread-local block
// Soloist: PT_TLS memsz 0x558, align 0x20, initial data 0x50 bytes.
static __thread uint8_t tblk[0x558] __attribute__((aligned(32))) = {0x5A, 0xA5};
static uintptr_t tp(void) {
  uintptr_t v;
  __asm__ volatile("mov %%fs:0, %0" : "=r"(v));
  return v;
}
static void* tls_thread(void* arg) {
  intptr_t* out = arg;
  out[0] = (intptr_t)(tp() - (uintptr_t)&tblk[0]);
  out[1] = tblk[0] | (tblk[1] << 8);
  return 0;
}
static void test_tls(void) {
  L("2. thread-local block (expect offset 0x560 = roundup(0x558, 0x20), template 0xa55a)");
  g_armed = 1;
  if (sigsetjmp(g_jb, 1)) {
    L("  TLS access faulted: payload TLS not set up");
    return;
  }
  const intptr_t off = (intptr_t)(tp() - (uintptr_t)&tblk[0]);
  const int tmpl = tblk[0] | (tblk[1] << 8);
  g_armed = 0;
  intptr_t t[2] = {0, 0};
  pthread_t th;
  pthread_create(&th, 0, tls_thread, t);
  pthread_join(th, 0);
  L("  main thread: tp-&blk = 0x%lx, template 0x%x", (long)off, tmpl);
  L("  new thread:  tp-&blk = 0x%lx, template 0x%x  %s", (long)t[0], (int)t[1],
    off == 0x560 && t[0] == 0x560 && tmpl == 0xa55a && t[1] == 0xa55a ? "OK" : "differs");
}


// ---------------------------------------------------------------- 2b. thread pointer details
static int try_rdfsbase(uint64_t* v) {
  g_armed = 1;
  if (sigsetjmp(g_jb, 1)) return -1;
  __asm__ volatile("rdfsbase %0" : "=r"(*v));
  g_armed = 0;
  return 0;
}
static int try_wrfsbase_same(void) {
  uint64_t b = 0;
  if (sysarch(AMD64_GET_FSBASE, &b)) return -2;
  g_armed = 1;
  if (sigsetjmp(g_jb, 1)) return -1;
  __asm__ volatile("wrfsbase %0" ::"r"(b));  // writes the value it already has
  g_armed = 0;
  return 0;
}
static double now_s(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}
static void test_tp(void) {
  L("2b. thread pointer");
  uint64_t fsb = 0, rd = 0;
  const int ga = sysarch(AMD64_GET_FSBASE, &fsb);
  L("  sysarch GET_FSBASE rc %d -> 0x%llx; %%fs:0 = 0x%llx", ga, (unsigned long long)fsb,
    (unsigned long long)tp());
  const int r1 = try_rdfsbase(&rd);
  L("  rdfsbase: %s 0x%llx", r1 ? "NOT allowed (SIGILL)" : "allowed", (unsigned long long)rd);
  const int r2 = try_wrfsbase_same();
  L("  wrfsbase (same value): %s", r2 == 0 ? "allowed" : r2 == -1 ? "NOT allowed (SIGILL)" : "sysarch failed");
  int sr = sysarch(AMD64_SET_FSBASE, &fsb);
  L("  sysarch SET_FSBASE (same value): rc %d errno %d", sr, sr ? errno : 0);
  const double t0 = now_s();
  for (int i = 0; i < 100000; ++i) sysarch(AMD64_GET_FSBASE, &rd);
  L("  sysarch round trip: %.2f us", (now_s() - t0) * 10.0);
  L("  &tblk = %p, &tblk - fsbase = %lld", (void*)&tblk[0], (long long)((uintptr_t)&tblk[0] - fsb));
  g_armed = 1;
  if (!sigsetjmp(g_jb, 1)) {
    const uint64_t* q = (const uint64_t*)fsb;
    L("  fsbase words: %llx %llx %llx %llx %llx %llx %llx %llx", (unsigned long long)q[0],
      (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3], (unsigned long long)q[4],
      (unsigned long long)q[5], (unsigned long long)q[6], (unsigned long long)q[7]);
    g_armed = 0;
  }
}

// ---------------------------------------------------------------- 3. ptrace supervisor
extern const uint8_t target_elf[];
extern const uint8_t target_elf_end[];
__asm__(".section .rodata\n.global target_elf\n.global target_elf_end\n.balign 16\n"
        "target_elf:\n.incbin \"" TARGET_ELF_PATH "\"\ntarget_elf_end:\n.previous\n");

static int send_target(void) {
  int s = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_port = htons(9021);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (s < 0 || connect(s, (struct sockaddr*)&a, sizeof a)) return -1;
  const size_t n = (size_t)(target_elf_end - target_elf);
  size_t off = 0;
  while (off < n) {
    ssize_t w = write(s, target_elf + off, n - off);
    if (w <= 0) break;
    off += (size_t)w;
  }
  close(s);
  return off == n ? 0 : -1;
}

static int wait_stop(pid_t pid) {
  int st = 0;
  if (waitpid(pid, &st, 0) != pid) return -1;
  return WIFSTOPPED(st) ? 0 : -1;
}

static void test_ptrace(void) {
  L("3. ptrace supervisor (target payload makes raw Linux syscall 9 = mmap)");
  unlink(DIR "/target.pid");
  if (send_target()) {
    L("  could not send target to elfldr on 127.0.0.1:9021");
    return;
  }
  pid_t pid = -1;
  for (int i = 0; i < 50 && pid < 0; ++i) {
    usleep(100000);
    FILE* f = fopen(DIR "/target.pid", "r");
    if (f) {
      if (fscanf(f, "%d", &pid) != 1) pid = -1;
      fclose(f);
    }
  }
  if (pid < 0) {
    L("  target did not start");
    return;
  }
  L("  target pid %d", pid);

  const pid_t me = getpid();
  const uint64_t authid0 = kernel_get_ucred_authid(me);
  uint8_t caps0[16];
  kernel_get_ucred_caps(me, caps0);
  int raised = 0;
  if (ptrace(PT_ATTACH, pid, 0, 0)) {
    L("  PT_ATTACH as payload: errno %d; retrying with debugger authid + all caps", errno);
    static const uint8_t allcaps[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    kernel_set_ucred_authid(me, 0x4800000000010003ull);
    kernel_set_ucred_caps(me, allcaps);
    raised = 1;
    if (ptrace(PT_ATTACH, pid, 0, 0)) {
      L("  PT_ATTACH still failed: errno %d", errno);
      goto out;
    }
  }
  if (wait_stop(pid)) {
    L("  attach: no stop");
    goto out;
  }
  L("  attached%s", raised ? " (with raised credentials)" : "");

  L("  sizeof(struct reg) = %zu", sizeof(struct reg));
  int seen = 0, patched = 0;
  for (int stops = 0; stops < 600 && seen < 4; ++stops) {
    if (ptrace(PT_TO_SCE, pid, (caddr_t)1, 0) || wait_stop(pid)) {
      L("  PT_TO_SCE/wait failed: errno %d (target gone?)", errno);
      goto done;
    }
    struct reg r;
    struct ptrace_lwpinfo li;
    memset(&li, 0, sizeof li);
    ptrace(PT_LWPINFO, pid, (caddr_t)&li, sizeof li);
    if (ptrace(PT_GETREGS, pid, (caddr_t)&r, 0)) {
      L("  PT_GETREGS failed: errno %d", errno);
      goto done;
    }
    if (r.r_rsi != 24576) continue;  // not the target's raw call
    ++seen;
    const uint64_t* w = (const uint64_t*)&r;
    L("  [%d] entry: lwp flags 0x%x code %d; rax %llx rdi %llx rsi %llx rdx %llx r10 %llx rip %llx rflags %llx",
      seen, li.pl_flags, (int)li.pl_syscall_code, (unsigned long long)r.r_rax, (unsigned long long)r.r_rdi,
      (unsigned long long)r.r_rsi, (unsigned long long)r.r_rdx, (unsigned long long)r.r_r10,
      (unsigned long long)r.r_rip, (unsigned long long)r.r_rflags);
    char hex[600];
    int o = 0;
    for (size_t k = 0; k < sizeof r / 8 && o < 560; ++k) o += snprintf(hex + o, sizeof hex - o, "%llx ", (unsigned long long)w[k]);
    L("      raw: %s", hex);
    if (ptrace(PT_TO_SCX, pid, (caddr_t)1, 0) || wait_stop(pid)) {
      L("  PT_TO_SCX/wait failed: errno %d", errno);
      goto done;
    }
    memset(&li, 0, sizeof li);
    ptrace(PT_LWPINFO, pid, (caddr_t)&li, sizeof li);
    ptrace(PT_GETREGS, pid, (caddr_t)&r, 0);
    L("  [%d] exit:  lwp flags 0x%x; rax %llx rflags %llx rip %llx", seen, li.pl_flags,
      (unsigned long long)r.r_rax, (unsigned long long)r.r_rflags, (unsigned long long)r.r_rip);
    if (seen >= 2) {  // calls 2..4: patch only the result
      r.r_rax = 0x7e57;
      r.r_rflags &= ~1ul;
      const int sr = ptrace(PT_SETREGS, pid, (caddr_t)&r, 0);
      L("  [%d] exit patched to rax=0x7e57 CF=0 (SETREGS rc %d)", seen, sr);
      ++patched;
    }
  }
done:
  L("  saw %d target calls, patched %d", seen, patched);
  ptrace(PT_DETACH, pid, (caddr_t)1, 0);
  L("  detached; see target.log");
out:
  if (raised) {
    kernel_set_ucred_authid(me, authid0);
    kernel_set_ucred_caps(me, caps0);
  }
}

int main(void) {
  mkdir(DIR, 0777);
  g_log = fopen(DIR "/probe.log", "w");
  L("ps5probe start, fw 0x%08x, pid %d", kernel_get_fw_version(), getpid());
  arm_faults();
  (void)test_exec;  /* passed in probe 1 */
  test_tls();
  test_tp();
  test_ptrace();
  L("done");
  if (g_log) fclose(g_log);
  return 0;
}
