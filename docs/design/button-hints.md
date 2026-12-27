# Radio 305 button hints: UX and architecture spec

Status: **core implemented on the PS5 native wheel path; future HUD overlay extensions remain design.** Date 2026-12-27. Target: the PS5 native radio wheel in GTA VI, on `alpha`.

Implemented in: `src/game/radio_hint.{hpp,cpp}` (controller, view model, `IHintRenderer`, `NativeWheelHintAdapter`, `HintStyle`, `InputDevice`, modes), `src/config.{hpp,cpp}` (`wheel_hint=off|minimal|auto|always` with legacy migration), `src/game/settings_menu.{hpp,cpp}` (4-stop "Wheel Button Hint" stepper and hot-restart schema guard), `src/sink/native_sink.{hpp,cpp}` (hint line source and override), and `src/main.cpp` (wiring, live Settings updates). ConflictWarning has only the state + banner path in `radio_hint.cpp` (blocked-action detection and the 1500 ms timer are [FUTURE], not implemented); `setSuppressed()` pause-menu/cutscene suppression and the Ambient state (a reserved enum value only, never produced by `RadioHintController`) are [FUTURE] live wiring in `NativeSink`.

Future adapter extensions only (not implemented, no config/Settings keys): non-PS5 live rendering, animated pills, and a scale/safe-zone visual overlay.

Legend: **[EXISTS path:line]** = in the tree today. **[IMPLEMENTED path]** = implemented in the tree at the cited files. **[FUTURE]** = future adapter extension, not implemented. **[PROPOSED]** = new in this spec. Anything not marked is a constraint from the project notes, not re-verified here.

Scope guard: nothing below assumes an engine API, a NUI/HUD hook, or a draw path. The only text channel we have is the game's text object plus its `~INPUT_...~` glyph markup.

---

## 0. Ground truth today

| Fact | Where |
|---|---|
| The hint is one composed line under the song name, built by `buildHint` | [EXISTS src/sink/native_sink.cpp:453-471] |
| Hint strings: `kHintSkip`, `kHintInputs`, `kHintInputOnly` | [EXISTS src/sink/native_sink.hpp:131-133] |
| Pause/Play glyph is `~INPUT_SCRIPT_RUP~` (left of the line) | [EXISTS src/game/radio_hint.cpp] |
| Hint gated by `setHint` (`hint_`); off = no hint and no file override | [EXISTS src/sink/native_sink.hpp:119; src/sink/native_sink.cpp:567, 576-577] |
| Skippable and pause state set via `setControls` / `setSkippable` | [EXISTS src/sink/native_sink.hpp:170-181] |
| Multi-input (`channels_ > 1`) drives "Input" | [EXISTS src/sink/native_sink.hpp:167; src/sink/native_sink.cpp:577] |
| Override file `/data/radio305/wheel-hint.txt`, polled once per second, 2 lines, 200-char clamp | [EXISTS src/sink/native_sink.hpp:133; src/sink/native_sink.cpp:493-516] |
| Override applies only when skippable (`buildHint` ignores it otherwise) | [EXISTS src/sink/native_sink.cpp:455-458] |
| `wheel_hint` is `off \| minimal \| auto \| always` (default `auto`), legacy booleans migrate (`0/false/no -> off`, `1/true/yes/on -> always`) | [IMPLEMENTED src/config.hpp, src/config.cpp; parseHintMode in src/game/radio_hint.cpp] |
| Settings row "Wheel Button Hint" is a **4-stop stepper** `Off/Minimal/Auto/Always` (UI 1-based) | [IMPLEMENTED src/game/settings_menu.cpp, src/game/settings_menu.hpp; live wiring in src/main.cpp] |
| Hint controller, view model, `IHintRenderer`, `NativeWheelHintAdapter`, `HintStyle`, `InputDevice` | [IMPLEMENTED src/game/radio_hint.hpp, src/game/radio_hint.cpp] |
| Native sink consumes the controller's wheel line / override | [IMPLEMENTED src/sink/native_sink.hpp, src/sink/native_sink.cpp; wired in src/main.cpp] |
| Settings has 12 rows; `SR_SETTINGS_MAX_ROWS = 12`; CoverSource row is conditional | [EXISTS src/game/settings_menu.cpp:122-152; src/game/settings/settings_abi.h:24] |
| Live label modes: `live_label=0 / watch / 1` (config), stepper 0..2 (Settings) | [EXISTS src/config.cpp:140-143, 185; src/game/settings_menu.cpp:150-152; src/main.cpp:302-304] |
| `WheelRefresh` Off returns before any work | [EXISTS src/game/wheel_refresh.cpp:89] |
| Quiet/gap/serve timings in `WheelRefresh` | [EXISTS src/game/wheel_refresh.cpp:17] |
| Gesture timings (35 ms release, 1500 ms max hold); events Previous/Next/NextChannel/TogglePause | [EXISTS src/game/trigger_gesture.hpp:23, 25] |
| `TriggerGesture::active()` (a gesture is in progress) | [EXISTS src/game/trigger_gesture.hpp:72] |
| " (paused)" suffix is added in several source paths, not in the hint | [EXISTS src/source/station_switch.cpp:287, 319, 367, 400; src/sink/native_sink.cpp:42-64] |
| Hint markup (glyphs) is allowed in the station text | [EXISTS src/game/station_takeover.hpp:85] |
| Wheel text sanitiser strips `~` from song text (not from the override file) | [EXISTS src/game/wheel_text.hpp:18] |

