/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 ZackBeal */
# Settings-injection entries (AT&T syntax), linked first in .text at image +0
# (settings.ld) and copied to block +SR_OFF_SETTINGS_CODE (settings_abi.h).
#
# Adaptation only: all logic is in settings_stub.c, which follows the SysV ABI
# and preserves callee-saved registers. These entries preserve the registers
# that are live at the patched game functions and keep rsp 16-byte aligned at
# every call (rsp%16 == 8 on entry: the return address was just pushed).

        .section .text.entry,"ax",@progbits
        .globl  settings_tab_populate_entry
        .globl  settings_text_lookup_entry
        .globl  settings_noop_dtor

# Called via E8 rel32 from tab_populate, which was about to call the stock
# enum function with rdi=adder_ctx, rsi=enum_desc, rdx and rcx live
# (r12=settings_mgr). All 4 incoming argument registers are preserved and
# forwarded untouched, with r12 passed as the 5th argument (r8):
#   entry rsp%16==8 -> push rbp 0 -> push r12 8 -> sub $8 0 (aligned for call)
settings_tab_populate_entry:
        pushq   %rbp
        movq    %rsp, %rbp
        pushq   %r12
        subq    $8, %rsp
        movq    %r12, %r8
        call    settings_tab_populate_c
        addq    $8, %rsp
        popq    %r12
        popq    %rbp
        ret

# Jumped to via E9 rel32 from text_lookup with
# rdi,rsi,rdx,rcx,r8,r9 live (rsi = the text hash). The C helper gets
# (hash, &out_orig) and returns NULL on a miss; on a miss we tail-jump to
# the stock function with every argument register restored, so no struct
# offsets are ever hardcoded here:
#   entry rsp%16==8 -> push rbp 0 -> sub $8 (-8(%rbp) = out_orig slot) 8
#   -> 6 pushes (rdi,rsi,rdx,rcx,r8,r9 = 48 B) 8 -> sub $8 0 (aligned for
#   call). The slot sits at -8(%rbp), above the saved argument registers,
#   and is read back after they are restored.
settings_text_lookup_entry:
        pushq   %rbp
        movq    %rsp, %rbp
        subq    $8, %rsp
        pushq   %rdi
        pushq   %rsi
        pushq   %rdx
        pushq   %rcx
        pushq   %r8
        pushq   %r9
        subq    $8, %rsp
        movl    %esi, %edi
        leaq    -8(%rbp), %rsi
        call    settings_text_lookup_c
        addq    $8, %rsp
        popq    %r9
        popq    %r8
        popq    %rcx
        popq    %rdx
        popq    %rsi
        popq    %rdi
        movq    -8(%rbp), %r11
        addq    $8, %rsp
        popq    %rbp
        testq   %rax, %rax
        jnz     1f
        jmp     *%r11
1:      ret

# Provider dtor slot: rows are payload-owned, nothing to release.
settings_noop_dtor:
        ret
