// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
/*
 * Native SA_SIGINFO/ucontext diagnostic (issue #1 prep), in its own
 * process (guest/host FS-base switching is out of scope here; FS is the
 * x86 FS register / TLS base). It generates two deliberate faults:
 *
 *   1. UD2            -> SIGILL, fault RIP at sct_fault_ud2_insn
 *   2. load from an   -> SIGSEGV (SIGBUS, if a platform delivered that,
 *      mmap(PROT_NONE)    instead would be recorded and reported as a
 *      page               mismatch, never silently accepted)
 *
 * For each delivery it checks the handler's signum argument against
 * si_signo and the expected signal, the hardware-fault si_code category
 * (by platform symbol, never by numeric assumption), the fault RIP and
 * saved rsp against the assembly fault sites, sentinel caller-saved
 * registers in the ucontext, and that the handler ran on the alternate
 * stack while the interrupted rsp did not. si_addr is asserted only for
 * the memory fault, where its semantics are defined; for SIGILL it is
 * recorded and printed without assuming platform semantics.
 *
 * Evidence gathering only: after the armed guard, the handler also tries
 * to capture a fixed 512-byte prefix of its third argument, but only if
 * that whole span lies inside this test's own altstack allocation (see
 * capture_prefix_bounded). The driver then searches those captured
 * qwords for known values and prints match counts/offsets. That report
 * is informational only: it never replaces, softens, or satisfies the
 * decoder-based assertions above, and it never affects RESULT.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <inttypes.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <ucontext.h>

#include "sct_sentinels.h"

/* Explicit build target for the banner and final RESULT line. SCT_TARGET_PS5
 * is defined by build.sh for TARGET=ps5; the host build is Linux or FreeBSD. */
#if defined(SCT_TARGET_PS5)
#define SCT_TARGET_NAME "PS5 SDK-target"
#elif defined(__linux__)
#define SCT_TARGET_NAME "Linux host"
#elif defined(__FreeBSD__)
#define SCT_TARGET_NAME "FreeBSD native"
#else
#define SCT_TARGET_NAME "unknown"
#endif

/*
 * Record storage is written from the handler. Ordinary volatile stores are
 * not universally async-signal-safe for arbitrary values, so the uintptr/int
 * record fields are C11 lock-free atomics (seq_cst stores/loads are single
 * instructions on the supported x86_64 targets, no libatomic needed). The
 * compile-time assertions require lock-free int/pointer-sized atomics where
 * the headers advertise them; main also runtime-checks atomic_is_lock_free.
 */
#if defined(ATOMIC_UINTPTR_LOCK_FREE)
_Static_assert(ATOMIC_UINTPTR_LOCK_FREE == 2,
	       "uintptr_t atomics must be lock-free (ATOMIC_UINTPTR_LOCK_FREE==2)");
#endif
#if defined(ATOMIC_INT_LOCK_FREE)
_Static_assert(ATOMIC_INT_LOCK_FREE == 2,
	       "int atomics must be lock-free (ATOMIC_INT_LOCK_FREE==2)");
#endif
_Static_assert(sizeof(_Atomic uintptr_t) == sizeof(uintptr_t),
	       "_Atomic uintptr_t must be uintptr_t-sized (no libatomic helpers)");

/* Fault sites in fault_sites.S. */
extern void sct_fault_ud2(void);
extern void sct_fault_load(const void *addr);
extern const unsigned char sct_fault_ud2_insn;
extern const unsigned char sct_fault_load_insn;
extern volatile uint64_t sct_last_entry_rsp;

/* Bounded third-argument observation (informational only; see header).
 * The altstack storage is defined here, before the handler, because the
 * handler's bounds guard compares the third argument against this exact
 * allocation before dereferencing it for either the prefix capture or the
 * typed ucontext decode. main still validates and installs it before any
 * signal can be delivered. */
#define SCT_CAPTURE_PREFIX_LEN 512u
#define SCT_CAPTURE_QWORDS (SCT_CAPTURE_PREFIX_LEN / 8u)
#define SCT_CAPTURE_NOT_CAPTURED 0
#define SCT_CAPTURE_OK 1
#define SCT_CAPTURE_NULL_VCTX 2
#define SCT_CAPTURE_OUTSIDE_ALTSTACK 3

/* 16-byte aligned, enough for the handler frame on every supported
 * platform provided it validates against MINSIGSTKSZ in main (64 KiB). */
static _Alignas(16) unsigned char altstack_mem[64 * 1024];

_Static_assert(sizeof(altstack_mem) >= SCT_CAPTURE_PREFIX_LEN,
	       "altstack must hold the full capture prefix");
_Static_assert(SCT_CAPTURE_PREFIX_LEN % 8u == 0,
	       "capture prefix must be a whole number of qwords");

/*
 * Recorded delivery. Written only by the handler (lock-free atomic stores,
 * which is all an async-signal-safe handler may do besides siglongjmp /
 * _exit) and read by the driver only after siglongjmp, or after the fault
 * path fell through, so there is no concurrent access in practice; atomics
 * keep the handler stores well-defined regardless. All fields that the
 * driver reads after a siglongjmp live in static storage: locals the
 * driver modifies between sigsetjmp and siglongjmp would be indeterminate
 * after the jump (C11 7.13.2.1), which is exactly why g_returned and the
 * armed word are globals, not automatics.
 */
static _Atomic uintptr_t rec_rip;
static _Atomic uintptr_t rec_rsp;
static _Atomic uintptr_t rec_rax;
static _Atomic uintptr_t rec_rcx;
static _Atomic uintptr_t rec_rdx;
static _Atomic uintptr_t rec_rsi;
static _Atomic uintptr_t rec_rdi;
static _Atomic uintptr_t rec_r8;
static _Atomic uintptr_t rec_r9;
static _Atomic uintptr_t rec_r10;
static _Atomic uintptr_t rec_r11;
static _Atomic uintptr_t rec_si_addr;
static _Atomic uintptr_t rec_handler_stack; /* address of a handler local */
static _Atomic int rec_seen;
static _Atomic int rec_signum_arg;
static _Atomic int rec_si_signo;
static _Atomic int rec_si_code;
static _Atomic int rec_armed;
/* Captured prefix qwords and capture status (see header). Written by the
 * handler only after the altstack bounds guard passes; otherwise the
 * status records why, and the words stay as record_reset left them. */
static _Atomic uintptr_t rec_capture_words[SCT_CAPTURE_QWORDS];
static _Atomic int rec_capture_status;
static _Atomic int g_returned; /* fault fn returned: always a bug */
static sigjmp_buf rec_env;