**Consequence:** the states, timers, controller, adapter, 4-stop `wheel_hint` mode, and Settings stepper are implemented on the native PS5 wheel path. ConflictWarning has only the state + banner path in `radio_hint.cpp` (blocked-action detection and the 1500 ms timer are [FUTURE], not implemented); `setSuppressed()` pause-menu/cutscene suppression and the Ambient state (a reserved enum value only, never produced by `RadioHintController`) are [FUTURE] live wiring in `NativeSink`. The remaining design-only surface is the future HUD overlay adapter (non-PS5 live rendering, animated pills, scale/safe-zone positioning); the native adapter ignores `HintStyle`.

---

## 1. Interaction and state spec

### 1.1 How the native wheel maps onto the states

GTA VI renders the station label only while the radio wheel is open. So passive driving has no hint surface at all.

| Native situation | State | What we draw |
|---|---|---|
| Wheel closed (passive driving, on foot) | **Hidden** | Nothing. We may pre-arm the text (below), which the game does not show. |
| Wheel open on another station | **Hidden** | Nothing. Our hint state is not evaluated. |
| Wheel open on ours, controller not yet collapsed | **Ambient** (reserved enum value only; never produced by `RadioHintController` today; [FUTURE]) | The P0+P1 line (same pixels as ExpandedWheel; see note) |
| Wheel open on ours, mode Always | **ExpandedWheel** | P0+P1 line |
| Wheel open on ours, Auto collapsed at last close, or mode Minimal | **CompactPill** | P0 line (P1 only as fallback) |
| Wheel open on ours, a blocked trigger was just pressed | **ConflictWarning** (state + banner path only; blocked-action detection and timer [FUTURE]; not wired in NativeSink yet) | One P2 line, 1500 ms, then back to the previous state |

