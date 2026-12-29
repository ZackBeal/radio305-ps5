# Changelog

All notable changes to this project. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/). Dates are the commit dates. 0.1.0 collects everything up to the first release, grouped by development stage.

## [Unreleased]

### Fixed
- **Dynamic eboot image base:** `GameMemory::imageBase()` follows relocated game processes on firmware 14.42+ instead of assuming 0x400000, across the mixer, station takeover, Thrillbilly EvictHook, and Pause > Settings > Audio (ported from PR #6 by @asierdeltoya).

### Changed
- **Foreign wave-player slot-0 hooks** are validated via execute-permission checks, supporting hooks in low memory as well as high memory, rejecting non-executable/unmapped pointers, and re-verifying the slot before publication.
- **Bounded 15 s startup signature grace window** per game process, so early-boot games are not permanently rejected while still loading, without delaying hot-restarts.

### Tested
- Host test suites run at both 0x400000 and the relocated base 0x6234000; live FW 4.03 verification is pending before the v1.1.1 release.

## [1.1.0-alpha.1] - 2026-12-15

Pre-release from the `alpha` branch, built on v1.0.6 (`main` and `dev`). The 1.0.5 and 1.0.6 entries are not written in this file yet; see their tags.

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
