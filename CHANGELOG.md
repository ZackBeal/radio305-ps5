# Changelog

All notable changes to this project. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/). Dates are the commit dates. 0.1.0 collects everything up to the first release, grouped by development stage.

## [1.1.1-alpha.2] - 2026-12-31

Pre-release from the `alpha` branch.

### Added
- **Experimental, unverified: GTA VI PPSA38500 01.003.x.** A built-in table and audited-build entry that assume the game binary is the same as PPSA01547 01.003.001. Nobody has checked that on this title. All 36 live checks must match or nothing is installed, but they cannot prove the rest of the binary is identical, so the game may crash.
- **Firmware 14.23, 14.40 and 14.42 (untested):** the payload SDK's C runtime is rebuilt from a pinned later commit that has their kernel offsets. Earlier releases do not run on these firmwares.

### Changed
- "protection change failed" now logs the block address, the SDK's result and the protection read back.
- Consoles that refuse to read the game's execute-only code (mdbg fails, leaves a stale buffer or zero-fills) are detected once per game session: the song-line hook and the settings menu are disabled and logged as off, while the mixer, station takeover, wheel text/art and controls keep working without detaching the game.

### Tested
- Host CTest suite (58/58) and PS5 builds.
- PS5 firmware 4.03 with GTA VI PPSA01547 01.003.001 and FGNG 1.0.0: a fresh game start (before the code-read probe was added), then the final build over the running game: 36/36 live checks, steady audio, and a Settings menu change saved.
- Not tested: PPSA38500 01.003.x, and any firmware other than 4.03.

## [1.1.1-alpha.1] - 2026-12-31

Pre-release from the `alpha` branch, built on v1.1.0.