Notes:
- Ambient and ExpandedWheel are intended to render identically. They differ only in whether the controller may collapse on close. **Recommendation:** keep Ambient as a controller state for logs and checks, not a visual state. If that adds no value, drop it. Today `HintUiState::Ambient` is a **reserved enum value only**: `RadioHintController::uiState()` never produces it (it returns `ExpandedWheel` or `CompactPill`); Ambient is [FUTURE].
- **Ambient, ConflictWarning and suppression are [FUTURE] live wiring in NativeSink:** the controller has `setSuppressed()` (hides the UI state when true) and the ConflictWarning state/banner path (`uiState()` returns `ConflictWarning` when `caps.inputConflict` is true; `buildViewModel()` copies `conflictText` into `conflictBanner`), but `NativeSink` wires none of them yet: `applyCapsLocked()` always passes `inputConflict=false` and an empty `conflictText`, and never calls `setSuppressed()`. `HintUiState::Ambient` is a reserved enum value only and is never produced. The Ambient classification, the 1500 ms ConflictWarning timer and blocked-action detection are [FUTURE] and NOT implemented in `radio_hint.cpp`.
- **Pre-arm on close [PROPOSED]:** when the wheel closes, the next-open text is written while hidden. This prevents a blank first frame when the user opens the wheel with `live_label=0`, because `WheelRefresh` does nothing when Off ([EXISTS src/game/wheel_refresh.cpp:89]) and so does not rebuild the label. The write path must reuse the existing text-object write from the takeover. It touches game memory, so it needs a Codex CONCUR before live use (AGENTS rule for hooks and text writes).

### 1.2 State table (controller)

| State | Entry | Exit | Content |
|---|---|---|---|
| Hidden | Wheel closed, or on another station, or no capability | Wheel open on ours with at least one capability | Nothing |
| Ambient | Wheel open on ours, Auto, no collapse pending or applied ([FUTURE]; `HintUiState::Ambient` is a reserved enum value only and never produced by `RadioHintController` today) | Collapse applied at close (to CompactPill), or Always/Minimal | P0+P1 |
| ExpandedWheel | Mode Always; or Auto after a NextInput gesture in this open | Close (Auto: collapse decision made here) | P0+P1 |
| CompactPill | Mode Minimal; or Auto after a collapse applied at close | Auto reset (debounced capability change, or new game boot) | P0 (P1 fallback) |
| ConflictWarning | Blocked trigger pressed (see 1.5; only the state + banner path exists in `radio_hint.cpp` when `caps.inputConflict` is true; blocked-action detection and the 1500 ms timer are [FUTURE], not implemented; not wired in `NativeSink` yet) | 1500 ms timeout [FUTURE], or wheel close | One P2 line |

### 1.3 Timing and debounce rules

| Rule | Value | Behaviour |
|---|---|---|
| Session qualifies | 400 ms on-ours dwell | A session counts only if the wheel stayed on ours for at least 400 ms. Rapid scrolling through stations never counts as an open. |
| Open dwell collapse | 6000 ms (cumulative open time on ours) | Schedules a pending collapse. The timer **pauses while `TriggerGesture::active()`** is true. |
| Session collapse | 3 qualifying sessions | Schedules a pending collapse. |
| Gesture collapse | Any non-switch gesture (TogglePause, Previous, Next; NextChannel excluded) | Schedules a pending collapse. |
| Collapse apply | Wheel close only | Pending collapse is applied **only on close**, never while the user is reading. |
| Capability flap | 1000 ms stable | The displayed native wheel line updates immediately on a capability change (skippable or multi-input). Auto re-expansion is debounced by 1000 ms: sustained capability losses commit after 1000 ms without re-expanding, and subsequent sustained gains re-expand Auto. This stops track-transition blips from resetting Auto. |
| Pause flap | none (exempt) | Pause<->Play and the " (paused)" suffix never reset Auto. They are not capability changes. |
| Input device switch | 150 ms stable | Glyph set swaps only after 150 ms stable (KBM/pad plug events). |
| Animation budget | 120-180 ms ease-out, cancellable | Only for future overlay adapters. On the PS5 native wheel: **instant**, gated by `WheelRefresh` (no animation control exists). |

Checkable against the existing code: the trigger release debounce is 35 ms and the max hold 1500 ms ([EXISTS src/game/trigger_gesture.hpp:25]). Those are gesture timings, not hint timings; do not conflate them.