/*
 * Signal-mask bookkeeping (driver only, never touched by the handler).
 * This is a single-threaded native tool, so sigprocmask (process mask ==
 * the only thread's mask) is sufficient; no pthread_sigmask needed. The
 * original mask at startup is preserved in sct_original_mask and restored
 * on every cleanup path in main. sct_testing_mask is the original mask
 * with the handled signals unblocked, so a deliberate fault delivers even
 * if the parent blocked SIGILL/SIGSEGV/SIGBUS. Per test the handled set is
 * blocked around record_reset/sigsetjmp/arming, then the testing mask is
 * applied just before the fault; sigsetjmp(...,1) saves the blocked mask
 * and siglongjmp restores it, after which the driver reapplies the testing
 * mask (see run_ud2/run_load).
 */
static sigset_t sct_handled_mask;
static sigset_t sct_original_mask;
static sigset_t sct_testing_mask;
static int sct_mask_initialized;

static int mask_block_handled(void)
{
	return sigprocmask(SIG_BLOCK, &sct_handled_mask, NULL);
}

static int mask_apply_testing(void)
{
	return sigprocmask(SIG_SETMASK, &sct_testing_mask, NULL);
}

static int mask_apply_original(void)
{
	return sigprocmask(SIG_SETMASK, &sct_original_mask, NULL);
}

static void record_reset(void)
{
	atomic_store_explicit(&rec_rip, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_rsp, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_rax, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_rcx, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_rdx, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_rsi, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_rdi, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_r8, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_r9, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_r10, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_r11, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_si_addr, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_handler_stack, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_seen, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_signum_arg, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_si_signo, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_si_code, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_armed, 0, memory_order_seq_cst);
	atomic_store_explicit(&rec_capture_status, SCT_CAPTURE_NOT_CAPTURED,
			      memory_order_seq_cst);
	{
		size_t i;

		for (i = 0; i < SCT_CAPTURE_QWORDS; i++)
			atomic_store_explicit(&rec_capture_words[i], 0,
					      memory_order_seq_cst);
	}
	atomic_store_explicit(&g_returned, 0, memory_order_seq_cst);
}

/*
 * Bounds guard for the handler's third argument, checked before ANY
 * dereference of it (prefix capture and typed decode alike): non-NULL,
 * and the complete fixed prefix span inside this test's own altstack
 * allocation. Subtraction form only (addr >= base first, then
 * offset <= size - prefix_len): no pointer addition that could wrap,
 * no read at all if the span is outside or only partly inside, and no
 * fallback to a shorter prefix. Pure integer compares; async-safe.
 */
static int third_arg_span_ok(const void *vctx)
{
	uintptr_t begin;
	uintptr_t base;
	uintptr_t offset;

	if (vctx == NULL)
		return 0;
	begin = (uintptr_t)vctx;
	base = (uintptr_t)(const void *)altstack_mem;
	if (begin < base)
		return 0;
	offset = begin - base;
	return offset <= (uintptr_t)(sizeof(altstack_mem) -
				     SCT_CAPTURE_PREFIX_LEN);
}

#if defined(SCT_TARGET_PS5)
/*
 * Live PS5 FW 4.03 capture proved uc_mcontext starts at byte offset 64
 * (0x40) in the handler's third argument, exactly +48 from the FreeBSD
 * SDK ucontext_t layout. Verified absolute byte offsets from the start
 * of that object: mc_rdi=72, mc_rsi=80, mc_rdx=88, mc_rcx=96, mc_r8=104,
 * mc_r9=112, mc_rax=120, mc_r10=144, mc_r11=152, mc_addr=200, mc_rip=224,
 * mc_rsp=248. Read byte-wise through volatile unsigned char and assembled
 * little-endian by shifts: no alignment/aliasing UB, no memcpy/stdio or
 * any other library call, so this stays async-signal-safe. The caller has
 * already applied third_arg_span_ok() to the whole 512-byte prefix.
 */
static uintptr_t sct_ps5_load_u64le(const void *vctx, size_t offset)
{
	const volatile unsigned char *bytes =
		(const volatile unsigned char *)vctx;
	uintptr_t word = 0;
	unsigned j;

	for (j = 0; j < 8u; j++)
		word |= (uintptr_t)bytes[offset + j] << (8u * j);
	return word;
}
#endif

static void record_context(const void *vctx)
{
	uintptr_t rip, rsp, rax, rcx, rdx, rsi, rdi, r8, r9, r10, r11;

#if defined(SCT_TARGET_PS5)
	rdi = sct_ps5_load_u64le(vctx, 72u);
	rsi = sct_ps5_load_u64le(vctx, 80u);
	rdx = sct_ps5_load_u64le(vctx, 88u);
	rcx = sct_ps5_load_u64le(vctx, 96u);
	r8 = sct_ps5_load_u64le(vctx, 104u);
	r9 = sct_ps5_load_u64le(vctx, 112u);
	rax = sct_ps5_load_u64le(vctx, 120u);
	r10 = sct_ps5_load_u64le(vctx, 144u);
	r11 = sct_ps5_load_u64le(vctx, 152u);
	rip = sct_ps5_load_u64le(vctx, 224u);
	rsp = sct_ps5_load_u64le(vctx, 248u);
#elif defined(__linux__)
	const ucontext_t *uc = (const ucontext_t *)vctx;

	rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
	rsp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
	rax = (uintptr_t)uc->uc_mcontext.gregs[REG_RAX];
	rcx = (uintptr_t)uc->uc_mcontext.gregs[REG_RCX];
	rdx = (uintptr_t)uc->uc_mcontext.gregs[REG_RDX];
	rsi = (uintptr_t)uc->uc_mcontext.gregs[REG_RSI];
	rdi = (uintptr_t)uc->uc_mcontext.gregs[REG_RDI];
	r8 = (uintptr_t)uc->uc_mcontext.gregs[REG_R8];
	r9 = (uintptr_t)uc->uc_mcontext.gregs[REG_R9];
	r10 = (uintptr_t)uc->uc_mcontext.gregs[REG_R10];
	r11 = (uintptr_t)uc->uc_mcontext.gregs[REG_R11];
#elif defined(__FreeBSD__)
	const ucontext_t *uc = (const ucontext_t *)vctx;

	rip = (uintptr_t)uc->uc_mcontext.mc_rip;
	rsp = (uintptr_t)uc->uc_mcontext.mc_rsp;
	rax = (uintptr_t)uc->uc_mcontext.mc_rax;
	rcx = (uintptr_t)uc->uc_mcontext.mc_rcx;
	rdx = (uintptr_t)uc->uc_mcontext.mc_rdx;
	rsi = (uintptr_t)uc->uc_mcontext.mc_rsi;
	rdi = (uintptr_t)uc->uc_mcontext.mc_rdi;
	r8 = (uintptr_t)uc->uc_mcontext.mc_r8;
	r9 = (uintptr_t)uc->uc_mcontext.mc_r9;
	r10 = (uintptr_t)uc->uc_mcontext.mc_r10;
	r11 = (uintptr_t)uc->uc_mcontext.mc_r11;
#else
#error "signal-context-test: unsupported platform (need Linux REG_* or FreeBSD mc_* ucontext)"
#endif
	atomic_store_explicit(&rec_rip, rip, memory_order_seq_cst);
	atomic_store_explicit(&rec_rsp, rsp, memory_order_seq_cst);
	atomic_store_explicit(&rec_rax, rax, memory_order_seq_cst);
	atomic_store_explicit(&rec_rcx, rcx, memory_order_seq_cst);
	atomic_store_explicit(&rec_rdx, rdx, memory_order_seq_cst);
	atomic_store_explicit(&rec_rsi, rsi, memory_order_seq_cst);
	atomic_store_explicit(&rec_rdi, rdi, memory_order_seq_cst);
	atomic_store_explicit(&rec_r8, r8, memory_order_seq_cst);
	atomic_store_explicit(&rec_r9, r9, memory_order_seq_cst);
	atomic_store_explicit(&rec_r10, r10, memory_order_seq_cst);
	atomic_store_explicit(&rec_r11, r11, memory_order_seq_cst);
}

