<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 ZackBeal -->

# signal-context-test

Native `SA_SIGINFO`/`ucontext` check for issue #1: does signal delivery
report the expected signum, fault RIP/RSP, and register contents, and
does the SDK's assumed `ucontext_t` layout match the native headers?

## Native tests

Two assembly fault sites in `fault_sites.S` load sentinel values into
caller-saved registers and record entry `rsp`, then fault:

1. `UD2` → `SIGILL` at `sct_fault_ud2_insn`.
2. Load from an own `mmap(PROT_NONE)` page → `SIGSEGV` at
   `sct_fault_load_insn`. There `r11` holds **page+8** (`lea 8(%rdi),%r11`)
   and the faulting load is `mov -8(%r11),%rax`, so the effective fault
   address is exactly the page while the register value stays distinct
   from the page address itself — `si_addr`/fault-address metadata (an
   `mc_addr`-style word) holds the page, `r11` holds page+8. That
   distinction matters: a decoded field reading the page value is not
   evidence it is `r11`. UD2 still loads the `r11` sentinel.

The `SA_SIGINFO | SA_ONSTACK` handler (its `sa_mask` blocks
SIGILL/SIGSEGV/SIGBUS during delivery) guards the armed flag before
dereferencing `siginfo`/`ucontext`, records signum,
`si_signo`/`si_code`/`si_addr`, and context registers (Linux `REG_*`,
FreeBSD `mc_*`; PS5 `SCT_TARGET_PS5` verified byte offsets, below) into
lock-free atomic static storage, then
`siglongjmp`s if armed, else `_exit`s nonzero. The driver prints
expected-vs-actual per check: signum agreement, `si_code`
hardware-fault category by platform symbol (`ILL_ILLOPC`/`ILL_ILLOPN`
for UD2 — Linux reports `ILL_ILLOPN=2`, raw value printed — plus
`ILL_PRVOPC`, guarded by `#ifdef ILL_PRVOPC`, where headers define it:
FreeBSD/PS5 maps `#UD` (`T_PRIVINFLT`) to `ILL_PRVOPC(5)`, and a live
PS5 FW 4.03 `ud2` delivered `si_code=5`);
`SEGV_MAPERR`/`SEGV_ACCERR` for the load), context RIP == fault
symbol, context RSP == assembly capture and off the altstack while the
handler local is on it, sentinel registers (these validate the
ucontext layout; no field offsets are asserted), and `si_addr` ==
fault page for the load only (SIGILL `si_addr` is printed, not
asserted). `sizeof(ucontext_t)` and header-derived RIP/RSP/RAX offsets
are printed informationally for comparing SDK layouts.

### Bounded prefix observation (informational only)

A native PS5 run showed the SDK-header `uc_mcontext` decoding does not
match the sentinel registers (e.g. the field read as RAX yielded the RDI
sentinel). A subsequent **live PS5 FW 4.03 capture proved** the native
layout: `uc_mcontext` starts at byte offset **64 (0x40)** from the start
of the handler's third argument, **exactly +48** from the FreeBSD SDK
`ucontext_t` layout. Verified absolute byte offsets from that start are:
`mc_rdi=72`, `mc_rsi=80`, `mc_rdx=88`, `mc_rcx=96`, `mc_r8=104`,
`mc_r9=112`, `mc_rax=120`, `mc_r10=144`, `mc_r11=152`, `mc_addr=200`,
`mc_rip=224`, `mc_rsp=248`. Under `SCT_TARGET_PS5`, `record_context()`
therefore takes `const void *vctx` and reads those exact offsets first —
before the non-PS5 FreeBSD `mc_*` branch — by async-signal-safe byte-wise
`volatile unsigned char` little-endian loads (no alignment/aliasing UB,
no `memcpy`/stdio). Linux (`REG_*`) and non-PS5 FreeBSD (`mc_*`) decoding
are unchanged. A field reading the fault page may still be
fault-address metadata (`mc_addr`) rather than `r11` (hence LOAD's
page+8 above). This test therefore also gathers bounded evidence, without
changing any assertion:

- **Capture bounds.** After the armed guard, the handler first checks
  the third argument with the same guard used before *both* the prefix
  capture and the typed `record_context()` decode: it must be non-NULL
  and the complete fixed **512-byte** span must lie inside this test's
  own 64 KiB `altstack_mem` allocation, tested by subtraction
  (`addr >= base`, then `addr-base <= size-512`) so no pointer addition
  can wrap. This is only the test's own allocation/stack memory — there
  is no arbitrary scan, no fallback to a shorter prefix, and no read at
  all (by either reader) when the guard fails; the context records then
  get the `UINTPTR_MAX` unavailable sentinel so the register checks FAIL
  as before, and the capture status records NULL vs outside-altstack.
- **Copy.** On guard success the handler reads the prefix byte-wise
  through `volatile unsigned char` (no `memcpy`/library calls, no
  alignment assumption) and assembles each qword by shifts into
  preallocated atomic storage, recording capture-success status only
  after all 64 qwords are stored. The handler stays async-signal-safe:
  same armed/mask guards, same lock-free stores, `siglongjmp` as before.
