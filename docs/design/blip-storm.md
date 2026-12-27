# Engineering log: Thrillbilly geofence cutoff / wheel blip-storm

Status log for the issue where driving out of the Thrillbilly Mud Club Radio (0xFD094486) rural ambient zone made GTA VI retune the vehicle away from Radio 305 every ~800 ms. Keep this file current: add a dated entry to section 5 for every live test, and update section 6 when a watchlist item is checked.

Engine addresses refer to the decrypted PPSA38500 01.002.001 eboot. Mechanics are in `docs/gta6-radio-re.md`.

## 1. Summary & Current Status (2026-12-26)

- **Symptom.** Driving outside the Thrillbilly rural ambient zone made GTA VI repeatedly retune the vehicle from Radio 305 to AfroBank FM about every 800 ms. The wheel flipped open and closed, and Thrillbilly dropped off the radio wheel.
- **Status.** Root-caused on the decrypted eboot and fixed architecturally:
  - engine-owned station sort (v2);
  - EvictHook on the radio emitter vtable +0x20 (reception hook);
  - TKV2 persistence of the takeover's undo state.
- **Review.** Astra CONCUR. Opus CONCUR WITH CONCERNS.
- **Build and tests.** 55/55 host CTest green. PS5 cross-build clean, `radio305-core.elf` sha256 `4acab255...`.
- **Live (PS5 FW 4.03, GTA VI 01.002.001).** 49-minute soak, including leaving the Thrillbilly area:
  - 1 unlock, 0 re-unlocks, 0 repairs, 0 retune storms, 0 static/cutoffs reported;
  - 1,183,114 mdbg kernel R/W ops, 0 failed.

## 2. Root Cause (GTA VI engine mechanics, PPSA38500 01.002.001)

### 2.1 Zone and station state

`audAmbientZone` vtable `0x9F89CD8`: `OnEnter` 0x3BB4FA0, `OnExit` 0x3BB4F50, `Update` 0x12BEB50. Each matches `station->asset` (+0x368) against `resolvedZoneAsset`.

- **Hide / unhide, 0x3BB5010.** 2-bit RAGE tristate in `asset+1 & 0x30`: `0x00` visible, `0x10` hidden, `0x20` unspecified. On exit, if `(flags & 0x30) == 0x00`, it sets `|= 0x10` and writes `radio_mgr+0x978 = 1`.
- **Lock / unlock, 0x3BB50A0.** Also the script `LOCK_RADIO_STATION` (0x6ACCAD7). 2-bit tristate in `asset+1 & 0x0C`: `0x00` unlocked, `0x04` locked, `0x08` unspecified. If the value is `0x00`, it sets `|= 0x04` and writes `radio_mgr+0x978 = 1`.
- **Reception float `station+0x64C`.** Only two writers:
  - 0x3BB4EB0 (0x3BB4F42) and 0x12BEB50 -> 0x12BFA15 (0x12BFB57);
  - the station constructor at 0x44CE309 sets it to `1.0f` via 0x9AB7E60;
  - zone exit writes `0.0f`.

### 2.2 Station-list sort

Re-sort at 0x669FBFB..0x669FD5D recounts visible and unlocked stations from scratch. If the count differs from `radio_mgr+0x964`, or `radio_mgr+0x978 == 1`, it calls `qsort` with comparator 0x44CDF20:

- visible: order as is;
- locked: `+0x186A0`;
- hidden: `+0x1E8480`.

It then overwrites `+0x964` and clears `+0x978`.

### 2.3 Eviction check (the storm)

`audRadioEmitter::Update` at 0xE422C0, the check at 0xE43DE1, calls `[emitter->vtable+0x20](rdi=emitter, rsi=station)`.

- **Vehicle emitter vtable `0xA350FA0`** (+0x20 = 0x1715B40, unique reloc) and **portable emitter vtable `0xA350D40`** (+0x20 = 0x4514E80, unique reloc) are pure predicates. They return 1 (evict) when the station is locked (`0x04`), hidden (`0x10`), or `*(float*)(station+0x64C) == 0.0f`.
- On 1, 0xE43E12 -> 0xE441ED retunes to the next valid station in `radio_mgr->list`. Index 22 wraps to index 0 (AfroBank FM).
- Later in 0xE422C0, at 0xE447C8, `station+0x64C` is read as the audio signal-quality parameter `0xA6F24C99`.
- The other four radio emitter vtables use 0x38B240 at +0x20, which ignores +0x64C.

**Why it loops.** Outside the zone, Thrillbilly is hidden and its reception float is 0.0. Both emitter predicates say evict, the game retunes, and the next check repeats.

## 3. Timeline of misleads and dead ends

Do not repeat these.