/*
 * Bounded prefix capture, called by the handler only after the armed
 * guard and only when third_arg_span_ok already passed. Bytes are read
 * one at a time through volatile unsigned char (no memcpy or any library
 * call, no alignment assumption) and assembled little-endian-style by
 * explicit shifts into each qword, stored atomically. Success is
 * recorded only after every qword is stored; the guard is re-checked
 * here so this function's contract does not depend on the caller.
 */
static void capture_prefix_bounded(const void *vctx)
{
	const volatile unsigned char *bytes;
	size_t i;

	if (vctx == NULL) {
		atomic_store_explicit(&rec_capture_status,
				      SCT_CAPTURE_NULL_VCTX,
				      memory_order_seq_cst);
		return;
	}
	if (!third_arg_span_ok(vctx)) {
		atomic_store_explicit(&rec_capture_status,
				      SCT_CAPTURE_OUTSIDE_ALTSTACK,
				      memory_order_seq_cst);
		return;
	}
	bytes = (const volatile unsigned char *)vctx;
	for (i = 0; i < SCT_CAPTURE_QWORDS; i++) {
		uintptr_t word = 0;
		unsigned j;

		for (j = 0; j < 8u; j++)
			word |= (uintptr_t)bytes[i * 8u + j] << (8u * j);
		atomic_store_explicit(&rec_capture_words[i], word,
				      memory_order_seq_cst);
	}
	atomic_store_explicit(&rec_capture_status, SCT_CAPTURE_OK,
			      memory_order_seq_cst);
}

/*
 * Async-signal-safe handler: lock-free atomic stores into preallocated
 * statics, then siglongjmp to the armed recovery point. The sa_mask blocks
 * all handled signals (SIGILL/SIGSEGV/SIGBUS) during the handler, so it
 * cannot re-enter. No logging, allocation, locking or SDK/libc calls other
 * than siglongjmp/_exit. rec_armed is guarded first, before info/vctx are
 * dereferenced at all: if no recovery point is armed, there is nowhere
 * safe to go, so _exit nonzero without touching the context. The altstack
 * bounds guard (third_arg_span_ok) likewise precedes BOTH the prefix
 * capture and the typed record_context decode of vctx: on guard failure
 * neither reads it, the context records are set to the UINTPTR_MAX
 * unavailable sentinel (so the driver's register checks FAIL), and the
 * capture status records NULL/outside-altstack for the informational
 * report. There is no fallback read of a shorter or other span. A 0 signum
 * is recorded as 0 and reported as a failure by the driver, never
 * normalized. A signal other than the expected one (including SIGBUS
 * where SIGSEGV was expected) is still recorded and recovered when armed,
 * so the driver can print expected-vs-actual instead of the process dying
 * silently; the driver then counts it as a failure.
 */
static void on_signal(int signum, siginfo_t *info, void *vctx)
{
	volatile unsigned char marker;

	if (!atomic_load_explicit(&rec_armed, memory_order_seq_cst))
		_exit(93);
	marker = 0;

	atomic_store_explicit(&rec_handler_stack,
			      (uintptr_t)(const void *)&marker,
			      memory_order_seq_cst);
	atomic_store_explicit(&rec_signum_arg, signum, memory_order_seq_cst);
	if (info != NULL) {
		atomic_store_explicit(&rec_si_signo, info->si_signo,
				      memory_order_seq_cst);
		atomic_store_explicit(&rec_si_code, info->si_code,
				      memory_order_seq_cst);
		atomic_store_explicit(&rec_si_addr,
				      (uintptr_t)(void *)info->si_addr,
				      memory_order_seq_cst);
	} else {
		atomic_store_explicit(&rec_si_signo, -1, memory_order_seq_cst);
		atomic_store_explicit(&rec_si_code, -1, memory_order_seq_cst);
		atomic_store_explicit(&rec_si_addr, UINTPTR_MAX,
				      memory_order_seq_cst);
	}
	if (third_arg_span_ok(vctx)) {
		capture_prefix_bounded(vctx);
		record_context(vctx);
	} else {
		/* No dereference of vctx on this path, by either reader. */
		atomic_store_explicit(&rec_capture_status,
				      vctx == NULL ? SCT_CAPTURE_NULL_VCTX
				      : SCT_CAPTURE_OUTSIDE_ALTSTACK,
				      memory_order_seq_cst);
		atomic_store_explicit(&rec_rip, UINTPTR_MAX,
				      memory_order_seq_cst);
		atomic_store_explicit(&rec_rsp, UINTPTR_MAX,
				      memory_order_seq_cst);
		atomic_store_explicit(&rec_rax, UINTPTR_MAX,
				      memory_order_seq_cst);
		atomic_store_explicit(&rec_rcx, UINTPTR_MAX,
				      memory_order_seq_cst);
		atomic_store_explicit(&rec_rdx, UINTPTR_MAX,
				      memory_order_seq_cst);
		atomic_store_explicit(&rec_rsi, UINTPTR_MAX,
				      memory_order_seq_cst);
		atomic_store_explicit(&rec_rdi, UINTPTR_MAX,
				      memory_order_seq_cst);
		atomic_store_explicit(&rec_r8, UINTPTR_MAX,
				      memory_order_seq_cst);
		atomic_store_explicit(&rec_r9, UINTPTR_MAX,
				      memory_order_seq_cst);
		atomic_store_explicit(&rec_r10, UINTPTR_MAX,
				      memory_order_seq_cst);
		atomic_store_explicit(&rec_r11, UINTPTR_MAX,
				      memory_order_seq_cst);
	}
	atomic_store_explicit(&rec_seen, 1, memory_order_seq_cst);
	atomic_store_explicit(&rec_armed, 0, memory_order_seq_cst);
	siglongjmp(rec_env, 1);
	/* not reached */
	_exit(94);
}
static int failures;

static void check_u64(const char *test, const char *field, uint64_t expected, uint64_t actual)
{
	int ok = expected == actual;

	printf("%s %-28s expected=0x%016" PRIx64 " actual=0x%016" PRIx64 " %s\n",
	       test, field, expected, actual, ok ? "ok" : "FAIL");
	if (!ok)
		failures++;
}