- **Search (outside the handler).** The driver searches *only those
  captured qwords* for values this test establishes deterministically:
  the per-test sentinels (LOAD searches the eight it loads plus
  `r11`=page+8 — the r11 sentinel is not loaded there — and separately
  matches the page itself as `fault_page`),
  the fault-site RIP symbol, and the assembly entry RSP. It prints, per
  value, the match count and byte offsets **only** (no raw frame dump,
  no unmatched contents, nothing outside the 512-byte prefix): `UNIQUE`
  (exactly one), `AMBIGUOUS` (>1), `MISSING` (0), or `NOT_CAPTURED`
  (guard rejected; nothing was searched). Absent/duplicate is explicitly
  inconclusive and never extends the scan.
- **Cross-test postcheck.** `capture_consistency` compares, for the
  common sentinel registers plus `r11` (distinct expected values:
  UD2 sentinel vs LOAD page+8), the fault RIP (distinct per test) and
  the assembly RSP, the unique offset in UD2 vs LOAD: equal →
  `CONSISTENT_UNIQUE_OFFSET`, different → `UNIQUE_OFFSET_MISMATCH`,
  anything else → `INCONCLUSIVE`. Informational only.
- **What a unique offset means — and does not.** It means: on that
  build/platform, that known value sits at that byte offset from the
  start of the handler's third-argument object within the captured
  prefix. Consistent unique offsets for the same presumed slot across
  both faults are evidence worth testing as a hypothesis; they are not
  proof of field identity (a value can coincide, live in metadata, or
  be stale) and never a guessed decoder. These lines are labelled
  `capture_obs[informational]` / `capture_consistency[informational]`,
  never touch the failure count, and can never turn the original
  decoder assertions' FAIL into a PASS — a host `RESULT: PASS` means
  the host decoder checks passed *and* this report was printed, two
  different claims.

**Native follow-up / PS5 status.** The live PS5 FW 4.03 capture above
(+64 `uc_mcontext`, `ILL_PRVOPC(5)` for `ud2`) is the verified mapping
this PS5 branch now encodes. Run this same binary on the PS5
(compile-only SDK build below; the user runs it) to confirm the
*original* decoder assertions pass unchanged against those offsets and
that `capture_consistency` reports the same unique offsets for both
faults. The bounded 512-byte capture and its `capture_consistency`
postcheck remain informational only, behind the same altstack guard and
`UINTPTR_MAX` sentinel path; they never affect `RESULT`. No
production/slx auto-detection or decoder change is made in this test.
If the native third argument is not on our altstack, the report will say
`NOT_CAPTURED` — that is also a result (inconclusive), not a licence to
widen the read.

Signal masks: the original mask is preserved at startup; per test the
handled signals are blocked around recovery setup/arming
(`sigsetjmp(...,1)` saves that blocked mask, restored by `siglongjmp`),
then the testing mask (original with handled signals unblocked) is
applied before the fault and reapplied by the driver after recovery.
A failed mask operation counts as a failure and no fault runs. The
16-byte-aligned 64 KiB altstack is validated against the platform
`MINSIGSTKSZ` (runtime on Linux) and queried back (base/size/flags)
after installation; any mismatch fails setup. `SIGBUS` gets the
recorder too, so its delivery would FAIL readably rather than kill the
run. Prior handlers/altstack/mask are restored and the page unmapped;
a failed restore/unmap counts as a failure. Exit is nonzero on any
mismatch, setup failure, or cleanup failure. The banner and final
RESULT line name the target: Linux host, FreeBSD native, or PS5
SDK-target (`SCT_TARGET_PS5`, defined by `build.sh` for `TARGET=ps5`).

## Limitations

Native process only. It does not exercise guest/host FS-base switching
(FS = x86 FS register / TLS base), the slx production crash handler, or
prove a shadow-sync (or signal-context/crash-handling) fix. This test's
PS5 branch encodes the live-verified +64 layout above; no slx or
production-decoder change is made here, and any such change still needs
a native run confirming the unchanged decoder assertions (above).

## Build (compile only)

```sh
export OUT=/outside/the/repo/host
bash tools/signal-context-test/build.sh
"$OUT/signal-context-test"   # host run

OUT=/outside/the/repo/ps5 TARGET=ps5 PS5_PAYLOAD_SDK=/path/to/sdk \
  bash tools/signal-context-test/build.sh   # PS5 compile check only
```

`OUT` is required and must be outside the repo. `TARGET=ps5` uses
`$PS5_PAYLOAD_SDK/bin/prospero-clang` with `-lkernel` (SDK C runtime);
the sources call no `kernel_*` APIs.

Files: `signal_context.c` (driver/handler), `fault_sites.S` (fault
sites), `sct_sentinels.h` (shared sentinels), `build.sh`.