### Added
- **Built-in audited signature table for GTA VI PPSA01547 01.003.001** (95 signatures, 36 live checks), with full feature parity: audio mixer, station takeover, NoTrackHook, EvictHook, BC7 wheel album art, live wheel label refresh, and Pause > Settings > Audio with its 12 rows.
- **Multi-Title-ID support** (PPSA38500 and PPSA01547, plus a validated `title_id=` override): atomic `(pid, base, titleId)` snapshots, multi-table selection, and fail-closed safety gates (at least 8 live checks, a `meta.title_id` check for `sigs_unchecked=1`, no cross-title fallback, and unaudited-build gating for the Settings menu and NoTrackHook).
- **PPSA01547 bootstrap coexistence with `ps5-fg-ng`** (PR #281): RELRO tail windows plus safe `.bss` pocket windows when the shared `.bss` tail overlaps another mod's reserved area.

### Changed
- **Foreign wave-player slot-0 hooks** are validated via execute-permission checks, supporting hooks in low memory as well as high memory, rejecting non-executable/unmapped pointers, and re-verifying the slot before publication.
- **Bounded 15 s startup signature grace window** per game process, so early-boot games are not permanently rejected while still loading, without delaying hot-restarts.
- WavePlayer ABI checks and `mixer.c` bounds guards; upgraded `sigscan` (`export --title`, `diag`, opt-in `allowAgree`) and hardened `radio-probe`.

### Fixed
- **Dynamic eboot image base:** `GameMemory::imageBase()` follows relocated game processes on firmware 14.42+ instead of assuming 0x400000, across the mixer, station takeover, Thrillbilly EvictHook, and Pause > Settings > Audio (ported from PR #6 by @asierdeltoya).

### Tested
- Host CTest suite (58/58) run at both 0x400000 and relocated base 0x6234000.
- Live-verified on PS5 firmware 4.03 with GTA VI PPSA01547 01.003.001 alongside `ps5-fg-ng` (PR #281): 36/36 live checks, safe `.bss` pocket bootstrap, 1.00 players/tick with 0 underruns and 0 failed kernel R/W, station takeover, BC7 wheel art, live label refresh, L2+R2 input switching, and Pause > Settings > Audio.

### Documentation
- Rewrote `README.md` (landed after the v1.1.0 tag).

## [1.1.0] - 2026-12-29

Stable release: the alpha line promoted to `main`.

### Added
- **AirPlay 1 (RAOP/DACP), DLNA MediaRenderer and the in-game Radio 305 Settings section** are now on stable `main` (introduced in 1.1.0-alpha.1): AirPlay 1 input with DACP remote control and `airplay_boost_db`, DLNA MediaRenderer (MP3, WAV and raw L16), and up to 12 live rows in Pause > Settings > Audio (`settings_menu=1`, default on). Opt-in with `airplay=1` and `dlna=1`; see [docs/CONFIGURATION.md](docs/CONFIGURATION.md).
- **Progressive wheel button hints and Triangle play/pause:** play/pause on the radio wheel moved from L3 to Triangle (`~INPUT_SCRIPT_RUP~`). Added `RadioHintController` driven by `wheel_hint=off|minimal|auto|always` (default `auto`; legacy `0` and `1` still accepted), with unambiguous wording where `/` means either button and `+` means together. `/data/radio305/wheel-hint.txt` overrides the hint text live while the input is skippable. The **Wheel Button Hint** row in Pause > Settings > Audio is a 4-stop stepper (Off / Minimal / Auto / Always), with a fail-closed row-schema guard on hot-restart reuse and reinstall.
- **Health snapshot and tiered logging:** `/data/radio305/health.txt` is rewritten atomically every 60 s, omitting track titles and artists by default (opt in with `health_tracks=1`). `log_level` accepts `err`, `warn`, `info` or `debug` (default `info`), Soloist error/cover URLs are redacted and logged Soloist titles are sanitized and truncated, and logs rotate automatically: `radio305.log` and `slx.log` at 4 MiB, `launch.log` at 256 KiB, keeping the prior crash log on restart.
- **Soloist hang supervision:** `SoloistLink` detects a stalled WebSocket (15 s ping, 30 s stall, three consecutive stalls) and stalled or silent PCM (35 s missing, 60 s silent), then publishes an identity-verified `/data/soloist/hang` report so `sr-launch` restarts `slx` within a per-window kill budget.

### Changed
- Bumped the `port/slx` submodule to v0.1.7: shadow-sync Phases 1-3 with planned recycling via `/data/soloist/shadow-full`, FakePulse `AUDIO_SIGNAL`, PS5 DNS resolution, and ABI/trampoline hardening.
- Updated `README.md` and `docs/audio-flow.svg` to include AirPlay 1 and DLNA inputs and reflect Soloist hang supervision.

### Fixed
- **Thrillbilly geofence retune and wheel blip-storm:** added `EvictHook`, hooking the vehicle and portable-radio eviction-predicate vtable slots to hold `station+0x64C` at 1.0f, along with engine-owned station sorting through `list_dirty` with dynamic `asset.order` placement (`maxOrder + 1000`, clamped to 24000..99999) and the original order saved in `TKV2` for undo across restarts.
- **Static QA hardening** across HTTP, TLS, DNS, mDNS, AirPlay, DLNA, audio, game hooks and the launcher: strict port parsing and TLS truncation checks, DNS source-address and QR validation, tiered mDNS reply rate limits, bounded RTP gap tracking, 16 KiB ALAC payload support, UPnP AVTransport state-machine and RFC 7230 path/header hardening, wheel-close gesture reset, non-blocking launcher payload sends with whole-send deadlines and `SO_LINGER` on error, and CI test reliability fixes.

### Tested
- Live-verified on PS5 firmware 4.03 with GTA VI PPSA38500 01.002.001 (including a 38-minute soak with zero re-unlocks or off-air transitions) alongside FGNG; host CTest suite green.

## [1.1.0-alpha.1] - 2026-12-15

Pre-release from the `alpha` branch, built on v1.0.6 (`main` and `dev`).

### Added
- **AirPlay 1 (RAOP) input**, native in `radio305-core.elf` (no slx or Soloist): mDNS discovery on UDP 5353, RTSP on `airplay_port` (9206), RSA/AES stream decryption, ALAC and L16 audio, DMAP track metadata and album art on the wheel. Opt-in with `airplay=1` or the **AirPlay Input** row.
- **AirPlay remote control** over DACP (iOS and macOS senders): L2/R2 skip the track, and L2 + R2 pauses or resumes the sender when you switch inputs.
- **AirPlay Gain (dB)** (`airplay_boost_db`, default 6, range -24..18). AirPlay uses a fixed unity digital volume, so the phone's volume slider does not change the level, as with Spotify Connect.
- **DLNA MediaRenderer input** (opt-in `dlna=1`), native in `radio305-core.elf`: MP3, WAV (PCM or float) and raw L16, DIDL-Lite metadata, chunked HTTP.
- **In-game Settings section** in Pause > Settings > Audio, titled Radio 305: up to 12 live rows (volumes and gains, input switches, Online Covers, wheel album art and hint, Live Label Mode), saved to `config.txt` as they change. `settings_menu=0` hides it.
- Config keys: `spotify`, `settings_menu`, `airplay`, `airplay_port`, `airplay_name`, `airplay_bind`, `airplay_boost_db`, `dlna`, `dlna_port`, `dlna_name`, `dlna_bind`. See [docs/CONFIGURATION.md](docs/CONFIGURATION.md).

### Changed
- Supervision hardening: the sink sends a progress heartbeat, shutdown has a 5 s deadline, stop intent is recorded, and `kill-payloads` fails closed.
- Bootstrap and decoder hardening for untrusted input: bounds checks in the MP3 and DLNA paths and in the vendored ALAC decoder, bootstrap retry, and atomic config writes (`config.txt` is replaced by rename, keeping its comments and unknown keys).

### Tested
- Live-verified on PS5 firmware 4.03 with GTA VI PPSA38500 01.002.001, alongside FGNG.

### Known limits
- AirPlay is AirPlay 1 (RAOP) only. DLNA plays only MP3, WAV and raw L16.

## [1.0.6] - 2026-12-15

### Added
- Expanded slx crash diagnostics for #1: `KERN_PROC_VMMAP` and a PS5 dynlib probe, resolved side-stack frames, and mutex argument tracing.

### Fixed
- **Soloist startup and memory-protection crash (#1, #4):** bumped `port/slx` through v0.1.6-beta.7. pthread shadow-sync is enabled by default, PS5 `vm_map_entry` regions are split before `PROT_EXEC` `mprotect`, the PS5 signal-context offset is corrected (+64 `uc_mcontext`), `slx.pid` is kept on a crash so the watchdog restarts cleanly, internal `strcmp` calls are replaced with inline `slx_streq`, and FakePulse TCP teardown no longer leaks file descriptors and uses non-blocking sends.
- **NetSource stale client superseding:** the source polls the listen socket alongside the active client, so a new FakePulse connection cleanly supersedes an idle or stalled client without mixing partial frames or carry bytes.

## [1.0.5] - 2026-12-13

### Changed
- Bumped `port/slx` to v0.1.5: a lock-free in-memory ring for `SLX_TRACE` (dumped on a fatal signal or clean exit; Soloist reaches ready in about 6 s with tracing on) and raw `write(2)` trace output so traces survive crashes.

### Fixed
- The signal-safe crash handler in slx now writes a raw `write(2)` (no stdio) fault/register summary to `slx.log` and exits cleanly (`_exit(128+sig)`), ending the infinite fault spin on PS5 `sig=0` delivery (#1).

## [1.0.4] - 2026-12-12

### Changed
- Diagnostic-only release for #1. slx (the Soloist loader) now line-buffers and per-line flushes its trace file (SLX_TRACE), so the last few lines survive a crash instead of being dropped with the stdio buffer. The crash handler now logs the kernel-provided signal number, siginfo and ucontext pointers on entry (before any later step can corrupt them), and dumps the side-stack return addresses so nested-import context is visible instead of just the last-entered import index. No behaviour change.
- Bumped `port/slx` to v0.1.3.

## [1.0.3] - 2026-12-12

### Fixed
- The station no longer fails to appear when another mod (such as the frame-generation mod FGNG) uses the spare memory at the end of the game's data, where the radio briefly puts its 256-byte bootstrap (#3). For game version 01.002.001 there are now eight more places, in unused padding elsewhere in the game. Once another mod is seen in the usual area, the radio uses those first.
- The log now says, for each place that isn't free, whether reading it failed or what was there.

### Tested
- Live with GTA VI PPSA38500 01.002.001 and FGNG beta6: bootstrap fell back to a padding window, station takeover and Spotify audio worked, frame generation unaffected.

## [1.0.2] - 2026-12-12

### Fixed
- The launcher no longer restarts a crashing part every 5 seconds forever: every restart now waits longer (5 s up to 5 min), and after 8 start attempts without 10 stable minutes it stops and shows one notification (#2, seen with #1).

## [1.0.1] - 2026-12-11

### Changed
- The default Spotify Connect device name is now `PS5 Radio (console)` (was `Radio 305`). Existing `slx.conf` files keep their name. The README's phone screenshot shows the new name.

### Tested
- On the console with the v1.0.0 release file: a fresh start, a resend while running ("watchdog already running", nothing started twice) and reloading after stopping only the radio.

## [1.0.0] - 2026-12-11

First public release. Tested on one console (firmware 4.03) with GTA VI PPSA38500 01.002.001.

### Added
- README: how it works (audio-flow diagram) and the planned inputs (YouTube, internet radio).

### Changed
- Moved the Soloist loader to the `slx-ps5` submodule, pinned to v0.1.2. Its fake-libpulse tests now run in that repository; Radio 305 has 17 host suites.
- Added per-file GPL-3.0-or-later notices to original source files.
- Updated installation documentation, branding and playback screenshots.
- Audio TCP listeners bind to loopback by default. Use `net_bind` for the optional PC bridge or remote debug output.
- Legacy game signature tables without checks require `sigs_unchecked=1`.
- Releases include `NOTICES.txt` with license and pinned source information.

### Fixed
- The launcher leaves a failed legacy migration retryable, runs a single watchdog across resends, and distinguishes API-key file handoff from successful setup.

## [0.2.0] - 2026-12-11

Renamed to **Radio 305**: a custom radio for GTA VI with Spotify as one input next to your own music.

### Changed
- Renamed to **Radio 305**: the single payload is now `radio305.elf` and the radio payload `radio305-core.elf` (formerly `ps5-spotify-radio.elf` / `spotify-radio.elf`); data now lives in `/data/radio305` (launcher files in `/data/radio305/launcher/`, the radio log is `radio305.log`), replacing `/data/spotify-radio` and `/data/sr`. On first start the launcher automatically migrates an existing `/data/spotify-radio` tree to `/data/radio305` (when no payload from it is running) and rewrites a migrated `radio_dir=/data/spotify-radio/music` line to the new path.

## [0.1.0] - 2026-12-11

First release (private). Tested on one console (firmware 4.03) with GTA VI PPSA38500 01.002.001.

### Added
- **Single-payload install**: `ps5-spotify-radio.elf` embeds the radio payload, `slx.elf`, the example configs and (when fetched) the Mozilla CA bundle; on first run it creates the data folders and default configs, uses a developer override from `/data/sr/payloads/` when present, and runs the radio without slx (with a notification) until the user copies their own Soloist binary to `/data/soloist/soloist`.
- **Built-in game signatures** for GTA VI 01.002.001, with live vtable fingerprint checks (`check.` lines from `sigscan export`). `gta6-sigs.txt` on the console is now optional. Old exports without checks are a last resort.
- **Automatic DNS**: the radio and slx take the console's DNS server from its network settings when `dns=` / `SLX_DNS` are empty or `auto`.
- **API-key setup without a PC**: upload `/data/soloist/api-key.txt`; the launcher has Soloist save it once (`setup-api-key`) and the file is removed (not live-tested yet).
- Note: Soloist builds expire (2.0.0.10 reports "client expires in 86 days"); users need a current download from Spotify.
- A version string (`git describe`) in the first log line of every payload.

### Fixed (release prep)
- After a game restart the station came back only after 5 minutes: the kernel briefly refuses the bootstrap window early in a game start; it is retried after 10 s now. The first stats line after a reinstall no longer shows wrapped counters.

### Changed (release prep)
- The default music folder is `/data/spotify-radio/music`; `/data/vi-patch/radio` is still scanned when present.
- **Spotify on GTA VI's Custom radio, fully on the PS5** (2026-12-08): Soloist, Spotify's unmodified Linux client, runs through `slx` (a Linux-ELF loader with a built-in fake libpulse); `spotify-radio.elf` feeds its audio into the game; `sr-launch.elf` starts and watches both.
- GitHub Actions workflow that runs the host tests and builds the PS5 payloads, publishing a release with `SHA256SUMS` on `v*` tags (2026-12-08).
- **Native audio path** (2026-12-09): our own mixer in the game's radio wave player, installed without stopping the game (no ptrace), through a block the game's own audio thread maps. A signature scanner (`sigscan`) resolves game addresses from the eboot on a PC.
- **Station takeover** without VI-Patch (2026-12-09): the hidden Thrillbilly Mud Club Radio is unlocked onto the wheel, renamed and shows the song; the game's own song line is emptied.
- **Wheel input** (2026-12-09): L2 previous, R2 next, L2+R2 next input, with a button hint line under the song.
- **Inputs without VI-Patch** (2026-12-10): your music folders (console and USB) as extra inputs after Spotify, with folder names, pictures and a remembered last input.
- **Live label** (2026-12-10): the open wheel shows a new song at once.
- **Album art on the wheel icon** (2026-12-10): Spotify covers, embedded and folder art of local songs, optional online lookup (Deezer or MusicBrainz) over HTTPS (mbedTLS 3.6.8), and a "no artwork" picture.
- **Idle states** (2026-12-10): the station shows *Starting...*, *Offline*, *Not signed in* or *Nothing playing* instead of a blank name, with a matching picture and no Skip hint.
- Documentation of Soloist requirements and the privacy review (2026-12-08); reverse-engineering notes in `docs/gta6-radio-re.md`.

### Changed
- **VI-Patch is no longer needed or supported** (2026-12-10): its sink, control protocol, layout and stage-1 path were removed; `sink=native` is the default and only game sink. `sr-launch` starts only the radio payload and `slx`.
- The mixer plays one wave player per station, so a second player of the same station can't double the level (2026-12-09).
- Quick taps on the triggers each skip (no cooldown, 35 ms release debounce, 10 ms polling with the wheel open) (2026-12-10).
- The payload steps aside cleanly when another mod hooks the same place mid-session, and uses fallback block addresses if the first is taken (2026-12-10).
- The original README text diagram was replaced with scalable artwork, `docs/audio-flow.svg` (2026-12-08).
- Original project code is licensed GPL-3.0-or-later (2026-12-08).

### Fixed
- Race and lifetime fixes from a QA pass (2026-12-10): a detached cover thread outliving its owner, two sources pushing into the audio ring at once around an input switch, and shutdown order.
- Concurrent kernel read/write from two threads could freeze the console; every kernel call now takes one lock and game memory goes through `mdbg` first (2026-12-09).
- Skips: Soloist's flush is forwarded, so the new song no longer queues behind the old one's audio; the mixer fades at every gap (2026-12-10).
- Wheel text is cleaned (valid UTF-8, no markup characters, collapsed whitespace, cut at a word) (2026-12-10).

### Removed
- The cspot (open-source Spotify client) path, which Spotify's servers no longer serve audio keys to; kept only as history in `docs/history/` (2026-12-10).
- ptrace-based probe modes and unused stage-2 code (2026-12-10).

### Documentation
- Documentation rework: README rewritten; added `docs/CONFIGURATION.md`, `docs/BUILDING.md`, `docs/ARCHITECTURE.md`, `docs/RELEASING.md`, `CONTRIBUTING.md`, `THIRD_PARTY.md`, issue and PR templates, `.editorconfig` and a CI workflow for pull requests. The historical plans moved to `docs/history/`.