static void check_bool(const char *test, const char *field, int expected, int actual)
{
	printf("%s %-28s expected=%d actual=%d %s\n", test, field, expected, actual,
	       expected == actual ? "ok" : "FAIL");
	if (expected != actual)
		failures++;
}

static int in_altstack(uintptr_t addr, uintptr_t base, size_t size)
{
	/* Subtraction form: base+size could wrap; addr-base cannot once
	 * addr >= base (short-circuit), so this is overflow-safe. */
	if (size == 0)
		return 0;
	return addr >= base && (addr - base) < (uintptr_t)size;
}

/* Header-derived offsets are diagnostic metadata, not assertions about
 * the runtime. The sentinel checks validate the observed context fields. */
static void print_info(void)
{
	printf("sizeof(ucontext_t)=%zu\n", sizeof(ucontext_t));
#if defined(__linux__)
#define SCT_OFFSET(name, reg) \
	printf("offsetof " #name "=%zu\n", offsetof(ucontext_t, uc_mcontext.gregs[reg]))
	SCT_OFFSET(rip, REG_RIP);
	SCT_OFFSET(rsp, REG_RSP);
	SCT_OFFSET(rax, REG_RAX);
#elif defined(__FreeBSD__)
#define SCT_OFFSET(name, reg) \
	printf("offsetof " #name "=%zu\n", offsetof(ucontext_t, uc_mcontext.reg))
	SCT_OFFSET(rip, mc_rip);
	SCT_OFFSET(rsp, mc_rsp);
	SCT_OFFSET(rax, mc_rax);
#endif
#undef SCT_OFFSET
	printf("fault sites: ud2_insn=%p load_insn=%p\n",
	       (const void *)&sct_fault_ud2_insn, (const void *)&sct_fault_load_insn);
}

/* Checks common to both deliveries. expect_r11 is the sentinel for UD2 and
 * page+8 for the load test (the fault site sets r11 = addr+8 and faults
 * via -8(r11), so the effective fault address is the page while r11 stays
 * distinct from si_addr / any fault-address metadata word). */
static void check_delivery(const char *test, int expected_signum, uint64_t expect_r11,
			   uintptr_t alt_base, size_t alt_size)
{
	int seen = atomic_load_explicit(&rec_seen, memory_order_seq_cst);
	int signum_arg = atomic_load_explicit(&rec_signum_arg,
					      memory_order_seq_cst);
	int si_signo = atomic_load_explicit(&rec_si_signo, memory_order_seq_cst);
	int returned = atomic_load_explicit(&g_returned, memory_order_seq_cst);
	uintptr_t ctx_rsp = atomic_load_explicit(&rec_rsp, memory_order_seq_cst);
	uintptr_t handler_stack = atomic_load_explicit(&rec_handler_stack,
						       memory_order_seq_cst);

	check_bool(test, "handler_seen", 1, seen != 0);
	/* Signum 0 fails all three signum checks below (expected is never 0). */
	check_u64(test, "handler_signum_arg", (uint64_t)expected_signum,
		  (uint64_t)(int64_t)signum_arg);
	check_u64(test, "si_signo", (uint64_t)expected_signum,
		  (uint64_t)(int64_t)si_signo);
	check_u64(test, "signum_arg==si_signo", (uint64_t)(int64_t)si_signo,
		  (uint64_t)(int64_t)signum_arg);
	check_bool(test, "fault_fn_did_not_return", 1, returned == 0);
	check_u64(test, "ctx_rsp==asm_entry_rsp", (uint64_t)sct_last_entry_rsp,
		  (uint64_t)ctx_rsp);
	check_bool(test, "ctx_rsp_not_on_altstack", 0,
		   in_altstack(ctx_rsp, alt_base, alt_size));
	check_bool(test, "handler_local_on_altstack", 1,
		   in_altstack(handler_stack, alt_base, alt_size));
	check_u64(test, "reg_rax", (uint64_t)SCT_SENTINEL_RAX,
		  (uint64_t)atomic_load_explicit(&rec_rax, memory_order_seq_cst));
	check_u64(test, "reg_rcx", (uint64_t)SCT_SENTINEL_RCX,
		  (uint64_t)atomic_load_explicit(&rec_rcx, memory_order_seq_cst));
	check_u64(test, "reg_rdx", (uint64_t)SCT_SENTINEL_RDX,
		  (uint64_t)atomic_load_explicit(&rec_rdx, memory_order_seq_cst));
	check_u64(test, "reg_rsi", (uint64_t)SCT_SENTINEL_RSI,
		  (uint64_t)atomic_load_explicit(&rec_rsi, memory_order_seq_cst));
	check_u64(test, "reg_rdi", (uint64_t)SCT_SENTINEL_RDI,
		  (uint64_t)atomic_load_explicit(&rec_rdi, memory_order_seq_cst));
	check_u64(test, "reg_r8", (uint64_t)SCT_SENTINEL_R8,
		  (uint64_t)atomic_load_explicit(&rec_r8, memory_order_seq_cst));
	check_u64(test, "reg_r9", (uint64_t)SCT_SENTINEL_R9,
		  (uint64_t)atomic_load_explicit(&rec_r9, memory_order_seq_cst));
	check_u64(test, "reg_r10", (uint64_t)SCT_SENTINEL_R10,
		  (uint64_t)atomic_load_explicit(&rec_r10, memory_order_seq_cst));
	check_u64(test, "reg_r11", expect_r11,
		  (uint64_t)atomic_load_explicit(&rec_r11, memory_order_seq_cst));
}

/*
 * Bounded-prefix observation (informational only, driver side). Searches
 * ONLY the qwords the handler captured, for caller-supplied known values,
 * and prints match count + byte offsets: UNIQUE (1), AMBIGUOUS (>1),
 * MISSING (0), or NOT_CAPTURED (guard rejected the span, nothing read or
 * searched). Absent/duplicate is inconclusive, never a reason to extend
 * the scan. Only offsets of matched known values are printed -- no raw
 * captured bytes and no unmatched contents. Nothing here touches
 * failures: these matches never substitute for the decoder assertions in
 * check_delivery/run_* and can never turn a FAIL into a PASS. Results are
 * kept per test so main can run the cross-test consistency postcheck.
 */
#define SCT_OBS_MAX_TARGETS 16u

struct capture_target {
	const char *name;
	uint64_t value;
};

struct capture_obs_result {
	const char *name;
	uint64_t value;
	size_t matches;
	size_t offset; /* valid only when matches == 1 */
	int searched;
};

static struct capture_obs_result obs_results_ud2[SCT_OBS_MAX_TARGETS];
static struct capture_obs_result obs_results_load[SCT_OBS_MAX_TARGETS];
static size_t obs_count_ud2;
static size_t obs_count_load;

static const char *capture_status_name(int status)
{
	switch (status) {
	case SCT_CAPTURE_OK:
		return "OK";
	case SCT_CAPTURE_NULL_VCTX:
		return "NULL_VCTX";
	case SCT_CAPTURE_OUTSIDE_ALTSTACK:
		return "OUTSIDE_ALTSTACK_OR_INCOMPLETE";
	default:
		return "NOT_CAPTURED";
	}
}

static void print_capture_observations(const char *test,
				       const struct capture_target *targets,
				       size_t ntargets, uintptr_t alt_base,
				       size_t alt_size,
				       struct capture_obs_result *results,
				       size_t *count_out)
{
	int status = atomic_load_explicit(&rec_capture_status,
					  memory_order_seq_cst);
	uint64_t words[SCT_CAPTURE_QWORDS];
	size_t i;

	*count_out = 0;
	printf("%s capture_obs[informational]: status=%s prefix_bytes=%u "
	       "qwords=%u altstack_base=0x%" PRIxPTR " altstack_size=%zu "
	       "searched=captured_qwords_only offsets_only=no_raw_bytes "
	       "not_an_assertion_no_effect_on_RESULT\n",
	       test, capture_status_name(status),
	       (unsigned)SCT_CAPTURE_PREFIX_LEN, (unsigned)SCT_CAPTURE_QWORDS,
	       alt_base, alt_size);
	if (status != SCT_CAPTURE_OK) {
		for (i = 0; i < ntargets && i < SCT_OBS_MAX_TARGETS; i++) {
			results[i].name = targets[i].name;
			results[i].value = targets[i].value;
			results[i].matches = 0;
			results[i].offset = 0;
			results[i].searched = 0;
			printf("%s capture_obs %-24s value=0x%016" PRIx64
			       " matches=not_searched NOT_CAPTURED/inconclusive\n",
			       test, targets[i].name, targets[i].value);
		}
		*count_out = i;
		return;
	}
	for (i = 0; i < SCT_CAPTURE_QWORDS; i++)
		words[i] = (uint64_t)atomic_load_explicit(&rec_capture_words[i],
							  memory_order_seq_cst);
	for (i = 0; i < ntargets && i < SCT_OBS_MAX_TARGETS; i++) {
		size_t offs[SCT_CAPTURE_QWORDS];
		size_t n = 0;
		size_t k;

		for (k = 0; k < SCT_CAPTURE_QWORDS; k++) {
			if (words[k] == targets[i].value)
				offs[n++] = k * 8u;
		}
		results[i].name = targets[i].name;
		results[i].value = targets[i].value;
		results[i].matches = n;
		results[i].offset = n == 1 ? offs[0] : 0;
		results[i].searched = 1;
		printf("%s capture_obs %-24s value=0x%016" PRIx64
		       " matches=%zu %s offsets=",
		       test, targets[i].name, targets[i].value, n,
		       n == 0 ? "MISSING/inconclusive" :
		       n == 1 ? "UNIQUE" : "AMBIGUOUS/inconclusive");
		if (n == 0) {
			printf("none\n");
		} else {
			printf("[");
			for (k = 0; k < n; k++)
				printf("%s%zu", k == 0 ? "" : ",", offs[k]);
			printf("]\n");
		}
	}
	*count_out = i;
}

static const struct capture_obs_result *
find_obs_result(const struct capture_obs_result *results, size_t count,
		const char *name)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (strcmp(results[i].name, name) == 0)
			return &results[i];
	}
	return NULL;
}

