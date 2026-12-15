/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 ZackBeal */
/*
 * Controlled fault sites for signal_context.c (x86_64, AT&T syntax).
 *
 * ABI contract, when entered by a normal SysV call:
 *   - Only caller-saved registers (rax, rcx, rdx, rsi, rdi, r8-r11) are
 *     written. Callee-saved registers (rbx, rbp, r12-r15) are untouched and
 *     rsp is never modified, so the functions preserve the ABI exactly as a
 *     normal leaf function may clobber caller-saved registers.
 *   - sct_last_entry_rsp receives the entry rsp (address of the return
 *     slot). rsp does not change between entry and the fault instruction,
 *     so the interrupted context's rsp must equal that captured value.
 *   - The single instruction after each *_insn label is the intended fault;
 *     the signal context RIP must equal that label's address.
 *   - The "ret" after each fault instruction is reached only if a handler
 *     wrongly returns into the faulting instruction stream. The handler in
 *     signal_context.c never does (it siglongjmps away or _exits), so the
 *     functions have no reachable normal return in practice. If reached,
 *     stack balance is still correct and the only effect is a garbage rax,
 *     which a void caller ignores.
 *
 * Sentinel expectations per test (see sct_sentinels.h):
 *   - UD2: rax, rcx, rdx, rsi, rdi, r8-r11 all hold their sentinels.
 *   - Load: rax, rcx, rdx, rsi, rdi, r8, r9, r10 hold their sentinels; r11
 *     holds fault_address+8 (lea 8(%rdi),%r11 before rdi is overwritten
 *     with its sentinel) and the faulting load uses -8(%r11), so the
 *     effective address is exactly the argument page while the
 *     register value page+8 stays distinct from the page address
 *     itself (si_addr / any fault-address metadata word).
 */
#include "sct_sentinels.h"

	.text

	.globl	sct_fault_ud2
	.globl	sct_fault_ud2_insn
	.type	sct_fault_ud2, @function
sct_fault_ud2:
	mov	%rsp, sct_last_entry_rsp(%rip)
	movabs	$SCT_SENTINEL_RDI, %rdi
	movabs	$SCT_SENTINEL_RSI, %rsi
	movabs	$SCT_SENTINEL_RDX, %rdx
	movabs	$SCT_SENTINEL_RCX, %rcx
	movabs	$SCT_SENTINEL_R8, %r8
	movabs	$SCT_SENTINEL_R9, %r9
	movabs	$SCT_SENTINEL_R10, %r10
	movabs	$SCT_SENTINEL_R11, %r11
	movabs	$SCT_SENTINEL_RAX, %rax
	.globl	sct_fault_ud2_insn
sct_fault_ud2_insn:
	ud2
	ret
	.size	sct_fault_ud2, .-sct_fault_ud2

	.globl	sct_fault_load
	.globl	sct_fault_load_insn
	.type	sct_fault_load, @function
sct_fault_load:
	mov	%rsp, sct_last_entry_rsp(%rip)
	lea	8(%rdi), %r11		/* page+8; verified as context r11 */
	movabs	$SCT_SENTINEL_RDI, %rdi
	movabs	$SCT_SENTINEL_RSI, %rsi
	movabs	$SCT_SENTINEL_RDX, %rdx
	movabs	$SCT_SENTINEL_RCX, %rcx
	movabs	$SCT_SENTINEL_R8, %r8
	movabs	$SCT_SENTINEL_R9, %r9
	movabs	$SCT_SENTINEL_R10, %r10
	movabs	$SCT_SENTINEL_RAX, %rax
	.globl	sct_fault_load_insn
sct_fault_load_insn:
	mov	-8(%r11), %rax		/* effective address: the page itself */
	ret
	.size	sct_fault_load, .-sct_fault_load

	.section .note.GNU-stack,"",@progbits

	.data
	.balign	8
	.globl	sct_last_entry_rsp
sct_last_entry_rsp:
	.quad	0