### 1.4 Collapse logic (pseudo-code)

```
on wheel open (ours):   openAt = now; openDwell = 0
on wheel open (other):  nothing counted
while open on ours:
    if !gesture.active(): openDwell += dt
    if openDwell >= 6000: pendingCollapse = true
on wheel close:
    if openDwell >= 400:  sessions += 1
    if sessions >= 3:     pendingCollapse = true
    if pendingCollapse:   state = CompactPill (Auto)
    pendingCollapse = false; openDwell = 0
on non-switch gesture:  pendingCollapse = true   (applied at next close)
on sustained capability gain after 1000 ms (skippable or multi-input): auto = re-expand (Ambient)
    (the displayed line already updated immediately; a sustained loss commits after 1000 ms without re-expanding)
```

The Pause flap never enters this logic.

### 1.5 ConflictWarning [EXISTS src/game/radio_hint.cpp: state + banner path only; blocked-action detection, the 1500 ms timer and NativeSink wiring are [FUTURE]]

- **Status:** only the state and banner path exist in `radio_hint.cpp`: `uiState()` returns `ConflictWarning` when `caps.inputConflict` is true, and `buildViewModel()`/`render()` emit `conflictText` as the banner. Blocked-action detection and the 1500 ms timer are [FUTURE] and NOT implemented in `radio_hint.cpp`. `NativeSink` does not wire it yet: `applyCapsLocked()` always passes `inputConflict=false` and an empty `conflictText`, so no live trigger produces the warning today.
- **Trigger ([FUTURE], not implemented):** `TriggerGesture` produces events regardless of capability (its `feed` takes only the wheel-open flag and the pad word, [EXISTS src/game/trigger_gesture.hpp:30]). The intended controller check is the capability: a Skip gesture with `skippable == false` (Spotify idle or DLNA), or Triangle with pause `None`. Today the controller only consumes the pre-set `caps.inputConflict` flag.
- **Copy:** "No skip" / "No pause" (2 words each, matching the microcopy rule); supplied through `HintCapabilities::conflictText` ([EXISTS src/game/radio_hint.hpp:45]).
- **Duration ([FUTURE], not implemented):** intended 1500 ms, then back to the state before. Cancelled on wheel close. No timer exists in `radio_hint.cpp` today.
- **[FUTURE]** A gesture still active while the action set changes (skippable flips) also shows nothing new; the intended controller waits for the gesture to end so the hint doesn't promise a skip a held trigger is about to consume.

---

## 2. Hint layout and prioritisation

### 2.1 Priority tiers

| Tier | Action | PlayStation glyph (existing strings) | Shown in | Notes |
|---|---|---|---|---|
| P0 Core | TogglePause | `~INPUT_SCRIPT_RUP~ Pause` / `Play` [EXISTS src/game/radio_hint.cpp] | CompactPill, ExpandedWheel, Ambient | Leftmost |
| P0 Core | SkipTrack | `~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip` [EXISTS src/game/radio_hint.cpp (glyphFor, buildEntries)] | CompactPill, ExpandedWheel, Ambient (only when skippable) | Middle |
| P0 cap | - | - | Max **2** in CompactPill | |
| P1 Secondary | NextInput | `~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input` [EXISTS src/game/radio_hint.cpp (glyphFor, buildEntries)] | ExpandedWheel; CompactPill fallback when P0 is empty | Rightmost. Max **6** slots in ExpandedWheel; **3** real Radio 305 actions exist today (Pause, Skip, Input). The cap is headroom, not content. |
| P2 Contextual | ConflictWarning | state + banner path only in `radio_hint.cpp` when `caps.inputConflict` is true (1.5); blocked-action detection and 1500 ms timer are [FUTURE], not implemented; not wired in NativeSink yet [FUTURE] | Any, transiently | Replaces the line for 1500 ms |