static void format_obs_result(const struct capture_obs_result *res,
			      char *buf, size_t buf_len)
{
	if (res == NULL)
		snprintf(buf, buf_len, "ABSENT");
	else if (!res->searched)
		snprintf(buf, buf_len, "NOT_CAPTURED");
	else if (res->matches == 0)
		snprintf(buf, buf_len, "MISSING");
	else if (res->matches == 1)
		snprintf(buf, buf_len, "UNIQUE@%zu", res->offset);
	else
		snprintf(buf, buf_len, "AMBIGUOUS(%zu)", res->matches);
}

/*
 * Cross-test consistency postcheck (informational only). For each pair
 * that names the same presumed slot in both deliveries -- the common
 * sentinel registers, reg_r11 (UD2 sentinel value vs LOAD page+8 value:
 * distinct expected values for the same slot), the fault RIP (distinct
 * per-test insn addresses), and the assembly entry RSP -- it compares
 * the UNIQUE captured offset in UD2 against LOAD. Equal unique offsets
 * are reported CONSISTENT_UNIQUE_OFFSET, differing ones
 * UNIQUE_OFFSET_MISMATCH, and anything missing/ambiguous/not-captured
 * INCONCLUSIVE. This never guesses a decoder layout, never touches
 * failures, and (per the review) no production/slx change may be based
 * on it until a native run yields an unambiguous mapping that the
 * original decoder assertions then confirm.
 */
static void print_capture_consistency(void)
{
	struct obs_pair {
		const char *label;
		const char *ud2_name;
		const char *load_name;
	};
	static const struct obs_pair pairs[] = {
		{ "reg_rax", "sentinel_rax", "sentinel_rax" },
		{ "reg_rcx", "sentinel_rcx", "sentinel_rcx" },
		{ "reg_rdx", "sentinel_rdx", "sentinel_rdx" },
		{ "reg_rsi", "sentinel_rsi", "sentinel_rsi" },
		{ "reg_rdi", "sentinel_rdi", "sentinel_rdi" },
		{ "reg_r8", "sentinel_r8", "sentinel_r8" },
		{ "reg_r9", "sentinel_r9", "sentinel_r9" },
		{ "reg_r10", "sentinel_r10", "sentinel_r10" },
		{ "reg_r11", "sentinel_r11", "reg_r11" },
		{ "fault_rip", "fault_rip_ud2_insn", "fault_rip_load_insn" },
		{ "asm_entry_rsp", "asm_entry_rsp", "asm_entry_rsp" },
	};
	size_t i;

	printf("capture_consistency[informational]: unique-offset mapping "
	       "UD2 vs LOAD; not_a_guessed_decoder no_effect_on_RESULT\n");
	for (i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
		const struct capture_obs_result *u =
			find_obs_result(obs_results_ud2, obs_count_ud2,
					pairs[i].ud2_name);
		const struct capture_obs_result *l =
			find_obs_result(obs_results_load, obs_count_load,
					pairs[i].load_name);
		char ubuf[64], lbuf[64];
		const char *verdict;

		format_obs_result(u, ubuf, sizeof(ubuf));
		format_obs_result(l, lbuf, sizeof(lbuf));
		if (u != NULL && l != NULL && u->searched && l->searched &&
		    u->matches == 1 && l->matches == 1)
			verdict = u->offset == l->offset ?
				"CONSISTENT_UNIQUE_OFFSET" :
				"UNIQUE_OFFSET_MISMATCH";
		else
			verdict = "INCONCLUSIVE";
		printf("capture_consistency %-16s ud2=%-18s load=%-18s %s\n",
		       pairs[i].label, ubuf, lbuf, verdict);
	}
}

