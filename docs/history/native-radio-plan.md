> **History.** A planning record; the work is done. For the current design see [ARCHITECTURE](../ARCHITECTURE.md). Mentions of `vipatch_*` files and `sink=vipatch` refer to code that has since been removed.

# Native radio: removing the VI-Patch dependency

> **Done (2026-12-10).** Everything below is implemented and live-tested, and the VI-Patch code is gone from the payload and the launcher (`sink=native` with our own station takeover is the default and only game sink). The plan is kept as written for its reasoning; the findings are in [`gta6-radio-re.md`](../gta6-radio-re.md).

Goal: spotify-radio works with no VI-Patch installed and no files in `/data/vi-patch/radio/`. Game addresses are found by signature, not pinned.

## 1. What VI-Patch does for us today

Our payload never touches game code. Everything game-side is VI-Patch's: it writes hooks and code caves into the running eboot. `src/game/vipatch_layout.hpp` mostly holds addresses of **VI-Patch's own structures inside those caves**, not game structures.

| Our dependency (file) | What it is | Owner | Native replacement |
|---|---|---|---|
| `RiState` at `kRvaState` (vipatch_sink.cpp) | Ring header: ring ptr, read/write pos, gain, flush, target station | VI-Patch cave | **Our own** state block (our allocation in the game), written by our hook installer |
| PCM ring, hook consumes 256 frames/tick | Audio path | VI-Patch hook (`ri.c` + asm) on the radio wave player's generate function | **Our hook** on the same game function: copy from our ring into the player's output when the tuned station is ours |
| Station unlock ("Custom", sound id 52) | Makes the hidden station appear on the wheel | VI-Patch patch, gated on `music_present()` (its own check: that's the "dummy song" rule) | **Our patch**, no file check |
| Wheel label (`kRvaTitle` staging + label hooks) | Song name under the station | VI-Patch hooks + staging text | **Our hook** on the label text fetch, or write the station's display text |
| Wheel icon (`kRvaIpCave`, texture built through the UI HAL) | Album art | VI-Patch icon builder (~2000 lines) | **Port later**, or keep the game's own hidden-station icon at first |
| Ports 9118/9112 (vipatch_control.cpp) | VI-Patch drives "the player" (next/prev/pause/folder) | VI-Patch protocol | **Our own input**: read the pad state from game memory (L3/R2/L2 while the wheel is open) |
| `folders.txt`, `covers/`, `last-folder.txt` (music_library.cpp) | Folder names/pictures on the wheel | VI-Patch's folder system | Our own folder state; L3 handled by our input reader |
| `kRvaRadioObjPtr` + `0xF98/0xF68/0xF90/0x1008` (diag) | Game radio manager | **Game** | Signatures: done (`radio_mgr`, `radio_mgr.vehicle`) |
| `kRvaUiTexVtable` (icon validation) | Game UI texture vtable | **Game** | Signature: done (`ui_texture_vtable`) |
| `kRvaGameMs` (sink clock) | Game timer | Game | Not needed: the native sink paces on our mixer's ring position and the audio tick |
| sr-launch starts `vi-patch.elf` | Bootstrap | — | Drop it; start our hook installer instead |

## 2. Done in this step

- `src/game/sig_scan.{hpp,cpp}`: pattern parser (`??` wildcards), memchr-anchored scanner, uniqueness rule (a pattern that matches twice is a failure, not a guess), RIP-relative and imm32 field-offset extraction, alternative signatures per name (any unique one resolves the name, and they must agree), and images from an ELF file or live game memory.
- `src/game/gta6_signatures.hpp`: the first table. Against the 01.002.001 eboot it resolves `radio_mgr = 0xDCEC6C0`, `radio_mgr.vehicle = 0xF98` and `ui_texture_vtable = 0xA3E5C50`, the values we had pinned.
- `tools/sigscan`: a host tool with `find` (pattern), `xref` (code referencing an address), and `resolve` (whole table, exit 1 if any fail).
- `tests/sig_scan_test.cpp`.

**PS5 constraint:** the eboot's code segment is execute-only, so a payload can't read it back to scan. Signatures resolve against the decrypted eboot on the PC. The payload then checks the results live against readable data (vtables, pointers, magic values) before trusting them. For an unknown game version, the payload refuses to hook and says which signature failed.

## 3. What's left (the real work), in order

Each phase ends with a console test. Phases 3b and later write into game code while it runs, so every test there needs the user's go-ahead (a bad hook can crash the game or hang the console).

1. **RE, read-only (PC).** From the decrypted eboot, independently of VI-Patch's code (no license: knowledge of where the game does things is fine, copying its hooks is not):
   - the radio wave player and its per-tick PCM generate function, and how a station's stream is selected;
   - the hidden user-music station (sound id 52) and what keeps it off the wheel;
   - the wheel label text source;
   - the pad state global and the "wheel open on station X" state;
   - the game timer.
   Output: signatures for each, plus notes.
2. **Live verification (read-only payload).** Resolve the signatures, then check each against the running game: pointers land in mapped memory, vtables match, and the station list contains id 52. Nothing is written.
3. **Hook installer (writes to the game).**
   - (a) Find out how to write to execute-only code pages from a payload (kernel or physical-memory writes through kstuff; VI-Patch does this, so it's possible) and how to allocate our own executable block.
   - (b) Install the audio hook alone, with VI-Patch absent: our ring is heard on station 52, which is still unlocked by VI-Patch-free means (next item).
   - (c) Station unlock.
   - (d) Label.
   - (e) Pad input.
   - (f) Icon.
4. **Switch our payload over:** a `NativeRadioHost` behind the same `PcmSink`/`MetadataSink` interfaces (`src/sink/sinks.hpp`). `VipatchSink` stays as a fallback while native settles. Remove `vipatch_layout.hpp`, the 9118/9112 control, folders.txt and VI-Patch from sr-launch.
5. **Coexistence:** if VI-Patch is also loaded with Custom radio on, both would hook the same function. Detect its "IRAD" state block and refuse to install (or step aside) rather than double-hooking.

## 4. Honest notes

- **Diegetic behaviour stays the game's.** Spatialisation, ducking, pause and on-foot all come from feeding the game's own radio wave player, as VI-Patch does. We don't touch the mixer.
- **Adding a brand-new station is out of scope.** Station 52 already exists in the game data; a new entry would need new audio assets and metadata in the game's station tables.
- **Signatures survive minor patches, not everything.** A recompiled function changes its bytes. That's why each address gets alternatives, and why `sigscan resolve` belongs in the update checklist.
- **Size of the job.** VI-Patch's radio side is roughly 1,200 lines of C plus several assembly caves and a 2,000-line icon builder, the result of many contributors' RE. Phases 1–3 are the bulk of this plan.
