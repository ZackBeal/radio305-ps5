/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 ZackBeal */
# Evict hook stub (src/game/evict_hook.*): the game's station "reception" flag is set for our
# target station just before the game's own predicate runs.
#
# Two entries, one per vtable slot the hook owns; both then call common(rdi = emitter,
# rsi = station):
#   veh_entry   (+0x00): the veh predicate's slot; its original is state +0x08
#   port_entry  (+0x10): the port predicate's slot; its original is state +0x10
#
# Position independent, placed at block + 0x38600 in a 0x100-byte (256-byte) reserved slot. The
# generated stub is about 97 bytes of code; the rest of the slot is padding up to the state record
# (EvictShared) at +0x100 from the stub (block + 0x38700), so the lea below reaches it with a
# fixed offset. build.sh emits the code only (~97 bytes); the state is written by the host.
#
# Seqlock: state seq is odd while the host changes the fields. The stub passes through on odd,
# and re-reads seq after the target check (with lfence) so a change in between also passes.
# Only rax, r10, r11 and the flags are clobbered; rbx is saved around the body; every argument
# and callee-saved register, xmm0..15 and rsp come back unchanged.
.intel_syntax noprefix
.text
.globl veh_entry
.globl port_entry
.globl common
.globl state
veh_entry:
    lea     r10, [rip + state]
    mov     r11, qword ptr [r10 + 0x08]     # vehOrig
    jmp     common
.org 0x10
port_entry:
    lea     r10, [rip + state]
    mov     r11, qword ptr [r10 + 0x10]     # portOrig
    jmp     common

common:
    test    rsi, rsi
    jz      pass                            # no station: the game's own predicate
    mov     eax, dword ptr [r10 + 0x34]     # s1 = seq
    test    al, 1
    jnz     pass                            # the host is updating the state: pass through
    cmp     dword ptr [r10 + 0x30], 0       # enabled
    jz      pass
    cmp     rsi, qword ptr [r10 + 0x18]     # targetStation
    jne     pass
    push    rbx
    mov     ebx, dword ptr [r10 + 0x28]     # assetOff
    mov     rbx, qword ptr [rsi + rbx]      # the station's asset id
    cmp     rbx, qword ptr [r10 + 0x20]     # targetAsset
    jne     pop_pass
    lfence
    cmp     eax, dword ptr [r10 + 0x34]     # seq unchanged since s1: the reads above are good
    jne     pop_pass
    # The reception store happens after the seqlock re-check. A concurrent host disarm or retarget
    # can land between the check and the store; the store still targets the already-validated live
    # station pointer rsi, which is harmless while the station is alive.
    mov     ebx, dword ptr [r10 + 0x2C]     # receptionOff
    mov     dword ptr [rsi + rbx], 0x3f800000   # reception = 1.0f
pop_pass:
    pop     rbx
pass:
    jmp     r11

end_code:
.org 0x100
state:
magic:          .quad 0x0000003154435645    # +0x00 "EVCT1\0\0\0" (written by the host)
vehOrig:        .quad 0                     # +0x08 immutable once installed
portOrig:       .quad 0                     # +0x10 immutable once installed
targetStation:  .quad 0                     # +0x18 seqlock-protected
targetAsset:    .quad 0                     # +0x20 seqlock-protected
assetOff:       .long 0                     # +0x28 immutable once installed
receptionOff:   .long 0                     # +0x2C immutable once installed
enabled:        .long 0                     # +0x30 seqlock-protected: 0 or 1
seq:            .long 0                     # +0x34 seqlock: even = stable, odd = updating