static void run_ud2(uintptr_t alt_base, size_t alt_size)
{
	const char *test = "UD2";

#ifdef ILL_PRVOPC
	printf("%s: expected signal=SIGILL(%d) si_code in {ILL_ILLOPC(%d), "
	       "ILL_ILLOPN(%d), ILL_PRVOPC(%d)}; si_addr recorded only "
	       "(SIGILL si_addr semantics not assumed)\n",
	       test, SIGILL, ILL_ILLOPC, ILL_ILLOPN, ILL_PRVOPC);
#else
	printf("%s: expected signal=SIGILL(%d) si_code in {ILL_ILLOPC(%d), "
	       "ILL_ILLOPN(%d)}; si_addr recorded only (SIGILL si_addr "
	       "semantics not assumed)\n",
	       test, SIGILL, ILL_ILLOPC, ILL_ILLOPN);
#endif
	/*
	 * Block handled signals around recovery setup+arming, then apply the
	 * testing mask (original with handled signals unblocked) just before
	 * the fault. sigsetjmp(...,1) saves the blocked mask; siglongjmp in
	 * the handler restores it, and the else branch reapplies the testing
	 * mask. Any mask failure counts as a failure and no fault is run.
	 */
	if (mask_block_handled() != 0) {
		failures++;
		fprintf(stderr, "%s: blocking handled signals failed; fault not run\n",
			test);
		return;
	}
	record_reset();
	if (sigsetjmp(rec_env, 1) == 0) {
		atomic_store_explicit(&rec_armed, 1, memory_order_seq_cst);
		if (mask_apply_testing() != 0) {
			failures++;
			fprintf(stderr, "%s: applying testing mask failed; fault not run\n",
				test);
			atomic_store_explicit(&rec_armed, 0,
					      memory_order_seq_cst);
			return;
		}
		sct_fault_ud2();
		atomic_store_explicit(&rec_armed, 0, memory_order_seq_cst);
		atomic_store_explicit(&g_returned, 1,
				      memory_order_seq_cst); /* fault did not deliver */
		if (mask_apply_testing() != 0) {
			failures++;
			fprintf(stderr, "%s: restoring testing mask failed\n",
				test);
		}
	} else {
		/* siglongjmp restored the blocked mask saved by sigsetjmp. */
		atomic_store_explicit(&rec_armed, 0, memory_order_seq_cst);
		if (mask_apply_testing() != 0) {
			failures++;
			fprintf(stderr, "%s: restoring testing mask after recovery failed\n",
				test);
		}
	}

	check_delivery(test, SIGILL, (uint64_t)SCT_SENTINEL_R11, alt_base, alt_size);
	check_u64(test, "ctx_rip==ud2_insn", (uint64_t)(uintptr_t)&sct_fault_ud2_insn,
		  (uint64_t)atomic_load_explicit(&rec_rip, memory_order_seq_cst));
	/* Hardware invalid-instruction category, by platform symbol. Linux
	 * reports UD2 as ILL_ILLOPN, other platforms as ILL_ILLOPC; either
	 * is the supported category, any other code (even positive) fails.
	 * FreeBSD/PS5 maps #UD (T_PRIVINFLT) to ILL_PRVOPC(5), so accept
	 * ILL_PRVOPC alongside the others where the headers define it.
	 * The raw observed value is printed, not normalized. */
	{
		int si_code = atomic_load_explicit(&rec_si_code,
						   memory_order_seq_cst);
		int code_ok = si_code == ILL_ILLOPC || si_code == ILL_ILLOPN;

#ifdef ILL_PRVOPC
		code_ok = code_ok || si_code == ILL_PRVOPC;
#endif
#ifdef ILL_PRVOPC
		printf("%s si_code_category            actual=%d %s "
		       "(platform symbols ILL_ILLOPC/ILL_ILLOPN/ILL_PRVOPC)\n",
		       test, si_code, code_ok ? "ok" : "FAIL");
#else
		printf("%s si_code_category            actual=%d %s "
		       "(platform symbols ILL_ILLOPC/ILL_ILLOPN)\n",
		       test, si_code, code_ok ? "ok" : "FAIL");
#endif
		if (!code_ok)
			failures++;
	}
	printf("%s si_addr=0x%016" PRIx64 " (informational, not asserted)\n", test,
	       (uint64_t)atomic_load_explicit(&rec_si_addr,
					       memory_order_seq_cst));
	/* Informational only: every value the UD2 fault site establishes,
	 * plus the fault RIP and assembly entry RSP. No effect on failures. */
	{
		const struct capture_target targets[] = {
			{ "sentinel_rax", (uint64_t)SCT_SENTINEL_RAX },
			{ "sentinel_rcx", (uint64_t)SCT_SENTINEL_RCX },
			{ "sentinel_rdx", (uint64_t)SCT_SENTINEL_RDX },
			{ "sentinel_rsi", (uint64_t)SCT_SENTINEL_RSI },
			{ "sentinel_rdi", (uint64_t)SCT_SENTINEL_RDI },
			{ "sentinel_r8", (uint64_t)SCT_SENTINEL_R8 },
			{ "sentinel_r9", (uint64_t)SCT_SENTINEL_R9 },
			{ "sentinel_r10", (uint64_t)SCT_SENTINEL_R10 },
			{ "sentinel_r11", (uint64_t)SCT_SENTINEL_R11 },
			{ "fault_rip_ud2_insn",
			  (uint64_t)(uintptr_t)&sct_fault_ud2_insn },
			{ "asm_entry_rsp", (uint64_t)sct_last_entry_rsp },
		};

		print_capture_observations(test, targets,
					   sizeof(targets) / sizeof(targets[0]),
					   alt_base, alt_size, obs_results_ud2,
					   &obs_count_ud2);
	}
}