- **WheelRefresh event queue.** Hypothesis ruled out: the queue is empty during the storm.
- **vehicle+0x1C0 / vehicle+0x3D7.** Wrong object. vehicle+0x1C0 is a packed handle (0x14000000090009). +0x3D7 is on the radio emitter object, not the vehicle.
- **Commit `5fd0aa1` (keep natural asset.order 13500).** Misattributed the list-end sort to order=24000. `qsort` keeps any visible order below 100,000 on the wheel. The list-end position came from 0x3BB5010 re-setting bit 0x10, which adds 2,000,000.
- **Order 24000 plus a hard-coded `+0x978` dirty flag (Dec 20 experiment).** Insufficient. `asset+1` stayed at `0x00` (re-hidable) and `station+0x64C` stayed `0.0f`.
- **Cloning a global station (VI-Patch approach).** Rejected as out of scope. Zero-track clones spawn no wave player, so it would need custom wave-player injection.
- **Sink-thread diagnostics** (`stepStdump`, `probeTuneState`, mixer diag ring). Removed to keep the 0.3 s audio sink from stalling.

## 4. Architecture of the fix (2026-12-26)

### 4.1 Engine-owned sort: `src/game/station_takeover.{hpp,cpp}`

- Removed the manual `radio_mgr+0x40` shifting and the `+0x964` writes. This removes the race with the 0x669FBFB qsort.
- Dynamic order: `clamp(maxOrder+1000, 24000..99999)`.
- Thrillbilly `asset+1` tristates: `0x12` -> `0x2A` (`0x20` visible-unspecified plus `0x08` unlocked-unspecified). Only the owned bits are restored on undo.
- Signatured `radio_mgr.list_dirty` (+0x978).
- **TKV2** versioned persistence: asset pointer, legacy TKOV migration, transient-read retry.
- Runtime phase machine: `Idle` / `PendingApply` / `PendingSort` / `Ready`.
- Rate-limited repair when the wheel is closed.

### 4.2 Predicate-preserving EvictHook: `src/game/evict/{evict.s,build.sh,evict_bin.h}`, `src/game/evict_hook.{hpp,cpp}`

- 97-byte PIC stub at block +0x38600, state at +0x38700.
- Validates all 8 immutable vtable fingerprints (+0x00..+0x18) before touching anything.
- Swaps only +0x20, on `0xA350FA0` and `0xA350D40`.
- Seqlock-coherent (station, asset) check. When the station is Thrillbilly, writes `+0x64C = 1.0f`, then tail-calls the original predicate.
- Stub and origFn are immutable across hot-restart.
- Mandatory Thrillbilly readiness via `armedFor(station, asset)`.

### 4.3 Sentinel: `src/sink/native_sink.cpp`

- After 3 consecutive station misses, clears `MixerState::target` to `0xFFFF`. Retries saturate.

### 4.4 Signatures

- 7 new unique AOB signatures and 8 numeric `check.*` entries.
- 36 live checks in `src/game/sigs/PPSA38500-01.002.001.txt`.

## 5. Running live test log

Template for each entry:

```
### Entry N (YYYY-MM-DD, FW, GTA VI build, core sha256 prefix, start state)
- Checks: x/y matched
- Sort / order: ...
- EvictHook: armed / not armed on which vtables
- Duration and scenario: ...
- Unlocks / re-unlocks / repairs / retune storms / static reports: ...
- mdbg ops (failed): ...
- Notes: ...
```

### Entry 1 (2026-12-26, PS5 FW 4.03, GTA VI 01.002.001, core sha256 `4acab255...`, hot-restarted into a running game)

- Checks: 36/36 matched.
- Sort: engine-owned sort moved Thrillbilly to index 22 of 23.
- EvictHook: armed on both emitter vtables.
- Scenario: 49-minute soak, including driving out of the Thrillbilly rural area.
- Results: 1 unlock, 0 re-unlocks, 0 repairs, 0 retune storms, 0 static/cutoffs reported. 1,183,114 mdbg kernel R/W ops, 0 failed.
- Note: initial order showed 24000 -> 24000. The previous build had overwritten its saved original during an earlier re-unlock. A fresh game boot should capture 13500.

## 6. Remaining live checks and watchlist

If the issue is revisited, check these first.

- [ ] **Fresh game launch.** Verify order 13500 -> 24000 on unlock, and a clean undo back to 13500 / `0x12` on leaving.
- [ ] **Rapid zone crossings** (in / out / in). Also open the wheel across the boundary.
- [ ] **Fast travel and save reload outside the zone.** Confirm the station wrapper rebuilds and the asset pointer stays stable.
- [ ] **Hot-restart while parked outside the zone.** Confirm the EvictHook is reused seamlessly with no retune.
- [ ] **Interior and mission cutoffs.** The `0x08` lock tristate also bypasses the script `LOCK_RADIO_STATION` (0x6ACCAD7). Audio ducking runs downstream in the mixer and is unaffected.
- [ ] **Traffic-heavy areas.** EvictHook runs for all vehicle and portable emitters, so check mixer tick and underrun stats.
- [ ] **Clean quit while tuned outside the zone** (`/data/radio305/quit`). Thrillbilly should leave the wheel and retune cleanly, with no panic.

**If the symptom returns:**

1. Check `radio305.log` for `takeover:`, `evict`, `dropped off`, `repair`, or `sentinel 0xFFFF`.
2. Check whether another mod hooked vtable +0x20 on `0xA350FA0` or `0xA350D40`.
3. Check whether a different writer zeroes `+0x64C` or modifies `asset+1`. The writers are listed in section 2.1.
4. Compare against the Entry 1 numbers in section 5.
