# GTA VI radio: reverse-engineering notes (phase 1)

Game: PPSA38500 v01.002.001 (the eboot file on the PC, `$EBOOT`). Addresses are module-relative; the eboot loads at 0x400000 on FW 4.03, while newer firmwares (e.g. 14.42) relocate the eboot at each start and `NativeSink` queries `GameMemory::imageBase()` at runtime (note: `tools/radio-probe` still uses a fixed 0x400000 base for now). Every item marked **sig** is resolved by `src/game/gta6_signatures.hpp`: run `sigscan EBOOT resolve` after a game update.

Where VI-Patch's source pointed at a place in the game, that was used as a lead only. Every fact here was checked in the executable itself, and no VI-Patch code is used.

## Tools

- `sigscan EBOOT resolve | find PAT | xref VA [N] | calls VA | q VA [N]`. The image has the eboot's 621,613 R_X86_64_RELATIVE relocations applied (base 0), so pointer tables read correctly.
- `tools/sigscan/dis.sh EBOOT VA [BYTES]` gives raw disassembly. The eboot's section headers are bogus and llvm-objdump refuses the file; text is at file offset VA + 0x4000.

## Memory map (program headers)

| VA | Size | Flags | Contents |
|---|---|---|---|
| 0x0 | 0x8F692DC | X only | code (execute-only on the console: a payload can't read it) |
| 0x8F6C000 | 0xF5CEC0 | R | read-only data |
| 0x9ECC000 | 0x5219E0 | RW + RELRO | data that becomes read-only after relocation: **vtables live here** |
| 0xA3F0000 | 0x43D54E8 | RW | data + bss (globals below) |

## Radio manager — **sig** `radio_mgr` = 0xDCEC6C0 (a global pointer)

| Field | Offset | Evidence |
|---|---|---|
| station pointer array | +0x40 **sig** | `[mgr + i*8 + 0x40]` in the station lookup loop (0x7121A2) |
| station count (141) | +0x840 **sig** | the same loop's bound |
| stations on the wheel (22) | +0x964 **sig** | a wheel loop: `cmp r13, [mgr+0x964]` (0x66B0126) |
| current vehicle | +0xF98 **sig** | `mov rax,[mgr+0xF98]; test rax,rax` (0x2DB3932) |
| tuned station | +0xF68 **sig** `radio_mgr.tuned` | `mov rax,[rbx+0xF68]` (0x2CB08A) and `mov [rbx+0xF68],rax` (0x2C8E12), both extracting the disp32 |
| emitter / radio on | +0xF90 / +0x1008 | live diag (2026-12-08); no sig yet |

Both tuned-station sites are in the radio update code, which loads `rbx` from `[radio_mgr]` at
0x2C8B66. The read at 0x2CB08A follows a non-null check on the previous vehicle and a comparison
against the current vehicle; 0x2CB0C0 copies the station pointer into the event passed to
0x173A420. On the update path, 0x2C8E0D calls the station lookup (0x2C83F0, returns the
vehicle's station pointer from +0x1C0 at 0x2C84EE, or NULL), and 0x2C8E12 saves the result.
Each pattern matches once and both resolve to +0xF68, the field already observed following wheel selection.

Station: +0x8 = u16 sound id (Custom/hidden = 52 on the console); +0x368 = asset pointer **sig**. Asset: +0x8 = u32 name hash, +0xC = wheel order. The hidden station's hash is 0xFD094486.

The wheel shows the first `wheel` (+0x964) entries of the list. Unlocking a station therefore means bringing it into that range (with an order after the others) and increasing the count. **Not yet verified in code:** what else (UI table entry, name text) must agree.

## Audio — **sig** `wave_player_vtable` = 0xA395598

- Slot 0 = **GenerateFrame** (0x6049F0), confirmed with relocations applied.
- `GenerateFrame(this)`: `this+0x78` u16 = channel count; `this+0x8+i*2` u16 = channel i's mixer buffer id (0xFFFF = none). Buffer = `[[0xDD42B98]+0x28] + id*0x400`: 256 floats. It zeroes each buffer, then decodes the stream into them: one call = 256 frames per channel.
- `this+0x34` u16 = the station sound id being played **sig** (`wave_player.sound_id`; compared against 0xCC in GenerateFrame).
- Mixer tick: `[[audio_engine]+0x1548]` **sig** (0xE7BB860, +0x1548). Every source of one station (car, portable radio, each channel) in the same tick must get the same 256-frame block.
- Hook plan (ours): replace vtable slot 0 with our function. It calls the original, then, if `this+0x34` == target id, overwrites the channel buffers with the tick's block from our ring. The vtable is in RELRO (read-only at runtime), so the slot write needs kernel/physical-memory writes (phase 3a).

### Audio-hook prerequisites (2026-12-08, from the SDK's crt1.o and VI-Patch's caves.map)

- **Writing read-only / execute-only game pages works with the SDK as is.**
  - `kernel_proc_copyin(pid, …)` first tries `mdbg_copyin`. If that fails, it translates the page (`kernel_proc_getpaddr`) and writes through `KERNEL_ADDRESS_DMAP_BASE` with `kernel_copyin`, a physical write that ignores page protection (VI-Patch's `phys_rw` idea).
  - `kernel_set_vmem_protection(pid, addr, len, prot)` (= `kernel_mprotect`) edits the protection byte of the game's vm_map entry (+0x64) directly.
  - So the RELRO vtable slot can be written. The read side (`kernel_proc_copyout`) should take the same path, which could let a payload read the execute-only code. Both to be confirmed live.
- **The eboot's slack may be occupied.** The text tail 0x8F692DC..0x8F6C000 (11.5 KB) and bss tail 0xE7C54E8..0xE7C8000 overlap areas used by other mods. VI-Patch's block 0xE800000 comes from its own hook (`ownload.asm` in CPad::Update makes the game call mmap).
- **Plan: allocate our own block by calling `mmap` inside the game through ptrace** (attach as a debugger the way `port/slx/sup.c` does, save registers, call libkernel's mmap, catch the return, restore, detach). elfldr loads programs into other processes the same way. If a retail game refuses ptrace, the fallback is a one-shot hook like VI-Patch's.
  - Making it executable: map it RW, set the vm_map entry's protection to RWX with `kernel_set_vmem_protection` before touching the pages, and copy our code in.
  - Our mixer function, its state and the ring all go in that block, so nothing of ours lands in shared caves.
- **Live results (2026-12-08, game running, VI-Patch active), radio-probe modes `hookprep`, `ptrace`, `mmaptest`:**
  - The RELRO vtable slot (0xA795598, holding VI-Patch's hook 0xEC02800) accepted a same-value `kernel_proc_copyin` write and read back unchanged.
  - **Execute-only code is readable** from a payload: GenerateFrame's first 24 bytes match the eboot. So signatures can also be checked live.
  - **ptrace into the game works** (with debugger rights, as in `port/slx/sup.c`): attach, GETREGS, detach, with the game paused 0.4 ms. The stopped thread was in libkernel.
  - **Our own block inside the game:**
    1. Remote `mmap` (FreeBSD 477; 256 KB, RW, ANON|PRIVATE) through a `syscall` instruction in libkernel near the stopped rip, with registers saved and restored and one PT_STEP. Returned 0x20015C000, with the game paused 2.7 ms.
    2. `kernel_set_vmem_protection` changed it from 3 to 7 (RWX).
    3. A 4 KB pattern was written and read back.
    4. Remote `munmap` (73) returned 0.
  - **Both audio-hook prerequisites are met without caves or hooks.**
- **Pass-through hook: works (radio-probe `hooktest`, 2026-12-08 20:44).**
  - 30 bytes in our own ptrace-mmapped block: count all calls; count calls with `[rdi+0x34] == 52`; tail-jump to the old slot 0 (VI-Patch's hook, so VI-Patch kept working).
  - Installed and removed with the game stopped under ptrace.
  - All wave players: 12,000–26,000 calls/s. **Station 52: 188 calls/s = 48000/256, exactly one GenerateFrame per mixer tick for the car radio on Custom.**
  - Uninstalled cleanly and the block freed.
  - (An earlier run ended when the user closed the game: a normal KillApp, not a crash.)
- **OUR MIXER WORKS (radio-probe `mixtest`, 2026-12-08 20:53): the user heard a 440 Hz tone on Custom.**
  - `tools/radio-probe/mixer/mixer.c`: 692 B, freestanding, flat-linked by `build.sh` into `mixer_bin.h`.
  - Block layout (256 KB, remote mmap, RWX): code +0, state +0x1000, float block +0x2000, ring +0x4000 (16384 s16 stereo frames).
  - Each call: run the old slot 0 (VI-Patch's hook, chained), then if `[this+0x34]` == 52 take one 256-frame block per mixer tick (CAS on the tick) and write it as floats into the channel buffers `[[mixer]+0x28] + id*0x400` (**sig** `mixer` 0xDD42B98, `mixer.pool` 0x28). One channel = mono mix.
  - Results: 188 ticks/s, ~48,100 frames/s consumed (real time), **0 underruns in 15 s**. Installed and removed under ptrace; block freed.
- **Next:** wire it into spotify-radio as a `NativeRadioHost`.
  - Feed the ring from the Spotify pipeline instead of the tone.
  - Keep the hook installed while the payload runs, reinstalling after a game restart.
  - Then the station unlock (no VI-Patch), the name write and album art on Custom's own icon.

### No ptrace on the game (2026-12-08) and lessons from VI-Patch (facts only)

- **Plain ptrace ATTACH/DETACH breaks GTA** (radio-probe `glitchtest-attach`, 20 stops): the pause menu no longer loads, resume is slow and animations break until a restart. VI-Patch's notes record the same: a ptrace-made block "worked, but the next save load never finished: the hijacked thread was left broken". **Never stop the game.**
- VI-Patch writes vtable slot 0 **while the game runs**, with an 8-byte physical write (VA→PA, `kernel_copyin` to DMAP). Our `kernel_proc_copyin` does the same (physical fallback).
- VI-Patch's own block: a one-shot loader run by a real game thread (CPad::Update site → text-tail cave) calls libkernel `mmap(0xE800000, 0x40000, 7, MAP_ANON|MAP_PRIVATE|MAP_FIXED|MAP_EXCL, -1, 0)`.
  - The fixed address sits right after the image (nothing mapped from 0xE7C8000 to 0x10000000), so it's in rel32 reach and a restarted payload finds the block.
  - Every page is written once afterwards so the physical write path finds it.
  - Made only once the game has finished starting; prot 7 may be refused (then 3 + kernel_mprotect).
  - Its loader keeps every caller-saved register and runs once (lock cmpxchg on a request word).
- Free space: the text tail is fully claimed (VI-Patch plus HSgod/ViceTuner, LPZ Framegen, rawaim, vice-mod-menu), and the game has **no int3 padding runs >= 32 B**. The data/bss tail has a ~2.3 KB gap 0xE7C56D0–0xE7C6000 not in VI-Patch's map (other mods' data use isn't fully documented: check for zeros, restore after).
- **Plan:**
  1. Bootstrap in that bss gap, with the bss vm entry made RWX by the kernel (unproven: its max protection may forbid execute).
  2. A temporary atomic slot swap, so the audio thread runs it once: libkernel `mmap(MAP_FIXED|MAP_EXCL)` at our own address (e.g. 0xE880000, clear of VI-Patch's 0xE800000–0xE840000), touch the pages, swap back.
     - Done (`BlockMapper`), with fallbacks: 0xE880000, then 0xE8C0000, 0xE900000, 0xE940000. A mapped candidate is reused only if it is ours (tag `SRBLOCK1` + its address at block+0x3F000, or, for blocks from before the tag, our mixer state naming the game's mixer and audio engine); anything else mapped there is skipped untouched; a candidate the game's mmap refuses (MAP_EXCL) moves on to the next.
  3. Mixer into that block.
  - First test: a 6-byte `jmp [old]` in the gap as slot 0 for 10 s.
- **Code runs from the bss gap, no ptrace (radio-probe `bssexec`, 2026-12-09 18:11; VI-Patch not loaded, PS Patch System loaded):**
  - Gap 0xE7C5D00 was all zeros; slot 0 held the game's own GenerateFrame (0x6049F0).
  - `kernel_set_vmem_protection` changed the bss entry from 3 to 7 and it read back 7.
  - 14-byte stub (`lock inc [counter]; jmp [old]`), then slot 0 swapped to it with one live 8-byte write.
  - 275,590 calls in 10 s (25,000–29,000/s): the game executed our code from bss with no fault.
  - Slot restored (checked it still held our stub first), protection restored to 3, stub zeroed. No crash in the kernel log.
  - **Step 1 of the plan is proven.** Next: the bootstrap that has the audio thread call libkernel `mmap` once.
- **Our own block, no ptrace (radio-probe `bootmap`, 2026-12-09 18:21; VI-Patch not loaded):**
  - The eboot imports no `mmap`/`sceKernelMmap` (only direct-memory calls, `sceKernelMprotect`, `sceKernelMunmap`, …). NIDs computed as SHA-1(name + SDK suffix key), checked on `scePadReadState` (stub 0x8F67390).
  - `kernel_dynlib_handle(pid, "libkernel.sprx")` = 0x2001, base 0x800000000; `kernel_dynlib_resolve` gives mmap 0x800012970 (a `jmp` thunk). Cross-check: its `sceKernelMprotect` and `__error` equal the game's GOT slots 0xA3EA9A8 / 0xA3EA5F0.
  - Bootstrap `src/game/boot/boot.s` (256 B) in the bss gap, slot 0 swapped live: **one call after 5.1 ms**, `mmap(0xEC80000, 256 KB, RW, ANON|PRIVATE|FIXED|EXCL)` = 0xEC80000, errno 0; slot restored, bootstrap removed, gap back to 3.
  - Block made RWX by `kernel_set_vmem_protection` (3 → 7); write/read OK in every 64 KB. Left mapped for the mixer. No crash in the kernel log; the user noticed nothing.
  - **Steps 1 and 2 of the plan are proven.** Next: the mixer into 0xEC80000 and slot 0 → mixer, still without ptrace.
- **NATIVE AUDIO, NO PTRACE, NO VI-PATCH (radio-probe `mixnative`, 2026-12-09 18:25): the user heard the 440 Hz tone on the station they were tuned to.**
  - Tuned station = `[radio_mgr+0xF68]` (a station object pointer; u16 sound id at +8): sound id 31, radio on.
  - Mixer image + state + ring written into the bootmap block 0xEC80000, slot 0 swapped live, 15 s, then slot restored (checked first) and the mixer disabled. Block kept.
  - 188 ticks/s (2,628 in 14 s), ~48,000 frames/s, **0 underruns**; 23,000–26,000 slot calls/s. No crash in the kernel log.
  - **The whole audio path is native now:** no ptrace stop, no VI-Patch, no caves in the text. Phase 3b is done.

### Bootstrap fallback windows (task C, static audit)

The writable eboot `PT_LOAD` starts at `0xA3F0000`, has `p_filesz=0x7EE4B6`
and `p_memsz=0x43D54E8`, and uses 0x4000 alignment. Its declared data/bss ends
at `0xE7C54E8` (`image.bss_end`); rounding up gives `0xE7C8000`. The current
window was already tested in that live page (`bssexec` above). The ELF also has
a flags-zero segment starting at `0xE7C54F0` that covers its relocation tables;
its file contents are not evidence of a writable runtime mapping. All candidates
are in the same expected writable tail page and inside the previously noted
`0xE7C56D0..0xE7C6000` gap in VI-Patch's map.

| Order | RVA range (end exclusive) | Offset from `alignUp(bssEnd, 0x100)` |
|---|---|---|
| Existing | `0xE7C5D00..0xE7C5E00` | `0x800` |
| Fallback 1 | `0xE7C5B00..0xE7C5C00` | `0x600` |
| Fallback 2 | `0xE7C5F00..0xE7C6000` | `0xA00` |
| Fallback 3 | `0xE7C5800..0xE7C5900` | `0x300` |

**Evidence for all four ranges (01.002.001):**

- Scanned every byte position in the executable segment for candidate RIP/EIP-relative
  ModR/M `disp32` operands (allowing 0, 1, 2 or 4 bytes after the displacement) and
  rel32 direct calls/jumps/conditional branches. There were zero raw hits into
  these ranges, even before filtering invalid instruction boundaries.
- Scanned all file-backed `PT_LOAD` segments with nonzero permissions for
  unaligned absolute address bytes, both RVA and RVA + `0x400000`. There were zero
  32-bit hits, which also excludes a literal 64-bit pointer at those addresses.
  The 621,619 `DT_RELA` and 730 `DT_JMPREL` records had no additive target or
  overlapping relocation destination in the windows.
- Checked all 69 byte writes in a frame-generation patch set for this build. Neither treating the
  recorded addresses as RVAs nor subtracting the eboot image base produced an
  overlapping write. The patch bytes also had no raw absolute or relative target
  into a candidate, including across adjacent writes in one patch.

**Proposal only:** `gapFor(bssEnd, i)` looks up `{0x800, 0x600, 0xA00, 0x300}`,
adds it to the next 0x100-aligned RVA at or after `bssEnd`, and rejects an out-of-range
index or any full 0x100-byte window that extends past the rounded-up 0x4000 page end.
Try the next window only on pre-write rejection (unreadable or nonzero); do not
try another if publishing the bootstrap has already started. One page's protection
failure is not a reason to try another address in that same page. Re-audit on each
eboot or patch-set update. The static checks exclude direct references in the
checked files; they cannot exclude computed addresses or an unlisted mod. For a
read-only live check with the intended patches active, use `vmwhere` at absolute
`0xEBC5D00` and confirm the mapping also contains all three fallback spans.
Use `peek` with `ebc5b00 100`, `ebc5f00 100`, and `ebc5800 100` on separate lines:
each available fallback should read as 256 zero bytes. Zeroes are necessary but
do not prove that no other code will claim the space later.

### Bootstrap windows outside the bss tail (issue #3, 2026-12-12, static)

**The report:** with a newer build of a frame-generation mod (ps5-fg-ng) loaded, all six
tail windows read as in use and the radio refused ("no free bootstrap window").

**The frame-generation mod claims the whole tail page.** Both builds studied (1.0.0-beta1
207b5bf, 1.0.0-beta5 7fff8bd; facts only, from their data tables) hold:
- a `{0xE7C5500, 0x2B00}` region, i.e. `alignUp(bss_end, 0x100)` to the page end
  `0xE7C8000` (its "spare data": it refuses to write if another tool already uses it);
- a table of known places, `{0xE7C7000, 0x1000}, {0xE7C6000, 0x1000}`, plus tagged
  entries at 0xE7C6000, 0xE7C7000, 0xE7C7200 and 0xE7C72C0;
- in beta5, a placement map for its own pieces, `{0xE7C5520, 0xD0}, {0xE7C5EA0, 0x48},
  {0xE7C56D0, 0x750}, {0xE7C55F0, 0x10}, {0xE7C5F18, 0x10}, {0xE7C5E20, 0x80},
  {0xE7C5EE8, 0x30}, {0xE7C5F28, 0x58}`, and its Settings rows' self-linked list nodes
  0xE7C56E8..0xE7C5EE4 (pointing at the game vtable 0xA291370). Beta5 also reads 8 bytes
  at 0xE7C7F00.

So every tail window can be taken at runtime; static cleanliness in the eboot doesn't help
there. Any further bootstrap place must lie outside that page.

**The RELRO segment's page padding.** The RW segment at 0x9ECC000 (`GNU_RELRO` covers it
fully) has `p_filesz=0x5219E0`, `p_memsz=0x524000`: its last page is mapped and the part
after the file data, **0xA3ED9E0..0xA3F0000** (0x2620 bytes), is zero fill from rounding
to the page. The file data ends with the process parameters (`PT_SCE_PROCPARAM`
0xA3ED980..0xA3ED9E0). Evidence that nothing uses the padding:
- No ModR/M-checked RIP-relative operand or rel32 branch into it. The one raw candidate
  (bytes at 0x2ACEC6) is a `prefetcht1 [rdx+rcx]` at 0x2ACEC6, not a RIP-relative access.
- No aligned 64-bit pointer (RVA or RVA + 0x400000) in any loaded segment; the only raw
  matches lie in the flags-zero segment from 0xE7C54F0 (relocation and symbol tables,
  not mapped).
- No `DT_RELA`/`DT_JMPREL` destination or addend in it.
- None of the 69 byte-write entries in the user's patch set overlaps it (under
  either RVA convention). Neither frame-generation build has a decoded game-address
  operand or placement-table entry targeting this padding. Beta5 has incidental
  unaligned four-byte patterns `0xA3EFD77` (file +0xC8F55) and `0xA3EF000`
  (file +0xC94A6) in non-address data; a raw four-byte search alone is insufficient.

Eight windows, spread over the padding: 0xA3EDC40, 0xA3EDE80, 0xA3EE450, 0xA3EE5C0,
0xA3EEC00, 0xA3EEEC0, 0xA3EF240, 0xA3EE040. While the bootstrap runs, the page
0xA3EC000..0xA3F0000 is made RWX. That page holds 816 `R_X86_64_RELATIVE`
relocation destinations (0xA3EC000..0xA3ED9C8), but no *import/PLT* GOT slots:
`DT_PLTGOT` is 0xA3EA018 and the 730 `DT_JMPREL` slots are below this page.
This does not exclude local GOT-like pointers among the 816 destinations.
`kernel_set_vmem_protection` changes the overlapping **vm_map entry**, not necessarily
only this page; its live entry boundaries and the effect of temporarily allowing writes
and execution in RELRO have not been checked. Protection is restored afterwards on the
successful cleanup path, as for the tail (and can remain changed if cleanup cannot safely
remove the bootstrap). Runtime zero-checks do not prevent a concurrent allocator or mod
from claiming a zero-filled window between the check and the write.

**Wired in (host-tested):** `NativeSink::gapFor(bssEnd, i)`, i = 6..13. They're enabled
when the checked signatures report this image's `bss_end` 0xE7C54E8 and GOT entries
0xA3EA9A8 / 0xA3EA5F0. Those checks are not a cryptographic image identity; a modified
game with matching values still needs a fresh audit. `BlockMapper` tries the tail windows
in order until one is in use, then the RELRO
windows, then the remaining tail windows. That way we don't race another mod for its page.
Every window that isn't free is logged with "read failed" or its first nonzero offset and
qword, so the next report shows what is there.

**Live check still open:** the user's console with the radio only (expected: "using bootstrap
window 0xebc5d00"), then with the frame-generation mod (expected: a tail window logged as in
use, then "using bootstrap window 0xa7edc40", the station playing and frame generation
unaffected).

### The console freezes of 2026-12-09, and the kernel R/W lock
- **Symptom (3 times, each needing a hard power-off):** shortly after spotify-radio started next to VI-Patch and the game, the system shell froze (ShellCore heartbeat, later Shell UI), ftpsrv hung on file commands, payload log files stopped growing, and the kernel log went quiet. The game kept running. The 17:16 run used the old VI-Patch-sink build, so not the native code.
- **Isolation:** VI-Patch alone with the game, fine. spotify-radio alone without the game, fine. Without PS Patch System, spotify-radio's game reads failed at random ("wave player slot 0 unreadable") while radio-probe, single-threaded, read the same address fine.
- **Cause (from the SDK's crt1.o):** `kernel_copyin/out` and everything built on them use one pipe plus an overlapped socket pair per process (`rw_pipe`, `rw_pair`, `pipe_addr`) with **no lock**. Each call points the pipe at a kernel address, then reads or writes through it, so two threads interleaving send one thread's data to the other's address. spotify-radio has two sink threads (native and VI-Patch metadata) doing game I/O concurrently.
- **Fix:** `src/game/kernel_lock.hpp`, one process-wide mutex around every SDK kernel call (`ps5_game_memory.cpp`, `ps5_game_kernel.cpp`). Game memory now calls `mdbg_copyout/in` directly first and the SDK's `kernel_proc_copy*` only as a fallback, with counters logged once a minute.
- **Live (21:09):** **49,721 game-memory accesses in 2.5 min, all through mdbg; 0 through the pipe, 0 failed.** Shell, FTP and kernel log stayed healthy.
- **Native, no VI-Patch, end to end:** `native_station=tuned` took over station sound id 34, the game's mmap gave the block in 4.7 ms, and **the user heard the local song (Dancing Queen) through our mixer.**
- **Stage 1, full set (21:24): Spotify on Custom through our mixer**, with VI-Patch's unlock, label and L3 folders, and Soloist. The user switched folders with L3 and heard Spotify. The shell stayed healthy, and kernel access was 100% mdbg.
  - **Order matters:** VI-Patch checks slot 0 when it installs. If it finds our mixer there, it logs "wave player slot reads ec80000 (want a049f0): other game build, off" and turns its radio side off (no label, no L3). So `sink=native` aiming at Custom waits for VI-Patch's ring (`VipatchSink::ringReady`) before installing, then chains in front of VI-Patch's hook (0xEC02800). `NativeSink::setInstallGate`.
  - VI-Patch's unlock, as a lead for ours: the hidden station is in the list at index 39 even without VI-Patch; VI-Patch changes its flags 0xAAAAA012 → 0xAAAAA002 and order 13500 → 24000 (wheel max 23000), sets the station effect at asset+0x2C 0x0020283C → none (stereo), and gives UI entry 13 the donor icon key (station 0x914C61B6).
  - A reused block that something still calls (another hook chained to us after an earlier run) is refreshed in place, never put in front of that hook.

## Station unlock: the data (radio-probe `stationdump`, 2026-12-09 21:5x, VI-Patch's unlock applied)
- **Hidden flag = bit 0x10 of the byte at asset+1.** Every wheel station has it clear (asset+0 = `…aaaaa00010`, `…aaaaa00210`, `…aaaaa00110`); every hidden one has it set (`…aaaaa01010`, `…01110`, `…01210`, `…41010`). VI-Patch's "flags aaaaa012 → aaaaa002" is the u32 at asset+1.
- Wheel order = u32 asset+0xC (wheel stations 1000…23000 in steps of 1000). VI-Patch sets 24000.
- Station effect = u32 asset+0x2C; `0xFFFFFFFF` = none. The hidden station's 0x0020283C folds it to mono.
- **List:** the wheel shows entries [0, `radio_mgr+0x964`) of the station list. Before the unlock the hidden station was at index 39 with 22 on the wheel; after, at index 22 with 23. Index 23 is The Vault Radio (0x914C61B6: byte+1 0x06, bit 0x10 clear, order 17000, not on the wheel; probably bit 0x04 = locked by story).
- **Our unlock (data only):** clear the bit, order = highest wheel order + 1000, effect = none, move the station pointer to index `wheel` (shifting the entries in between up by one), then wheel count + 1. Do it while the radio wheel is closed (no callback at `radio_mgr+0xD78`).
- **UNLOCK WORKS, NO VI-PATCH (radio-probe `unlocktest`, 2026-12-09 21:39):** in a game session with VI-Patch never loaded (killed, then the game restarted). Before: index 39, wheel 22, byte+1 0x12, order 13500, effect 0x0020283C. After the five writes: wheel 23, list[22] = the hidden station, byte+1 0x02, order 24000, effect none. **The user saw a new station at the end of the wheel: "Thrillbilly Mud Club Radio"**, the hidden station's own name and icon (VI-Patch renames it "Custom"). It is a real in-game station with its own audio, heard near a location in the world: our mixer replaces it everywhere, in-world speakers included. Only the player's own radio would need knowing which wave player belongs to the player's vehicle or phone (to do). The game kept every value unchanged for the 60 s watched. No crash, shell healthy. (The probe's "wheel open" stayed 0 while the user had the wheel open: the callback check needs a second look.)

## Controllers — **sig** `pad0` = 0xE063630, `pad1` = 0xE063BF0 (stride 0x5C0)

- CPad::Update (0x84123B0): `this+0x5B0` = pad handle, then `scePadReadState` (stub 0x8F67390).
- `+0x30` = held buttons, `+0x34` = previous held **sig**.
- **Live (radio-probe, 2026-12-08):** pad 0 is the active controller (pads 1-3 stay 0). Held bits: R2 0x2, L2 0x1, L3 0x200, D-pad right 0x2000, D-pad left 0x8000 (the run read 0x9000: probably D-pad up 0x1000 pressed with it).
- **Eboot-proven bit mapping:** in CPad::Update (0x84123B0), the mapping at 0x8412644-0x8412659 masks 0xFFFC, rotates right 16 by 8, then combines L3/R3. PS5 Triangle (0x1000) -> pad+0x30 bit 0x10 (also L1=0x4, R1=0x8, Circle=0x20, Cross=0x40, Square=0x80). INPUT_SCRIPT_RUP (control 0x2BD, VA 0x9E2BE0C) sits in the same INPUT_SCRIPT_* table as INPUT_SCRIPT_LT/RT/LS.

## Live checks (radio-probe, 2026-12-08, VI-Patch running)

- 8/8 checks pass:
  - The vtable slot holds VI-Patch's hook (0xEC02800 = base + its block at 0xE802800), which confirms the slot.
  - The station list has 141 stations, 23 on the wheel (VI-Patch's unlock), and every station has a hashed asset.
  - 0xFD094486 is at index 22 on the wheel, with sound id 52 and order 24000. Unlocking = the last wheel slot with the highest order.
  - The mixer tick runs at 188 per second.
- `radio_mgr+0xF68` (tuned station) follows scrolling on the wheel: 52, then 34 down to 13, then back to 52. `+0x1008` (radio on) stays 1.
- **Radio wheel open, solved (run 3):** the radio wheel's script registers a station callback on the radio manager while the wheel is open.
  - Location: container `radio_mgr+0xD78` **sig** (`radio_mgr.callbacks`), list `{u32 cap, u32 count, u64 entries}` at +0x10. Entry `{vtable, i32 kind, u32 script thread, u32 function handle, i32 id}`, vtable 0xA2EE5A8 **sig** (`callback_vtable`).
  - Closed: count 0. Radio wheel: count 1 (kind 1, script thread 7, a new id each time). Weapon wheel: count 0, although the slow-time bit (0xADB71AC & 0x04) is set by both.
  - So: radio wheel open = an entry with that vtable and kind 1. On foot: not yet confirmed.
  - (The earlier globals diff was a dead end: its top candidates are frame-time steps that follow the slow motion.)

## Station name and song line — solved (read side)

- The wheel shows the text object for the station's asset hash. **A text object is `{vtable 0xA3B7D20, const char* string}`** (16 bytes, in arrays). The label is that string, formatted "name~n~title~n~artist" (VI-Patch points it at its own buffer holding "Custom" or "Custom~n~song").
- **sig** `text_object_vtable`: the initializer at 0x8BC5D00 loads the vtable with `lea rax,[rip+...]`
  at 0x8BC5D05, stores it at `[rsi]` (0x8BC5D0C), and clears the string field at `[rsi+8]`
  (0x8BC5D0F). The allocating constructor independently requests 16 bytes at 0x8BC5CDA
  and stores the same vtable and null string (0x8BC5CE4–0x8BC5CEE). With relocations applied,
  vtable slot 2 points at 0x8BCDBE0, which reads `[rdi+8]` and copies the string pointer into
  `[rdx+0x18]` at 0x8BCDBE8. The signature includes the adjacent functions at 0x8BC5D20 and
  0x8BC5D30 to distinguish this initializer from other classes.
- Lookup (0x1F6B340): first a small override table (Swiss table, 16 groups; **sig** `text_map.*`; station names aren't in it), then text dictionaries that each call the per-store lookup **0x8BE9B30(store handle, hash)**:
  - The handle's low 22 bits are the store index: index < `text_store.count`, with its bit set in `text_store.bitmap`.
  - Store = `*(text_store.pool + index * text_store.stride)`, and table = `*store`: `{u32 groupCount, …, +8 groups}`.
  - Groups are 0x110 bytes: 16 control bytes (h7 = hash & 0x7F), then 16 slots `{u32 hash, …, +8 u64 text object}`; group = (hash >> 7) & (groupCount − 1), linear probing.
  - All **sig** (`text_store.count/bitmap/pool/stride`).
- **Live (2026-12-08):** 2,750 stores, 2,347 in use. Walking them finds:
  - 0xFD094486 → store 964, object 0x80616726D10: exactly the object VI-Patch captured;
  - 0xF3992334 → "AfroBank FM";
  - 0x914C61B6 → "The Vault Radio".
  - 0xF60CF1EA ("vip_radio_custom") is in no store.
- **Native plan:** find the object this way (read only), then write its string pointer to our own text, "Spotify~n~title~n~artist". That's an 8-byte data write and no code hook. It needs a string buffer inside the game's memory (phase 3, with the hook installer's allocation).
- **NAME + SONG LINE WORK, NO VI-PATCH (radio-probe `nametest`, 2026-12-09 21:46):** our block mapped by bootmap (4.6 ms), "Spotify~n~Test title~n~Test artist" written at block+0x30000, and the station's text object 0x80616726D10 (vtable 0xA3B7D20; original string "Thrillbilly Mud Club Radio") pointed at it. **The wheel showed "Spotify", "Test title", "Test artist".** The game kept our pointer for the 60 s watched.
- **The line refreshes live (radio-probe `nameupdate`, 21:48):** rewriting only our text (pointer unchanged) every 5 s, the user saw "Update 1…6" change **while the wheel stayed open**. ~~So track changes need nothing more than a text rewrite in our block.~~ **Corrected 2026-12-10:** with the takeover, nothing changed in 10 s with the wheel held open (text written to both buffers within 16 ms of the press, the text object on our pointer, with and without the glyph hint line); moving the selection off the station and back showed the new text at once. The wheel builds a station's label on a selection change and caches it; the probe's "live" update was most likely a selection move.
- **Still the game's:** the wheel's bottom line shows the station's own now-playing song and artist (a real Thrillbilly track), separate from the name text.
- **Now-playing record found (radio-probe `findtext`/`findhash`/`heapscan`/`heapcheck`, 2026-12-09 22:00–22:12):**
  - The song texts live in text store 746 (1,703 radio texts): "Hard Out Here For A Pimp" 0x1882E3B3, "THREE 6 MAFIA FT. PAULA CAMPBELL" 0xAF9191D2, "White Tee" 0xCEB4879E, "DEM FRANCHIZE BOYZ" 0x9578152A.
  - Their hashes are nowhere in the station, its asset, the radio manager, 26 objects below the station, or the eboot's data+bss (68 MB).
  - A scan of the game's RW memory (KERN_PROC_VMMAP, 343 regions ≤ 1 GB, 707 MB, 28 s) found exactly one {u32 title, u32 artist} pair at **0xF0004A13E8** (region 0xF000000000..0xF000D00000, this session). It changed with the next song to 0x337D6D4E / 0xC5691133 (Master of Puppets / Metallica).
  - Around it (+0x5C from the pair): u32 0x16 and 0x17, our station's index (22) and the wheel count (23), so it is likely the wheel UI's object. Stations play one long mix stream (asset+0x3C track count = 1), and songs come from markers in it. **Corrected by the live `trackinfo` run (2026-12-10 16:50):** at a song change the station got a *new* stream object (0x11514ac0e0 → 0x11514d79d0) and its clock restarted at 83 ms; see "Live check" under task A.
  - **Overriding it flickers** (radio-probe `nowplaying`, 22:14): writing 0/0 every 100 ms, the game put its values back 53 times in 30 s; the user saw the line flash. It is a UI copy, refreshed about twice a second from game code.
  - The record is at **object+0xB8** of a UI object at 0xF0004A1330 (vtable 0x80414D1A088, in a shared library, not the eboot). 29 pointers to it, all in the UI heap; none in the eboot's data+bss (`findptr`). +0xC0 after the pair: bytes 01 01 01 (maybe per-line visibility).
  - **Plan (no flicker):** read the record (read only) and redirect the *text objects* of whatever title/artist hashes it holds to our song's strings, restoring the previous ones on change. The UI then draws our song in the bottom line itself. Finding the object every session: the vtable's library base (kernel dynlib lookup) + a vtable scan of the UI heap region, or a pointer chain from a global.
- **"No track" hook, live (2026-12-09 22:47):** Thrillbilly's native now-playing line disappeared while the hook was active.
  - Function: "current track of a station" 0x1B482B0, signature `station_current_track` (two alternatives that agree: the body, which needs its tail `xor r14d,r14d` to be told apart from a twin at 0xF5F630, and the call site 0x1B4813D). Called by 19 sites, never through a pointer, so a data swap isn't possible. VI-Patch's notes say all 19 callers handle NULL.
  - Our stub (`src/game/notrack/notrack.s`, 256 B) at block+0x38000 answers NULL for up to 8 station pointers in its own table; otherwise it runs the 7 replaced prologue bytes and jumps to fn+7. Installer `src/game/no_track.*`: the entry must hold the original `55 48 89 E5 41 56 53 48` (else Foreign: nothing written); stub written and checked first; then one 8-byte entry write `E9 rel32 56 53 48`, read back.
  - Another mod's bytes at the entry while the station is ours (it hooked in mid-session): the takeover puts our name text back at once, leaves the entry (theirs now), undoes the unlock once the wheel is closed, restores the icon, and stands aside (host-tested, `station_takeover_test`).
  - Live: execute-only code read fine through mdbg; install in 1.9 ms; **~165 calls/s, ~96% for the tuned station**; 9,999 calls / 9,535 NULL answers in 60 s; remove ok; no crash, no freeze messages.
  - Improvements over VI-Patch's version of this: signature instead of a fixed address, entry bytes checked first, one 8-byte write instead of 7 loose bytes, state in our own block (VI-Patch keeps its station pointer in game bss and rewrites it after the game clears it), a station table instead of one pointer, no dependency on a PS Patch System cave, restore on exit, counters.
  - Open: whether Thrillbilly's in-world speakers notice "no track" (not seen in this test); our own song in that line instead of an empty one (would need the UI's path from the stream to the title/artist hashes).
- **Station takeover in spotify-radio, proven live (sink=native, vipatch=0, 2026-12-09 23:13–23:22):** `StationTakeover` (`src/game/station_takeover.*`) does unlock + name/song text + the no-track hook from the sink thread, no VI-Patch. The wheel showed "Spotify / <title> / <artist>" with the game's song line empty, and the text followed every track change.
  - **The audio-feeding thread must not stall.** The first build repeated a full text-store walk every 10 s (~4,000 kernel reads, **0.8 s**, against a 0.3 s ring). Playback dropped 1,017,592 frames in 5½ min. `TextObjectScan` slices the scan into 24 stores per step (initial lookup 1.8 s wall time without audible dropouts), rescans every 2 min or when an object disappears, and checks the known list slot once a second (~10 reads instead of ~280). Kernel calls in the first minute fell from 30.5k to 13.9k.
  - Clean stop seen live: no-track hook removed, mixer uninstalled. (The name text couldn't be restored in that session: an earlier probe had already pointed it at our block, so the original was unknown.)
  - Still open live: the unlock and its undo by the takeover itself (needs a fresh game session; Thrillbilly was already unlocked by the probe), and a crash/restart of the payload mid-session.
- **Wheel triggers without VI-Patch, proven live (2026-12-09 23:28):** `TriggerGesture` (`src/game/trigger_gesture.hpp`) polled every 20 ms from the sink: wheel open = the callback list at `radio_mgr+0xD78`+0x10 has an entry of class `callback_vtable`, and `[radio_mgr+0xF68]` == our station; pad 0 held word (`pad0` + `pad.held`) only read while that's true. Fires on release (both triggers up ≥ 50 ms), so L2+R2 is its own gesture. Live: R2 next ×3, L2 previous ×2, L2+R2 ×2 recognised with no stray skip; Soloist changed track ~150 ms after each press. Commands go out on their own thread.
  - VI-Patch facts used: R2 0x2 / L2 0x1; its hint line `~n~~n~~INPUT_SCRIPT_LT~ ~INPUT_SCRIPT_RT~ Skip song` (the game draws its button glyphs for those tokens). Its first wheel check used the slow-time bit 0x04 of 0xADB71AC, which the weapon wheel and slow-motion abilities also set.
- **Level spikes = a second wave player of the station, fixed (2026-12-09 23:37–23:47):** the user heard random volume spikes, once "when it popped into the idle camera". The sink's 5 s stats showed **1.62 / 1.55 players per tick** for ~10 s exactly then (1.00 otherwise; no underruns, input steady, limiter ≤ 0.6 dB). Our mixer gave every player of the station in a tick the same block (VI-Patch's ri.c does the same), so the game summed two copies: up to +6 dB.
  - Fix in `mixer.c`: one owner per station (the player that has been playing ours); any other player of the station gets **silence** (no second copy, and none of the station's own music); the owner hands over after 3 ticks without a call. State +0x48 owner, +0x50 owner tick, +0x54 silenced calls, +0x58 owner changes. `tests/mixer_test.cpp` runs the real image on the host.
- **Gaps fade (2026-12-10, host-tested, not live yet):** a skip or an input switch empties the ring (the payload sets wpos = rpos), and an underrun used to switch to silence mid-waveform. Now the first silent block fades from the last frame given out to zero and the first block after silence fades in, one tick (256 frames, 5 ms) each. State +0x94 / +0x98 the last frame (L, R), +0x9C quiet.
  - Live after the fix: idle camera again at 1.64 / 1.54 players per tick, 599 + 503 calls silenced, 1 owner change, output level unchanged (−12..−7 dBFS); the user heard no spike and no dip.
  - The sink now logs audio health (players/tick, underruns, input peak, limiter, 100 ms output RMS range, sudden jumps) when something is off, else once a minute.
- **Live label refresh (VI-Patch facts, method credited there to lowbit's viradio):** a selection change is a queued script event for listener 0x2C790E9C in the queued-script-event manager [0xE7688E0] (+0x10 lock, +0x30 bucket count low 28 bits, +0x38 buckets of 0x210 B: 16 control bytes + 16 slots {u32 key (+4 junk), u32 cap, u32 count, u32 head, u32 tail, u64 ring of 24-B events}). The game's push is 0x2FAE110 (queue path: ring[tail], tail = (tail+1) % cap, count+1), the dispatcher 0x524FD30 pops under the lock. Event {u32 0x984750E7, u32 index in the radio list (+0x40), u64 list (low half 0x25F3C684; high half per launch: copy it from the wheel's own last event), u32 0, u32 7}; tab events have list low half 0x77D5B725. One "focus" event for the already selected index rebuilds its label in ~65 ms. VI-Patch writes it into the ring from outside without the lock (hence its many guards and its head/tail bug). See task D below for the game's lock and why the mixer should not call the push.
  - Verified ourselves: the dispatcher at 0x524FD58 loads [0xE7688E0], locks +0x10, walks +0x30 (count, shl 4 = slots) / +0x38 (table, 0x210-byte buckets, control byte per slot). Signature `script_events`.
  - **Proven live, our own implementation (`src/game/wheel_refresh.*`, 2026-12-10 01:03–01:05):** watch mode first (read only): the queue at 0x1014D84530 this session, cap 6, head = tail, empty; the wheel's own last event = a selection of index 22 (our station), list 0xBAAC2D0D'25F3C684 (high half per launch), arg 7. Then `live_label=1`: 6 refreshes, each served by the game in 24–46 ms, no failure; the user saw the name and song switch with the wheel held open, no jump, no flicker.
  - Our rules: only with the wheel open on our station, the queue empty and unchanged for 150 ms, the pad's buttons unchanged for 150 ms with L2/R2 up, once per text change, 0.6 s apart; the wheel's last event must select our station (we copy its list value and arg); the event slot first, then count/head/tail in one 12-byte write (a push by the game in between leaves the same values); not served in 2 s = taken back out; 2 failures = off for the session; a broken queue (empty, head != tail) is left alone. Text changes settle 0.1 s first, so a channel switch is one write.
- VI-Patch facts (leads): "list changed" flag at `radio_mgr+0x978` (set it after a list change); asset+0x3C = track count, 12-byte entries from +0x40. With 0 tracks the station builds no streams, so it gets **no wave player, and our mixer would have nothing to ride on**: keep the tracks.

### Calling the game's script-event push from the mixer (task D)

**It takes the same lock as the dispatcher.** `0x2FAE110` receives the manager
in `rdi`, the listener hash in `esi`, and the event pointer in `rdx`
(0x2FAE12B–0x2FAE141). With a non-null context in `[fs:[0]-0x180]` it locks
`manager+0x10` at 0x2FAE16F–0x2FAE17A and first consults the listener metadata
at `+0x40/+0x48`. If that lookup misses, it unlocks at 0x2FAE4AF and takes the
same lock again via the queue path at 0x2FAE4BB–0x2FAE4C6. A null TLS context
goes straight to the queue path. The queue lookup uses `+0x30/+0x38` at
0x2FAE513–0x2FAE549. It writes the 24-byte event, advances tail, increments count
(0x2FAEC89–0x2FAECE9), then unlocks (0x2FAECFA).

**Who calls it:** there are 20 statically visible direct call sites. The
selection path is a game UI callback: the relocated callback table contains
`0x359FEF0` at `0xA0C9940` and `0x51EBC70` at `0xA0C99A0`. The first calls
`0x51EBAC0` with the selection event ID at 0x359FFFB–0x35A0002; the second
tail-calls it with the same ID at 0x51EBCB5–0x51EBCC2. At 0x51EBC18–0x51EBC29
it fills the event from the UI object's selection and listener fields and calls
the push. `0x5203F27–0x5203F3A` is another selection-event producer. The manager
loaded through `0xAFB1B28` on those paths is the same one the dispatcher loads
through `0xE7688E0` (the two stores at 0x30212E1/0x30212E8). Producers are
not limited to selection: 0x2FADC43–0x2FADC7C emits a notification after removing
an entry under a separate lock, and 0x8C21365–0x8C21397 builds an event from
script/UI input data. The dispatcher is reached from game update work, including
callbacks registered at 0x42EC384–0x42EC3CE and 0x423F08D–0x423F0E3
(dispatch calls at 0x627DD8D/0x6E52CA9); another caller at 0x449D965–0x449D996
checks and records thread ownership before dispatch. These establish the
UI, notification and scheduled-update contexts; they do not establish the
runtime OS thread for every producer. No mixer-side producer was identified.

**Race/deadlock verdict: no-go from the audio thread.** Normal queue publication
and pop for the same manager are serialized: `0x524FD60–0x524FD79` takes the
lock, `0x524FE6F–0x524FEAD` copies the event and changes head/count, and
`0x525067C–0x5250683` releases it. That protects the ring, not the wheel state
used to decide whether an event is still current. It also means the audio thread
could wait for the entire dispatcher pass. The lock is recursive for its owner
(0x108E–0x1096), but contending threads enter the wait path at 0x1101 →
0x847E289. The dispatcher holds the lock across other locks and script-context
work (0x524FED6, 0x5250180, 0x5250348/0x525038D). The push itself can reallocate
a full ring at 0x2FAECA4 → 0x3DE604A and takes other locks on the non-null TLS
path (e.g. 0x2FAE248); that path can also do script-context work before unlocking.
No audio-to-dispatcher lock cycle was proved, but an uncontended test cannot rule
out blocking, priority inversion or an audio deadline miss. Keep the game's
push off the mixer callback. No live experiment is needed for that no-go.

### Bottom line: the song and artist natives (task A)

**Live check passed (2026-12-10 16:44–16:51, radio-probe `trackinfo`, read-only, our new build running next to it):** the emulated song matched what the user read on the wheel every time, 5 of 5 on normal stations plus our own station's hidden song:

| Station (sound id) | Marker | Probe: title / artist | Wheel (user) |
|---|---|---|---|
| 52 (ours, Thrillbilly underneath) | 1409 | "Master Of Puppets" / "METALLICA" | (hidden under our text; the same pair as the 2026-12-09 heap read) |
| 34 | 1847 | "Militant Don" / "MALA & MAGUGU" | same |
| 32 | 1656 | "Driven To Tears" / "THE POLICE" | same |
| 31 | 1662 | "Vanity Kills" / "ABC" | same |
| 31, **live song change** | 1728 | "Lucretia My Reflection" / "THE SISTERS OF MERCY" | same; logged within 1 s of the change |

- More stations passed while scrolling resolved cleanly too ("Hit The Freeway" / "TONI BRAXTON FT. LOON", "Sinfonietta, JW VI/18: V. Allegro" / "LEOŠ JANÁČEK": UTF-8 intact).
- **Each song is its own stream:** at the change the station's stream pointer changed (0x11514ac0e0 → 0x11514d79d0) and the station clock restarted (83 ms). The emulation follows it; the earlier "one long mix" note is wrong.
- **Talk stations:** marker 3102 had no title text, only the artist line "Hit The Bricks". The user confirmed it's a talk-show station: its wheel line shows the show's name alone. So a segment's `<id>s` text may not exist; a song-line override must handle a missing title (and leave talk stations alone).
- While the wheel is open the station clock stands still (slow motion); harmless.
- Not checked: the wheel UI object's own pair (`ui unavailable`, no heapscan this time). With 5/5 text matches the chain marker → hashes → wheel text is confirmed in practice; the exact instruction that copies the pair into the UI object is still unproven statically.
- **Occupied with ps5-fg-ng armed (live 2026-12-10 18:2x, `fg` patch profile):** 0xE7C5400..0xE7C6000 held live objects (most likely NG's rows in the game's Settings menu, which its black box says it writes at launch; hypothesis) (pointers to the game's vtables 0xA2C9C90 / 0xA691370, self-linked lists), so all four windows were in use and the radio refused ("no free bootstrap window"). ps5-fg-ng's launch data `NGLAUNH2` sits at 0xE7C7800. A refined static scan (ModR/M-checked RIP-relative, rel32, aligned 64-bit absolutes incl. relocation addends; calibrated: 0 on the four windows) found 0xE7C6000..0xE7C7000 referenced (28 + 4 RIP-relative candidates) and **0xE7C7000..0xE7C7800 clean** (0/0/0; the patch XML's 69 writes: 0 hits). Two more windows: 0xE7C7000 and 0xE7C7200. The occupied stretch had no static references either, so static cleanliness is necessary, not sufficient: the live zero check stays.
- **Wired in (2026-12-10, host-tested):** `NativeSink::gapFor(bssEnd, i)` gives the four windows in this order; `BlockMapper` picks the first that reads all zero before writing anything (none free = refused, as before).
- **Bootstrap fallback windows, live (`peek`, 16:51):** 0xEBC5D00 (current, cleaned after use), 0xEBC5B00, 0xEBC5F00, 0xEBC5800 (absolute): all 256 bytes zero.

**1. `station_current_track` returns a music stream (`Station* → MusicStream*`).** It locks
`station+0x160` (0x1B482C8–0x1B482D2), reads a u32 count at +0x14 and a pointer to the
stream pointer array at +0x18, then starts at its last entry (0x1B482D7–0x1B482E4). It
accepts only `([stream+0x90] & 0x1F) == 1` (0x1B482E9–0x1B482F6). State u32
`stream+0x54` equal to 5 passes unconditionally; states 2 and 3 need a nonzero byte
at +0x62. State 4 also passes if u16 slot at +0x50 is ≤0x2FF, the audio-engine entry
`+0x1B80+slot*8` has `(flags & 0x7FFF) != 0x7FFF` at +4, and the engine tick is at
least the entry's u32 tick at +0 (0x1B482F8–0x1B48365). Otherwise state 4 falls back
to +0x62. The selected pointer, or NULL if none qualifies, is returned in `rax` after
unlock (0x1B48313–0x1B48325). No RTTI name is established. For the music stream class
constructed at 0x6D3736–0x6D37BC, the vtable is 0xA331668; its relocated +0x90
clock slot is 0xF5FB60.

This is not a title/artist record. The 19 direct call sites have NULL branches; their
non-NULL paths use the stream for several different purposes:

| Stream field or operation | Evidence |
|---|---|
| Vtable at +0, playback time via +0x90, a second timing operation via +0x98 | 0x6AD3E48–0x6AD3E4E, 0x6AE133B–0x6AE1352 |
| `+0xBC` u32 marker count and `+0xC0` pointer to song markers | 0x6AD3E54, 0x6AD3E68, 0x6AD6894, 0x6AD68A8 |
| Separate collections at `+0xAC/+0xB0` (12-byte entries), `+0xDC/+0xE0` (8-byte entries), and `+0xF8/+0x100` (hash groups) | 0xF5F898–0xF5F8D8 and 0x451F782–0x451F7AD; helper reached at 0x6AD51B9 reads 0xF5F716–0xF5F764; 0x1B48147–0x1B48173 |
| Asset/reference pointer at `+0x2F8`; u32 read at the pointee's +8 | 0x106E556–0x106E55D, 0x6AD14FE–0x6AD150A; 0x4A0C108 compares the pointer itself |
| Other state and timing | `+0xCC`, float `+0x360/+0x364` at 0x1B48FFC–0x1B4902B; doubles `+0x70/+0x80/+0x88` at 0x4A2DD5A–0x4A2DD93; `+0x328/+0x350` at 0x6AD9AB4–0x6AD9ABC; clock uses `+0x78` and `+0x340/+0x344` as detailed below |
| Mutating paths also receive the stream | 0x4A2DF24–0x4A2DF27 passes it to 0x3452FD0, which can set `stream+0x63`, `+0x18`, `+0x30` and `+0x48` at 0x3452FFD–0x3453041, and dispatch via vtable +0x30/+0x68 at 0x3452FE5/0x3452FFA. |

**2. Native path and pair derivation.** Two script natives at 0x6AD3D60 (song) and
0x6AD67A0 (artist) resolve the input entity through 0x6CCC70 (calls at
0x6AD3DB4/0x6AD67F4). On the vehicle branch they obtain the station from the
audio entity's +0x1C0 (0x6AD3E27/0x6AD6867) and call `station_current_track`
(0x6AD3E37/0x6AD6877). These return into the script context's result pointer at
`[ctx+8]` (0x6AD3F16–0x6AD3F1A and 0x6AD6956–0x6AD695A).

- The natives sample the stream's virtual clock at vtable +0x90
  (0x6AD3E4E/0x6AD688E). The known implementation reads the station pointer at
  stream+0x78 and u16 sound ID at station+8 (0xF5FB7C–0xF5FB84). If start ≥0,
  ID ≤0xCC and `audio_engine+id*0x468+0x4A08` is 1, time in seconds is
  `max(0, double[engine+id*0x468+0x45A8] - double[stream+0x80] + double[stream+0x88])`
  (0xF5FB6A–0xF5FBC6). Otherwise it resolves the ID/ref at +0x340/+0x344
  (0xF5FBD5–0xF5FBEB). The ref's low 11 bits are the slot, bits 11–14 the bank,
  and bit 15 switches the key array (0xE66EE0–0xE66F33 and 0xE66F53–0xE66F64).
  The key must equal the ID; the sound object is the bank's array pointer plus
  `slot * [0xDD42BB8]` (0xE66F33–0xE66F52). For a valid sound with
  `(u16[sound+0xFC]&0x600)==0x400`, the clock uses `trunc(double[sound+0x170]*1000)*0.001`;
  otherwise it returns the offset at stream+0x88 (0xF5FBF5–0xF5FC3A).
- Multiply that time by 1000 and truncate to milliseconds (0x6AD3E60–0x6AD3E6F).
  Select the **last** `{u32 start_ms, i32 id}` marker whose start is at or before
  that time. The count/pointer are in the stream, not the station asset; note the
  8-byte step, first-start check, and unsigned `ja` on the next marker at
  0x6AD3E54–0x6AD3EA6 / 0x6AD6894–0x6AD68E6. A missing stream or marker, or marker
  ID 0 or 1, yields zero (0x6AD3E3F, 0x6AD3EAC–0x6AD3F1A;
  0x6AD687F, 0x6AD68EC–0x6AD695A).
- The native formats that ID as **`"%dS"`** for the title (0x6AD3FA6–0x6AD3FB7,
  string at 0x9C645A2) or **`"%dA"`** for artist (0x6AD69E6–0x6AD69F7,
  string at 0x9C68DCB). The case-folded Jenkins one-at-a-time hash uses the byte
  map at 0x9EB82D0 and the add/shift/xor loop and finalization at
  0x6AD4002–0x6AD4075 / 0x6AD6A42–0x6AD6AB5. The alternate hash callback exists
  (0x6AD4296/0x6AD6CD6); the case-folded path reproduces all three earlier observed
  pairs with IDs 5042 → `1882e3b3/af9191d2`, 5068 → `ceb4879e/9578152a`,
  and 1409 → `337d6d4e/c5691133`. These are matching examples, not readings of
  the IDs from the live stream.
- **Unproven UI handoff:** the script return stores above are proven; the instruction
  that writes those values to the observed UI `+0xB8/+0xBC` pair is not. The only
  executable available here is the eboot; the earlier live vtable is outside it.
  The hypothesis is that the wheel consumes these two script results and caches
  them in that record. Matching the pairs live across song changes supports the
  hypothesis; it cannot by itself identify the final writer or prove the calls
  are exclusive to the wheel.

**3. Design decision.** Keep the real stream. After confirming the UI handoff,
prefer a wheel-scoped override of the two metadata results and their text resolution,
if a wheel-specific consumer is found. Leave the stream selector alone. This is a
candidate design, not a proven write path.

- **(a) Fake return from `station_current_track`: no.** It would be consumed as the
  full stream, including virtual calls and the mutating helper above (0x6AE1341,
  0x4A2DF27). The text remap is also not a `hash → text object` map. The reader
  at 0x1F6B407–0x1F6B4BB loads a dynamic group count and base, probes
  `(hash >> 7) & (groups-1)`, and compares the low 7 bits in 16 control bytes per
  0x190-byte group. The `vpsignb`/`vpmovmskb` at 0x1F6B479–0x1F6B484 stops on
  a `0x80` control byte. Capacity is `groups * 16` physical slots
  (256 at the 16 groups recorded earlier); that does not establish spare capacity
  or an insertion protocol. Each slot points to `{u32 replacement_hash, u32 mask}`
  entries, filtered by `(mask & ~textMask) == 0` and nonzero replacement
  (0x1F6B505–0x1F6B535). The replacement still goes through the text stores
  (0x1F6B835 → 0x1F6B550 → 0x1F6B60F or 0x1F6B6B6).
  The game initializes the table header at 0x4096D03. Its loader passes the
  table address through the `pmt` descriptor at 0x3E46FB7–0x3E46FED, from a
  path that locks/unlocks 0xE76B330 at 0x7C4479B/0x7C4483E. The ordinary read
  path at 0x1F6B407–0x1F6B535 takes no such lock. The table's registered
  cleanup (0x3D3C3B2–0x3D3C3B9) writes `0x80`, frees entry arrays and frees/zeros
  the groups at 0x8BC5773–0x8BC578B and 0x8BC5A1D–0x8BC5A28. We have not
  proved insertion, growth, or lifetime rules for foreign entries. Even spare
  slots would not make publishing external pointers safe.
- **(b) Repoint the real text objects: possible in principle, poor default.**
  Unrelated callers of the same hash/store resolve the same text object
  (0x1F6B60F/0x1F6B6B6 → 0x8BE9B30; the text object reads its string at
  0x8BCDBE0). Old overrides must be restored as the song changes, including
  shared artist keys and potentially multiple stores. Any other station or UI
  rendering the same keys can pick up our strings. The earlier 53 rewrites in 30 s
  rule out fighting the UI pair directly. Repointing text avoids that specific
  fight, but there may still be a frame with stock/mixed metadata at a marker
  transition, or cached text until a refresh; those are live questions.
- **Lifecycle and updates:** a clean stop of a future override must restore the
  original result/text path and leave the game's normal label working, even
  mid-song. A payload crash cannot run its cleanup: (b) can leave shared text
  pointers changed; (a) can leave an invalid stream in use or entries the game's
  cleanup tries to free. For the wheel-scoped candidate, stale custom text after a
  crash is still a risk unless the in-game path expires back to stock without the
  payload, and any cached strings must remain valid until the game releases them.
  Updates can move the natives, change the vtable/clock or replace the UI consumer;
  require unique signatures, live data checks and a fresh `trackinfo` comparison
  before considering writes on a new build.

**Read-only live check:** `src/game/track_info.*` emulates stream selection, the
known virtual clock and marker hashes. `track_info.*` signatures are exported for
the probe; the playback payload does not consume them. The probe samples once per
second for up to 10 minutes, or until `probe-quit`. Use a stock station in a
vehicle with the wheel open (without the no-track hook for that station). Set
`probe-mode.txt` to `trackinfo` and leave `probe-arg.txt` empty. Compare
`trackinfo: song "Title" / "Artist" (marker N)` against the wheel before and after
a song change. The probe uses `findTextObjects` and the known text-object vtable
to find a readable string (up to 95 bytes) for each hash. It walks the stores
only on a changed song pair and reuses unchanged text. `(unresolved)` means the
walk found no readable matching string; `ui unavailable` is normal without a UI address.

For an exact hash comparison, supply the current session's **title word address**
in hex in `probe-arg.txt`. If the address is unknown, use the read-only `heapscan`
mode with the two emulated hashes on separate lines of `probe-arg.txt`; look for
adjacent title and artist hits four bytes apart while the wheel displays that song.
Return to `trackinfo` with just that address and expect `emu TITLE/ARTIST | ui
TITLE/ARTIST MATCH` during settled playback across a song change. A one-sample
`DIFF` at the transition may be the UI's refresh lag; sustained `DIFF`, `unknown
clock`, or an unreadable supplied address needs the logged addresses, status and
hashes checked. Re-find the address after a game restart. The probe does not
acquire the game's stream lock; it samples the native's repeated clock reads as
one snapshot and reports unreadable data rather than guessing.

## Album art (read side mapped; write side = phase 3)

- **UI table:** `[radio_mgr+0x8]` with a u16 count at `+0x10` (24 entries of 0x18 `{u32 station hash, u32 text key, u64 icon key, u64}`).
- **Icon key → row:** game 0x2917FA0, emulated read-only:
  - bucket `[0xE379C10 + (key & 0xFFF)*8]`, count u16 `[0xE377C00 + (key & 0xFFF)*2]`;
  - u64 entries whose low 41 bits == key >> 23;
  - row = `[[0xE376C00 + page*8]] + off`, where page = bits 41..48 and off = (bits 49..63)*8.
- **Row → streaming slot** `[0xE76F230] + (u16 [row+6] << 4)`: `{+0 texture, +0xC/+0xE in use}`. Confirmed at the game's site 0x2402FB0, inside "image from icon key" 0x2402ED0.
- **Streamed icon texture:** vtable 0xA398C50 (not the UI texture class 0xA3E5C50). Header:
  - `+0x08` = `{u32 0x1000 bytes, …}`;
  - `+0x18` = GPU memory address of the pixels, readable from a payload;
  - `+0x40` includes 0x40 (64).
  - **Pixels: BC7, 64×64, one level, 4 KB** (16-byte blocks; modes 7/5/1 seen).
- **Live (2026-12-08, VI-Patch running):** Custom's UI entry (row 13) carries the donor's icon key 0x718DC4E912037335 (donor 0x914C61B6 "The Vault Radio", row 17). Both point to slot 2928, so VI-Patch wrote that key.
- **Two ways to show album art:**
  1. **Data-only:** give Custom's UI entry an icon key (VI-Patch's donor trick), BC7-encode the cover to 64×64, and write it into the slot's pixel memory. Recheck slot in-use, texture pointer and pixel address right before each write, because the game streams icons in and out (VI-Patch crashed when it swapped *pointers*; we would only write *data*). Unknowns: whether the 4 KB are linear or GPU-tiled (a first write test answers it), and a BC7 encoder (mode 6 is enough).
  2. **VI-Patch's way:** create our own RGBA image in the game (0x8EE1900 RawImage::Create, then 0x8EF1290 GetTexture with `[[0xAF8D9F0]+0x9E80]`) and hook 0x2402FB0. That needs code running in the game.

## Album art: the data-only write works (phase 3, step 1, 2026-12-08)

- **The first writes into the game.** radio-probe `icontest`: AfroBank FM's streamed icon, slot 2936.
  - Written with `kernel_proc_copyin` from a payload; it reads back identically.
  - About 300–400 rewrites per run; the slot never changed; the original was restored each time.
- **Texture record** (0x80 bytes, in arrays; vtable 0xA398C50):
  - `+0x08` u32 tile size 0x1000;
  - `+0x0C` u16 tile count (16 for a 256×256 icon, 8 for a smaller one);
  - `+0x18` GPU address of the pixels;
  - `+0x54` u32 total bytes (0x10000 / 0x8000).
- **Layout (proven):** BC7, 256×256 = 64 KB, in **16 tiles of 64×64 px (4 KB) in row order**. Inside a tile the 16×16 blocks are swizzled, with **block index bits = y0 y1 x0 x1 y2 x2 y3 x3** (low to high).
  - Found by `tools/icon/findswz.py`: the best of the 70 x/y bit interleaves by block-edge fit, 40% ahead of the next.
  - Proof: `tools/icon/untile.py` decodes the game's own AfroBank FM icon (`/data/sr/icon-orig.bin`) into its clean logo.
  - The earlier in-game gradient test only checked the tile order; the swizzle inside each tile was hidden by its flat-colour blocks.
- **Encoder:** `src/art/bc7.{hpp,cpp}` (mode 6, the game's layout). `tests/bc7_test.cpp`: the cover round trip is 43.4 dB, and Pillow's independent BC7 decoder of our output equals our decoder byte for byte.
- **Live (2026-12-08, 18:07):** the Spotify cover (A$AP Rocky, *LONG.LIVE.A$AP*), doubled to 256×256 and encoded by `bc7.cpp`, was written into AfroBank FM's icon by radio-probe `icontest`. It showed cleanly on the wheel and the original was restored. **Native album art works, data-only, at 256×256.**
- **Album art on our own station, live (2026-12-10 01:15–02:40), `src/game/station_icon.*`:** Thrillbilly has its own icon key (no donor needed): UI entry → key 0x4565E7460CD71E92 → its index bucket holds **102 entries** (ours is entry 12; the probe only looked at 64) → asset row → slot → a 256×256 streamed texture, written data-only. Signatures: `radio_mgr.ui`/`ui_count` (+0x8/+0x10), `icon_index.buckets`/`counts`/`pages` (0xE379C10/0xE377C00/0xE376C00), `icon_slots`, `icon_texture_vtable`.
  - The original is saved before our first write (to `/data/spotify-radio/icon-orig.bin`, tagged with the game's pid; state at block+0x38400) and put back on exit or when no picture is wanted.
  - **Speed:** 16 writes of 4 KB drew visibly (~250 ms); one 64 KB kernel write took 40–45 ms (still a visible sweep); now **the mixer copies it in the game**: the payload stages the picture at block+0x18000 and posts a copy job (mixer state +0x5C..+0x94); the mixer checks slot → texture → in use → pixels right before a volatile copy. Live: done 11–24 ms after the post (the copy itself takes microseconds), the user saw a clean swap. No mixer call in 0.5 s = one direct write.
  - Pictures: Spotify's album art; a local song's embedded cover (ID3 APIC/PIC, FLAC PICTURE), else its folder's cover.jpg/png, else one looked up online (`online_covers=1`, Deezer by default), else our own "no artwork" picture. BC7 encode of 256×256 on the console: 13–30 ms.
- **For album art:** BC7-encode the cover at 256×256 in that order. Before every write, check: slot texture, pixel address, tile count, size and in-use. Write while Spotify is the tuned station. Custom's own row needs an icon key (VI-Patch puts the donor's there).

## Still open (phase 1 continues)

- **Highlighted station** while the wheel is open (the tuned station `+0xF68` follows the scroll, which may be enough), and the wheel on foot.
- **Song line refresh:** the wheel builds the label when its selection changes; check whether rewriting the string while it is open updates it (VI-Patch: a new song shows the next time the wheel moves onto the station).
- **Stereo:** the station's effect reference (asset +0x2C) folds it to mono.
- **Game timer:** the ms counter at 0xAD9857C is only reached through a base register; no sig. Not needed any more: nothing uses it (the sink paces itself on the mixer's ring position and the audio tick).
- **Mixer buffer pool global** (0xDD42B98): needs a sig.

## Thrillbilly geofence, station-list sorting and eviction (static RE, 2026-12-26)

- **Ambient zone (audAmbientZone vtable 0x9F89CD8):** OnEnter 0x3BB4FA0, OnExit 0x3BB4F50, Update 0x12BEB50.
  - **Hide/unhide (0x3BB5010):** asset+1 mask `0x30` tristate — `0x00` = visible, `0x10` = hidden, `0x20` = unspecified.
    At 0x3BB5080 `test esi, esi` / `jne` returns early, so `0x20` skips the write; otherwise writes
    `radio_mgr+0x978 = 1` (list-changed flag).
  - **Lock/unlock (0x3BB50A0):** asset+1 mask `0x0C` tristate — `0x00` = unlocked, `0x04` = locked, `0x08` = unspecified.
    At 0x3BB5113 `test esi, esi` / `jne` returns early, so `0x08` skips the write; the script lock path
    0x6ACCAD7 uses the same check; otherwise writes `radio_mgr+0x978 = 1`.
  - **Reception (float station+0x64C):** the only two writers are 0x3BB4EB0 (at 0x3BB4F42) and
    0x12BEB50 -> 0x12BFA15..0x12BFB5F (at 0x12BFB57). The station constructor 0x44CE309 initializes
    `+0x64C = 1.0f` via 0x9AB7E60. Signature: `station.reception`.
    - **All readers of station+0x64C in the binary:**
      - `0x1715BF2` (`audVehicleRadioEmitter::vtable+0x20` = `0x1715B40`): evicts when `== 0.0f`.
      - `0x4514EC7` (portable/secondary emitter `::vtable+0x20` = `0x4514E80`): evicts when `== 0.0f`.
      - `0xE447C8` (`audRadioEmitter::Update` 0xE422C0, after 0xE43DE1): passes `station+0x64C` as
        audio signal-quality parameter `0xA6F24C99` (likely radio static/interference).
      - Note: `0x336E638` reads 4 consecutive floats (`+0x640..+0x64C`) on a different struct (not a
        station).
- **Station-list re-sort (0x669FBFB..0x669FD5D):** counts visible/unlocked stations from scratch; if the count
  differs from `radio_mgr+0x964` or `radio_mgr+0x978 == 1`, calls `qsort` with comparator 0x44CDF20
  (visible stations ordered by asset+0xC, locked +0x186A0, hidden +0x1E8480), updates `radio_mgr+0x964`
  and clears `radio_mgr+0x978`. Signature: `radio_mgr.list_dirty`.
- **Station eviction (audRadioEmitter::Update 0xE422C0):** at 0xE43DE1 calls `[vtable+0x20](rdi=emitter, rsi=station)`;
  on a true result retunes to the next valid station via 0xE43E12 -> 0xE441ED; reads `station+0x64C`
  at 0xE447C8 for signal param `0xA6F24C99`.
- **Emitter vtables** (relocation scan across all 621,613 RELATIVE relocs):
  - `0xA350FA0` (+0x20 = 0x1715B40, vehicle emitter, only reference) — signature `emitter.veh_vtable` / `emitter.veh_evict`;
  - `0xA350D40` (+0x20 = 0x4514E80, portable emitter, only reference) — signature `emitter.port_vtable` / `emitter.port_evict`.
  Both are pure predicates reading `(asset+1 & 0x0C) == 0x04`, `(asset+1 & 0x30) == 0x10` and
  `station+0x64C == 0.0f`. The other four emitter vtables use 0x38B240 (ignores `+0x64C`).
  Slot offset `+0x20` is `emitter.evict_slot`; the 8 immutable slot checks for the two vtables
  (+0x00/+0x08/+0x10/+0x18 each) are required for Thrillbilly so the eviction hook never installs
  against an unexpected vtable.
- **Gameplay/mission/interior restrictions (Astra M5 / Opus Minor 4 qualification):**
  - Pinning the `asset+1` lock tristate to `0x08` (unspecified) causes **both** the audAmbientZone
    lock (`0x3BB5113`) **and** the script `LOCK_RADIO_STATION` path (`0x6ACCAD7`) to take their
    early-return path, so script-imposed locks targeting Thrillbilly are bypassed while Radio 305
    is active.
  - The interior/vehicle region gate at `0x1715B74..0x1715BF0` still runs unchanged because
    `EvictHook` tail-calls `0x1715B40`, though mission-specific radio cutoffs and interior
    restrictions require focused live verification.
  - Audio ducking runs downstream of our wave-player mixer hook in GTA VI's mixer and is
    unaffected.