static void run_load(const void *page, uintptr_t alt_base, size_t alt_size)
{
	const char *test = "LOAD";

	printf("%s: expected signal=SIGSEGV(%d) si_code in {SEGV_MAPERR(%d), "
	       "SEGV_ACCERR(%d)} si_addr==fault page\n",
	       test, SIGSEGV, SEGV_MAPERR, SEGV_ACCERR);
	/* Same mask sequence as run_ud2: block around setup+arming, testing
	 * mask just before the fault, siglongjmp restores the blocked mask,
	 * driver reapplies the testing mask. Failures are nonzero and no
	 * fault is run if a mask operation fails. */
	if (mask_block_handled() != 0) {
		failures++;
		fprintf(stderr, "%s: blocking handled signals failed; fault not run\n",
			test);
		return;
	}
	record_reset();
	if (sigsetjmp(rec_env, 1) == 0) {
		atomic_store_explicit(&rec_armed, 1, memory_order_seq_cst);
		if (mask_apply_testing() != 0) {
			failures++;
			fprintf(stderr, "%s: applying testing mask failed; fault not run\n",
				test);
			atomic_store_explicit(&rec_armed, 0,
					      memory_order_seq_cst);
			return;
		}
		sct_fault_load(page);
		atomic_store_explicit(&rec_armed, 0, memory_order_seq_cst);
		atomic_store_explicit(&g_returned, 1, memory_order_seq_cst);
		if (mask_apply_testing() != 0) {
			failures++;
			fprintf(stderr, "%s: restoring testing mask failed\n",
				test);
		}
	} else {
		/* siglongjmp restored the blocked mask saved by sigsetjmp. */
		atomic_store_explicit(&rec_armed, 0, memory_order_seq_cst);
		if (mask_apply_testing() != 0) {
			failures++;
			fprintf(stderr, "%s: restoring testing mask after recovery failed\n",
				test);
		}
	}

	/* Expected r11 is page+8 (see fault_sites.S), NOT the page itself:
	 * the page value is separately matched as fault_page below. */
	check_delivery(test, SIGSEGV,
		       (uint64_t)((uintptr_t)page + 8u), alt_base, alt_size);
	check_u64(test, "ctx_rip==load_insn", (uint64_t)(uintptr_t)&sct_fault_load_insn,
		  (uint64_t)atomic_load_explicit(&rec_rip, memory_order_seq_cst));
	/* The one address this test may assert: si_addr semantics for a
	 * synchronous memory fault are defined by POSIX. */
	check_u64(test, "si_addr==fault_page", (uint64_t)(uintptr_t)page,
		  (uint64_t)atomic_load_explicit(&rec_si_addr,
						  memory_order_seq_cst));
	/* Hardware-fault category, by platform symbol only. A SIGBUS or any
	 * other code is recorded above via the signum checks and fails here
	 * instead of being quietly accepted. */
	{
		int si_code = atomic_load_explicit(&rec_si_code,
						   memory_order_seq_cst);
		int code_ok = si_code == SEGV_MAPERR || si_code == SEGV_ACCERR;

		printf("%s si_code_category            actual=%d %s "
		       "(platform symbols SEGV_MAPERR/SEGV_ACCERR)\n",
		       test, si_code, code_ok ? "ok" : "FAIL");
		if (!code_ok)
			failures++;
	}
	/* Informational only. The LOAD fault site establishes rax/rcx/rdx/
	 * rsi/rdi/r8/r9/r10 sentinels and r11 = page+8 (the r11 sentinel is
	 * not loaded, so it is not searched here). The
	 * page address itself is matched separately as fault_page: a word
	 * holding it in the captured prefix may be fault-address metadata
	 * (e.g. an mc_addr-style slot), distinct from the r11 register slot
	 * holding page+8. No effect on failures. */
	{
		const struct capture_target targets[] = {
			{ "sentinel_rax", (uint64_t)SCT_SENTINEL_RAX },
			{ "sentinel_rcx", (uint64_t)SCT_SENTINEL_RCX },
			{ "sentinel_rdx", (uint64_t)SCT_SENTINEL_RDX },
			{ "sentinel_rsi", (uint64_t)SCT_SENTINEL_RSI },
			{ "sentinel_rdi", (uint64_t)SCT_SENTINEL_RDI },
			{ "sentinel_r8", (uint64_t)SCT_SENTINEL_R8 },
			{ "sentinel_r9", (uint64_t)SCT_SENTINEL_R9 },
			{ "sentinel_r10", (uint64_t)SCT_SENTINEL_R10 },
			{ "reg_r11", (uint64_t)((uintptr_t)page + 8u) },
			{ "fault_page", (uint64_t)(uintptr_t)page },
			{ "fault_rip_load_insn",
			  (uint64_t)(uintptr_t)&sct_fault_load_insn },
			{ "asm_entry_rsp", (uint64_t)sct_last_entry_rsp },
		};

		print_capture_observations(test, targets,
					   sizeof(targets) / sizeof(targets[0]),
					   alt_base, alt_size, obs_results_load,
					   &obs_count_load);
	}
}

/* altstack_mem is defined near the top of the file, before the handler
 * whose bounds guard references it. */

static int install_handler(int signum, struct sigaction *saved)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_signal;
	/* Block all handled signals during the handler: no re-entry. */
	if (sigemptyset(&sa.sa_mask) != 0 || sigaddset(&sa.sa_mask, SIGILL) != 0 ||
	    sigaddset(&sa.sa_mask, SIGSEGV) != 0 ||
	    sigaddset(&sa.sa_mask, SIGBUS) != 0) {
		fprintf(stderr, "setup: building sa_mask failed\n");
		return -1;
	}
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	if (sigaction(signum, &sa, saved) != 0) {
		fprintf(stderr, "setup: sigaction(%d) failed\n", signum);
		return -1;
	}
	return 0;
}