Order today matches the spec: pause left, skip middle, input right ([EXISTS src/game/radio_hint.cpp buildEntries, NativeWheelHintAdapter::render]).

### 2.2 Microcopy rules

- Verb + noun, **max 2 words**: "Pause", "Play", "Skip", "Input".
- **No omitted glyphs:** slash (`~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~`, either trigger) distinguishes Skip from plus (`~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~`, chord together) for Input; every enabled entry emits its glyph. [EXISTS src/game/radio_hint.cpp NativeWheelHintAdapter::render: joins entries with `"   "`.]
- Copy changes need approval (2.2 is a rule, not an approved list).

### 2.3 Platform glyph table

| Platform | Pause/Play | Skip | Input | Status |
|---|---|---|---|---|
| PlayStation | `~INPUT_SCRIPT_RUP~` | `~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~` | `~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~` | Individual `~INPUT_SCRIPT_*~` tokens verified live; slash/plus composition pending live visual check |
| Xbox | `[Y]` | `[LT]/[RT]` | `[LT]+[RT]` | **Reference only.** The PS5 native path uses `~INPUT_...~` tokens; no Xbox tokens exist in the repo. Do not ship a literal `[Y]` into the game label without a live check. |
| KBM | `[P]` | `[<]/[>]` | `[Tab]` | **Reference only.** Same caveat. Live check only if the game accepts KBM on PS5; otherwise host-only. |

Risk: a literal bracket string on the wrong platform would show as text, not a glyph. Keep Xbox and KBM behind the adapter (section 3) until verified.

### 2.4 Configuration and Settings

**`wheel_hint` modes [IMPLEMENTED src/config.hpp, src/config.cpp]:** `off | minimal | auto | always`, default `auto`.