int main(void)
{
	struct sigaction saved_ill, saved_segv, saved_bus;
	struct sigaction saved_ill_zero, saved_segv_zero, saved_bus_zero;
	stack_t old_stack, want_stack;
	size_t page_len;
	void *page = MAP_FAILED;
	int setup_failed = 0;
	int installed_ill = 0, installed_segv = 0, installed_bus = 0;
	int altstack_installed = 0;

	if (setvbuf(stdout, NULL, _IOLBF, 0) != 0) {
		fprintf(stderr, "setup: setvbuf(stdout, line-buffered) failed\n");
		setup_failed = 1;
	}
	printf("signal-context-test: target=%s\n", SCT_TARGET_NAME);

	memset(&saved_ill_zero, 0, sizeof(saved_ill_zero));
	memset(&saved_segv_zero, 0, sizeof(saved_segv_zero));
	memset(&saved_bus_zero, 0, sizeof(saved_bus_zero));
	saved_ill = saved_ill_zero;
	saved_segv = saved_segv_zero;
	saved_bus = saved_bus_zero;

	/* Record storage must be lock-free on this target (see asserts). */
	if (!atomic_is_lock_free(&rec_rip) || !atomic_is_lock_free(&rec_armed) ||
	    !atomic_is_lock_free(&rec_capture_words[0]) ||
	    !atomic_is_lock_free(&rec_capture_status)) {
		fprintf(stderr, "setup: record atomics are not lock-free\n");
		setup_failed = 1;
	}

	/*
	 * Preserve the original process/thread mask (single-threaded tool,
	 * so sigprocmask applies to the only thread). Testing mask = original
	 * with handled signals unblocked. Restored on all cleanup paths.
	 */
	sct_mask_initialized = 0;
	if (sigemptyset(&sct_handled_mask) == 0 &&
	    sigaddset(&sct_handled_mask, SIGILL) == 0 &&
	    sigaddset(&sct_handled_mask, SIGSEGV) == 0 &&
	    sigaddset(&sct_handled_mask, SIGBUS) == 0 &&
	    sigprocmask(SIG_SETMASK, NULL, &sct_original_mask) == 0) {
		sct_testing_mask = sct_original_mask;
		if (sigdelset(&sct_testing_mask, SIGILL) == 0 &&
		    sigdelset(&sct_testing_mask, SIGSEGV) == 0 &&
		    sigdelset(&sct_testing_mask, SIGBUS) == 0)
			sct_mask_initialized = 1;
	}
	if (!sct_mask_initialized) {
		fprintf(stderr, "setup: capturing/building signal masks failed\n");
		setup_failed = 1;
	}

	print_info();

	/*
	 * Alternate stack first, so every handler invocation below uses it.
	 * Validate before installing: 16-byte alignment and size at least the
	 * platform MINSIGSTKSZ (runtime sysconf(_SC_SIGSTKSZ) on Linux, where
	 * glibc's MINSIGSTKSZ is itself runtime; constant elsewhere). After
	 * installing, query it back and confirm base/size/flags exactly; any
	 * mismatch fails setup rather than silently accepting a short or
	 * shifted stack.
	 */
	{
		size_t min_sigstksz = 0;
#if defined(__linux__) && defined(_SC_SIGSTKSZ)
		{
			long rt = sysconf(_SC_SIGSTKSZ);

			if (rt > 0)
				min_sigstksz = (size_t)rt;
		}
#endif
		if (min_sigstksz == 0)
			min_sigstksz = (size_t)MINSIGSTKSZ;
		if (((uintptr_t)(void *)altstack_mem & (uintptr_t)15) != 0 ||
		    min_sigstksz == 0 || sizeof(altstack_mem) < min_sigstksz) {
			fprintf(stderr,
				"setup: altstack unsuitable: align=%d size=%zu MINSIGSTKSZ=%zu\n",
				(int)(((uintptr_t)(void *)altstack_mem & (uintptr_t)15) == 0),
				sizeof(altstack_mem), min_sigstksz);
			setup_failed = 1;
		}
	}
	memset(&old_stack, 0, sizeof(old_stack));
	memset(&want_stack, 0, sizeof(want_stack));
	want_stack.ss_sp = altstack_mem;
	want_stack.ss_size = sizeof(altstack_mem);
	want_stack.ss_flags = 0;
	if (!setup_failed && sigaltstack(&want_stack, &old_stack) != 0) {
		fprintf(stderr, "setup: sigaltstack failed\n");
		setup_failed = 1;
	} else if (!setup_failed) {
		stack_t installed;

		altstack_installed = 1;
		memset(&installed, 0, sizeof(installed));
		if (sigaltstack(NULL, &installed) != 0 ||
		    (void *)installed.ss_sp != (void *)altstack_mem ||
		    installed.ss_size != sizeof(altstack_mem) ||
		    installed.ss_flags != 0) {
			fprintf(stderr,
				"setup: sigaltstack query mismatch: sp=%p (want %p) size=%zu (want %zu) flags=%d (want 0)\n",
				(void *)installed.ss_sp, (void *)altstack_mem,
				installed.ss_size, sizeof(altstack_mem),
				(int)installed.ss_flags);
			setup_failed = 1;
		}
	}

	/* SIGBUS gets the same recorder purely so a platform delivering it
	 * for the PROT_NONE read is reported as a mismatch rather than
	 * killing the process without a summary. It is restored below. */
	if (!setup_failed && install_handler(SIGILL, &saved_ill) == 0)
		installed_ill = 1;
	else
		setup_failed = 1;
	if (!setup_failed && install_handler(SIGSEGV, &saved_segv) == 0)
		installed_segv = 1;
	else
		setup_failed = 1;
	if (!setup_failed && install_handler(SIGBUS, &saved_bus) == 0)
		installed_bus = 1;
	else
		setup_failed = 1;

	{
		long ps = sysconf(_SC_PAGESIZE);

		page_len = ps > 0 ? (size_t)ps : 4096;
	}
#if defined(__FreeBSD__)
#define SCT_MAP_ANON MAP_ANON
#else
#define SCT_MAP_ANON MAP_ANONYMOUS
#endif
	if (!setup_failed) {
		page = mmap(NULL, page_len, PROT_NONE,
			    MAP_PRIVATE | SCT_MAP_ANON, -1, 0);
		if (page == MAP_FAILED) {
			fprintf(stderr, "setup: mmap(PROT_NONE) failed\n");
			setup_failed = 1;
		}
	}
#undef SCT_MAP_ANON

	if (setup_failed) {
		failures++;
		printf("setup: FAIL (see stderr above); no fault checks run\n");
	} else {
		printf("altstack: base=%p size=%zu\n", (void *)altstack_mem,
		       sizeof(altstack_mem));
		run_ud2((uintptr_t)altstack_mem, sizeof(altstack_mem));
		run_load(page, (uintptr_t)altstack_mem, sizeof(altstack_mem));
		print_capture_consistency();
	}

	/* Restore prior handlers and stack on every path that got this far,
	 * including setup failures after a partial install. A failed
	 * restore/unmap counts as a failure, so RESULT cannot PASS. */
	if (installed_ill && sigaction(SIGILL, &saved_ill, NULL) != 0) {
		fprintf(stderr, "cleanup: restoring SIGILL handler failed\n");
		failures++;
	}
	if (installed_segv && sigaction(SIGSEGV, &saved_segv, NULL) != 0) {
		fprintf(stderr, "cleanup: restoring SIGSEGV handler failed\n");
		failures++;
	}
	if (installed_bus && sigaction(SIGBUS, &saved_bus, NULL) != 0) {
		fprintf(stderr, "cleanup: restoring SIGBUS handler failed\n");
		failures++;
	}
	if (altstack_installed) {
		int restore_rc;
		stack_t disabled;

		memset(&disabled, 0, sizeof(disabled));
		disabled.ss_flags = SS_DISABLE;
		if (old_stack.ss_sp != NULL && !(old_stack.ss_flags & SS_DISABLE))
			restore_rc = sigaltstack(&old_stack, NULL);
		else
			restore_rc = sigaltstack(&disabled, NULL);
		if (restore_rc != 0) {
			fprintf(stderr, "cleanup: restoring altstack failed\n");
			failures++;
		}
	}
	if (page != MAP_FAILED && munmap(page, page_len) != 0) {
		fprintf(stderr, "cleanup: munmap failed\n");
		failures++;
	}
	/* Restore the preserved original mask on every path reaching here
	 * (setup failures and per-test early returns included; the run_*
	 * functions' testing-mask restores are intermediate only). */
	if (sct_mask_initialized && mask_apply_original() != 0) {
		fprintf(stderr, "cleanup: restoring original signal mask failed\n");
		failures++;
	}

	if (failures == 0)
		printf("RESULT: PASS (all checks, both faults) target=%s\n",
		       SCT_TARGET_NAME);
	else
		printf("RESULT: FAIL (%d check(s) failed) target=%s\n", failures,
		       SCT_TARGET_NAME);
	return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