| Mode | Behaviour |
|---|---|
| off | No hint, no file override (matches the `hint_` gate, [EXISTS native_sink.cpp:567, 576]) |
| minimal | CompactPill always (P0, P1 fallback) |
| auto | Ambient/ExpandedWheel first, then collapse rules (1.3-1.4) |
| always | ExpandedWheel always (today's behaviour for `wheel_hint=1`) |

**Legacy migration [IMPLEMENTED src/config.cpp, parseHintMode in src/game/radio_hint.cpp]:**
- `0`, `false`, `no` -> `off`
- `1`, `true`, `yes`, `on` -> `always` (keeps current behaviour exactly)
- The default changes from today's `true` (always, [EXISTS src/config.hpp:88]) to `auto`. **This is a visible change for users who never set the key.** Needs the user's sign-off (see section 5).

**Downgrade:** an old build reads `wheel_hint=auto` through `isBoolStr` ([EXISTS src/config.cpp:148-151]), which rejects non-bool text. The old parser then keeps its default (true = always). That is acceptable. **Verify the reject path in the checklist**; this spec does not assume the exact log or fallback behaviour.

**Settings row [IMPLEMENTED src/game/settings_menu.cpp, src/game/settings_menu.hpp; wiring in src/main.cpp]:** "Wheel Button Hint" is a 4-stop stepper, `1=Off, 2=Minimal, 3=Auto, 4=Always` (UI 1-based), using the same pattern as Live Label ([EXISTS settings_menu.cpp:150-152]).
- Row count stays **12/12**: the row is replaced, not added.
- `SR_SETTINGS_MAX_ROWS` and `settings_abi.h` are **not** changed, so `src/game/settings/build.sh` does not need to run. Verify with a diff check.
- The row's type changes BOOL -> UINT32 (see 3.3, the hot-restart hazard).

**File override `/data/radio305/wheel-hint.txt` [EXISTS, rules IMPLEMENTED src/sink/native_sink.cpp, src/game/radio_hint.cpp]:**
- Applies **only when skippable and mode != off** (today: skippable is checked in `buildHint`, [EXISTS native_sink.cpp:455-458]; the `hint_` gate is at [EXISTS native_sink.cpp:567, 576]). Any non-off mode, including minimal.
- Line 1 replaces the hint for several inputs; line 2 (optional) for one input.
- Replaces the **whole** line, including glyphs. Plain text is allowed; `~` markup is allowed.
- 200-char clamp per line [EXISTS native_sink.cpp:508]; 1-second poll [EXISTS native_sink.cpp:494-495].

---

## 3. Adapter architecture and trade-offs

### 3.1 Components [IMPLEMENTED src/game/radio_hint.hpp, src/game/radio_hint.cpp]

| Component | Role | Status |
|---|---|---|
| `RadioHintController` | Owns the states (section 1), timers, debounce, collapse logic. Pure host C++, no game memory. Testable on the host. | [IMPLEMENTED src/game/radio_hint.{hpp,cpp}] |
| `IHintRenderer` | Interface: `render(HintViewModel, HintStyle)`. | [IMPLEMENTED src/game/radio_hint.{hpp,cpp}] |
| `HintStyle` | `{ float scale; float safeZoneX, safeZoneY; bool reducedMotion; }`. Accepted by the interface; the native adapter ignores it (no HUD layout API). | [IMPLEMENTED src/game/radio_hint.{hpp,cpp}; visual use is a FUTURE adapter extension] |
| `InputDevice` | `{ PlayStation, Xbox, Kbm }`. PlayStation on the PS5 native path; Xbox/KBM glyph strings exist in the adapter but are not live-verified. | [IMPLEMENTED src/game/radio_hint.{hpp,cpp}; non-PS5 live rendering is FUTURE] |
| `NativeWheelHintAdapter` | The one implementation on the PS5. Wraps the existing `NativeSink` path: `setControls`, `setSkippable`, `setMultiInput`, `setHint`, `buildHint` [EXISTS native_sink.hpp:119-181; native_sink.cpp:453-471]. Writes the composed string through the existing `textGen_` path. No new game write except pre-arm. | [IMPLEMENTED src/game/radio_hint.{hpp,cpp}, src/sink/native_sink.{hpp,cpp}] |
| Future HUD overlay adapter | Non-PS5 live rendering, animated pills, scale/safe-zone visual overlay. No draw path exists today. | [FUTURE adapter extension, not implemented] |

### 3.2 Why these are isolated, not config keys (future HUD overlay extensions)

| Concern | Why it sits behind the adapter | Why not a PS5 config key or a hook |
|---|---|---|
| Scale | The native label is laid out by the game. | A `hint_scale` key would do nothing on PS5. A no-op key is a lie to the user. |
| Safe-zone offsets (ultrawide, 4K) | Only a future overlay could position a hint. | The game owns the label position; we have no layout hook. An invented HUD hook is out of scope. |
| Blur or scrim pills | Needs a draw path (an overlay quad or HUD element). | We have none, and no NUI. Not exposed as config. |
| KBM hot-swap | Glyph choice is per device; the adapter decides what to emit. | The pad word we read is only the held bits ([EXISTS src/game/trigger_gesture.hpp:24]); we do not read device type. A KBM key would promise detection we cannot do. |
| Reduced motion | Only the overlay path would animate (1.3). | The native wheel has no animation control. |

**Rule:** a feature that cannot be implemented in the current adapter stays out of config and out of Settings until an adapter can honour it.

### 3.3 Hot-restart Settings schema safety

**What exists [EXISTS]:**
- `install()` resets reuse flags each time ([EXISTS src/game/settings_menu.cpp:157-163]).
- Reuse of the text and tab stubs is allowed only if the old stub can be disabled ([EXISTS settings_menu.cpp:392-412]) and its code matches the current build ([EXISTS settings_menu.cpp:417]). Otherwise `Refused`.

**The new hazard [IMPLEMENTED guard in src/game/settings_menu.cpp]:** the hint row changes type from BOOL/TOGGLE to UINT32/STEPPER. In a game session where the Audio tab was **already populated** with the old schema, a reinstall with the new row table would read the wrong type. The schema guard runs on both the reuse path and the clean-remove/reinstall path whenever the existing block has `magic == SR_SETTINGS_MAGIC` and `audioCalls > 0`, comparing the full `SettingsRowDesc` schema fields (`rowCount`, `titleHash`, `sortKey`, `memberType`, bounds, `step`, `widget.kind`, `widget.aux`) with our row table and refusing with the message `"incompatible row schema after Audio tab populated"` (`"reused settings block has incompatible row schema after Audio tab populated"` on the reuse path, `"existing settings block has incompatible row schema after Audio tab populated"` on clean reinstall). A compatible clean reinstall preserves `audioCalls` (`remove()` keeps `magic` and `audioCalls` in the block), so the guard still applies; unreadable existing state fails closed on the reuse path (`"reused settings state is unreadable"`).

**Rules:**
1. **Safe:** the Audio tab not yet populated in this game process, or a fresh game boot. The game builds rows from our adder, so there are no stale descriptors.
2. **Reuse and clean-remove/reinstall allowed only if** the existing block's `SettingsShared.rows[]` (our descriptor table, [EXISTS settings_abi.h:111]) matches our row table in the full schema fields (`rowCount`, `titleHash`, `sortKey`, `memberType`, bounds, `step`, `widget.kind`, `widget.aux`) whenever `magic == SR_SETTINGS_MAGIC` and `audioCalls > 0`. If it does not, refuse with the actual schema refusal message: "incompatible row schema after Audio tab populated" (restart the game to change Wheel Button Hint).
3. **Never** patch the stale rows in place. A restart is the only safe fix.
4. Changing the schema without a stub change keeps `settings_abi.h` and `settings_bin.h` untouched. If a check needs an ABI field, that is a build.sh change and needs its own review.

---

## 4. Verification checklist

Run live steps one at a time, per the AGENTS console rules (one payload at a time, ask before anything that interrupts playback, user loads homebrew).

### 4.1 Host unit (new and extended tests)

- [ ] **Controller state machine** [EXISTS `tests/radio_hint_test.cpp`]: every transition in 1.2, including Hidden from passive driving.
- [ ] **Session counting:** rapid scrolling (wheel on another station between opens) counts 0 sessions; a 399 ms open counts 0; a 400 ms open counts 1.
- [ ] **Collapse only at close:** 6000 ms open dwell sets pending, not applied; state changes only on the close event.
- [ ] **Gesture pauses the dwell timer:** a held trigger freezes openDwell (uses `TriggerGesture::active()`, [EXISTS trigger_gesture.hpp:72]).
- [ ] **Non-switch gesture collapses; NextChannel does not** (trigger_gesture.hpp:23 events).
- [ ] **Capability flap debounce:** the displayed line updates immediately; skippable toggling every 500 ms never resets Auto; a sustained loss commits after 1000 ms without re-expanding; a subsequent sustained gain re-expands Auto.
- [ ] **Pause flap exempt:** Pause<->Play and " (paused)" leave Auto untouched (native_sink.cpp:43-47 suffix).
- [ ] **Input-device debounce 150 ms:** plug and unplug within 150 ms emits no glyph change.
- [ ] **Legacy migration:** `0/false/no -> off`, `1/true/yes/on -> always`, invalid text rejected (config.cpp:148-151 path).
- [ ] **buildHint matrix** [EXISTS tests/native_sink_test.cpp; extend]: every (skippable, pause, multiInput) combination against the tier rules in 2.1. Slash for either trigger (Skip) vs plus for the chord (Input).
- [ ] **Override rules:** applies only when skippable and mode != off; clamp 200 chars; line 2 used for single input.
- [ ] **Max-slot caps:** CompactPill max 2; ExpandedWheel max 6; overflow truncated, never silently dropped mid-line.
- [ ] **Adapter contract:** a non-default `HintStyle` on the native adapter logs once and changes no output.
- [ ] **Settings row:** 12 rows; no change to `settings_abi.h` (diff check); stepper values 1-4 map to Off/Minimal/Auto/Always.
- [ ] **wheel_refresh.cpp:89 Off path:** no writes when live_label=0 (existing test [EXISTS tests/wheel_refresh_test.cpp]: extend).
- [ ] **ConflictWarning [FUTURE live wiring in NativeSink]:** a blocked trigger shows P2 for 1500 ms and reverts; cancelled by wheel close.
- [ ] Full suite: `cmake --build $HOSTBUILD && (cd $HOSTBUILD && ctest)` (47 suites on alpha).

### 4.2 Live PS5 (user confirms each step)

- [ ] **Passive driving:** no hint drawn; the wheel closed means no text on screen.
- [ ] **Wheel open on ours, first open:** no blank first frame, with live_label=0 and with live_label=1.
- [ ] **Rapid station scrolling** (L2/R2 across stations, no pause): no session counted; no collapse.
- [ ] **Three 400 ms opens:** collapse to CompactPill at the third close, not mid-read.
- [ ] **Pause<->Play:** the Pause/Play label flips; the hint does not reset Auto.
- [ ] **Track transition with skippable blips:** no reset of Auto.
- [ ] **live_label=0 vs live_label=1:** the open label shows a new song at once only with 1 (WheelRefresh On); 0 keeps the previous label until reopen.
- [ ] **Spotify idle / Not signed in / Starting:** no Skip in the hint; no ConflictWarning spam; "No skip" appears only on a real trigger press.
- [ ] **Local / DLNA / AirPlay inputs:** their skippable and pause states show the right hint.
- [ ] **Pause menu and cutscene [FUTURE live wiring: setSuppressed() not called by NativeSink yet]:** no hint drawn while the game suppresses the wheel.
- [ ] **wheel-hint.txt override:** appears within 1 s; applies only when skippable; reverts when the file is deleted.
- [ ] **Legacy config:** an existing `wheel_hint=1` keeps today's look; `wheel_hint=0` gives no hint.
- [ ] **Downgrade:** the old build with `wheel_hint=auto` still shows the hint (default true) and logs the reject.
- [ ] **Settings hot-restart:** change the hint in Settings before the Audio tab opens: works. After the Audio tab was populated in the same game: refused with the reason in 3.3, no corruption, and the game stays stable.
- [ ] **Pre-arm:** after a close, the next open shows the text at once (no flash of blank).
- [ ] No freezes; no underruns added by the hint path (the hint path shares the sink thread, so check the 5 s stats).

---

## 5. Open decisions for the user

1. **Default change:** `wheel_hint` default is now `auto` (visible to every user who never set the key). Kept as implemented unless the user prefers `always` as default.
2. **ConflictWarning copy** ("No skip" / "No pause") and the 1500 ms duration: copy is supplied through `HintCapabilities::conflictText`; the 1500 ms timer and blocked-action detection are [FUTURE] and NOT implemented in `radio_hint.cpp`; copy changes still need approval (2.2); live wiring in `NativeSink` is [FUTURE].
3. **Ambient** as a visible state or only a controller state (recommendation: controller only): today `HintUiState::Ambient` is a reserved enum value only and is never produced by `RadioHintController`; Ambient is [FUTURE] and not wired in `NativeSink`.
4. **Xbox and KBM glyph tokens:** no verified source in the repo. PS5 live path only; non-PS5 live rendering is a future adapter extension.
5. **Pre-arm write:** touches game text memory. Needs Codex CONCUR before live use.
6. **Settings row type change** BOOL -> UINT32: schema guard implemented on both reuse and clean-remove/reinstall paths when `magic == SR_SETTINGS_MAGIC` and `audioCalls > 0` (full `SettingsRowDesc` schema comparison); rows stay 12 and `settings_abi.h` is unchanged.
